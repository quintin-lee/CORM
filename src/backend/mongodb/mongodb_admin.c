/**
 * @file mongodb_admin.c
 * @brief MongoDB lease-based advisory locks, index introspection/DDL, and model migration.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "mongodb_internal.h"

/* Every declaration below is behind #ifdef CORM_HAVE_MONGODB, so this TU is empty
 * when the driver is disabled; the assertion keeps it a valid C11
 * translation unit without emitting a symbol. */
#if !defined(CORM_HAVE_MONGODB)
_Static_assert(1, "mongodb_admin has no symbols without CORM_HAVE_MONGODB");
#endif

#ifdef CORM_HAVE_MONGODB

static int64_t
mongo_utc_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

static int64_t
mongo_mono_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

static bool
mongo_is_dup_key_err(const bson_error_t* err, const bson_t* reply)
{
    if (err && err->code == 11000) {
        return true;
    }
    if (!reply) {
        return false;
    }
    bson_iter_t it, arr, doc, code_it;
    if (bson_iter_init_find(&it, reply, "writeErrors") && BSON_ITER_HOLDS_ARRAY(&it) &&
        bson_iter_recurse(&it, &arr)) {
        while (bson_iter_next(&arr)) {
            if (BSON_ITER_HOLDS_DOCUMENT(&arr) && bson_iter_recurse(&arr, &doc) &&
                bson_iter_find_descendant(&doc, "code", &code_it) &&
                bson_iter_as_int64(&code_it) == 11000) {
                return true;
            }
        }
    }
    return false;
}

static bool
mongo_build_lock_query(const mongo_conn_t* mc,
                       int64_t             lock_id,
                       int64_t             now_utc,
                       int64_t             expires_at,
                       bson_t*             filter,
                       bson_t*             update,
                       bson_t*             opts)
{
    bson_t or_arr, b0, b1, exp_doc, set_doc;
    bool   ok_build = bson_append_int64(filter, "_id", -1, lock_id) &&
                    bson_append_array_begin(filter, "$or", -1, &or_arr);
    if (ok_build) {
        if (bson_append_document_begin(&or_arr, "0", -1, &b0)) {
            if (bson_append_document_begin(&b0, "expires_at", -1, &exp_doc)) {
                if (!bson_append_int64(&exp_doc, "$lte", -1, now_utc) ||
                    !bson_append_document_end(&b0, &exp_doc)) {
                    ok_build = false;
                }
            } else {
                ok_build = false;
            }
            if (!bson_append_document_end(&or_arr, &b0)) {
                ok_build = false;
            }
        } else {
            ok_build = false;
        }
        if (ok_build && bson_append_document_begin(&or_arr, "1", -1, &b1)) {
            if (!bson_append_utf8(&b1, "owner", -1, mc->lock_owner, -1) ||
                !bson_append_document_end(&or_arr, &b1)) {
                ok_build = false;
            }
        } else {
            ok_build = false;
        }
        if (!bson_append_array_end(filter, &or_arr)) {
            ok_build = false;
        }
    }
    if (ok_build) {
        if (bson_append_document_begin(update, "$set", -1, &set_doc)) {
            if (!bson_append_utf8(&set_doc, "owner", -1, mc->lock_owner, -1) ||
                !bson_append_int64(&set_doc, "expires_at", -1, expires_at) ||
                !bson_append_document_end(update, &set_doc)) {
                ok_build = false;
            }
        } else {
            ok_build = false;
        }
    }
    if (ok_build && !bson_append_bool(opts, "upsert", -1, true)) {
        ok_build = false;
    }
    return ok_build;
}

/* Acquire lease-based distributed advisory lock in `_corm_locks` (tracks held locks on conn). */
corm_err_t
corm_mongo_advisory_lock(corm_t* db, int64_t lock_id)
{
    mongo_conn_t* mc = db ? (mongo_conn_t*)db->conn : NULL;
    if (!mc || !mc->client) {
        return CORM_ERR_CLOSED;
    }

    int64_t wait_ms =
        (db->config.timeout_ms > 0) ? (int64_t)db->config.timeout_ms : CORM_MONGO_LOCK_LEASE_MS;
    int64_t deadline = mongo_mono_now_ms() + wait_ms;

    mongoc_collection_t* coll =
        mongoc_client_get_collection(mc->client, mc->db_name, "_corm_locks");
    if (!coll) {
        return CORM_ERR_NOMEM;
    }

    while (1) {
        int64_t now_utc = mongo_utc_now_ms();
        int64_t expires_at = now_utc + CORM_MONGO_LOCK_LEASE_MS;

        bson_t filter, update, opts, reply;
        bson_init(&filter);
        bson_init(&update);
        bson_init(&opts);

        if (!mongo_build_lock_query(mc, lock_id, now_utc, expires_at, &filter, &update, &opts)) {
            bson_destroy(&opts);
            bson_destroy(&update);
            bson_destroy(&filter);
            mongoc_collection_destroy(coll);
            return CORM_ERR_NOMEM;
        }

        bson_error_t merr = {0};
        bool ok = mongoc_collection_update_one(coll, &filter, &update, &opts, &reply, &merr);
        bool is_dup = !ok && mongo_is_dup_key_err(&merr, &reply);

        bson_destroy(&reply);
        bson_destroy(&opts);
        bson_destroy(&update);
        bson_destroy(&filter);

        if (ok) {
            bool tracked = false;
            for (int i = 0; i < mc->held_lock_count; i++) {
                if (mc->held_locks[i] == lock_id) {
                    tracked = true;
                    break;
                }
            }
            if (!tracked && mc->held_lock_count < CORM_MONGO_MAX_HELD_LOCKS) {
                mc->held_locks[mc->held_lock_count++] = lock_id;
            }
            mongoc_collection_destroy(coll);
            return CORM_OK;
        }

        if (is_dup) {
            if (mongo_mono_now_ms() >= deadline) {
                mongoc_collection_destroy(coll);
                corm_set_err_msg(db, "MongoDB advisory lock timed out");
                return CORM_ERR_LOCK;
            }
            struct timespec req = {.tv_sec = 0, .tv_nsec = 25000000L};
            nanosleep(&req, NULL);
            continue;
        }

        corm_set_err_msg(db, "MongoDB advisory lock failed: %s", merr.message);
        mongoc_collection_destroy(coll);
        return CORM_ERR_BACKEND;
    }
}

/* Release an owned advisory lock document in `_corm_locks` matching `mc->lock_owner`. */
corm_err_t
corm_mongo_advisory_unlock(corm_t* db, int64_t lock_id)
{
    mongo_conn_t* mc = db ? (mongo_conn_t*)db->conn : NULL;
    if (!mc || !mc->client) {
        return CORM_ERR_CLOSED;
    }

    bson_t filter;
    bson_init(&filter);
    if (!bson_append_int64(&filter, "_id", -1, lock_id) ||
        !bson_append_utf8(&filter, "owner", -1, mc->lock_owner, -1)) {
        bson_destroy(&filter);
        return CORM_ERR_NOMEM;
    }

    mongoc_collection_t* coll =
        mongoc_client_get_collection(mc->client, mc->db_name, "_corm_locks");
    if (!coll) {
        bson_destroy(&filter);
        return CORM_ERR_NOMEM;
    }

    bson_t       reply;
    bson_error_t merr = {0};
    bool         ok = mongoc_collection_delete_one(coll, &filter, NULL, &reply, &merr);
    int64_t      deleted = 0;
    if (ok) {
        bson_iter_t it;
        if (bson_iter_init_find(&it, &reply, "deletedCount")) {
            deleted = bson_iter_as_int64(&it);
        }
    }
    bson_destroy(&reply);
    bson_destroy(&filter);
    mongoc_collection_destroy(coll);

    for (int i = 0; i < mc->held_lock_count; i++) {
        if (mc->held_locks[i] == lock_id) {
            mc->held_locks[i] = mc->held_locks[mc->held_lock_count - 1];
            mc->held_lock_count--;
            break;
        }
    }

    if (!ok) {
        corm_set_err_msg(db, "MongoDB advisory unlock failed: %s", merr.message);
        return CORM_ERR_BACKEND;
    }
    if (deleted < 1) {
        corm_set_err_msg(db, "MongoDB advisory lock not held by this connection");
        return CORM_ERR_LOCK;
    }
    return CORM_OK;
}

/* Create a MongoDB single-field index via `createIndexes` command (optional unique flag). */
corm_err_t
corm_mongo_create_index(
    corm_t* db, const char* table, const char* column, const char* name, unsigned int flags)
{
    mongo_conn_t* mc = db ? (mongo_conn_t*)db->conn : NULL;
    if (!mc || !mc->client || !table || !column) {
        return CORM_ERR_NULL;
    }
    if (!corm_is_simple_identifier(table) || !corm_is_simple_identifier(column)) {
        return CORM_ERR_TYPE;
    }
    if (name && !corm_is_simple_identifier(name)) {
        return CORM_ERR_TYPE;
    }

    bool is_unique = (flags & CORM_FLAG_UNIQUE) != 0;
    char name_buf[256];
    if (!name) {
        int n = snprintf(
            name_buf, sizeof(name_buf), "%s_%s_%s", is_unique ? "uidx" : "idx", table, column);
        if (n < 0 || (size_t)n >= sizeof(name_buf)) {
            return CORM_ERR_BOUNDS;
        }
        name = name_buf;
    }

    bson_t cmd, idxs_arr, idx_spec, keys_doc;
    bson_init(&cmd);
    bool ok_build = bson_append_utf8(&cmd, "createIndexes", -1, table, -1) &&
                    bson_append_array_begin(&cmd, "indexes", -1, &idxs_arr);
    if (ok_build) {
        if (bson_append_document_begin(&idxs_arr, "0", -1, &idx_spec)) {
            if (bson_append_document_begin(&idx_spec, "key", -1, &keys_doc)) {
                if (!bson_append_int32(&keys_doc, column, -1, 1)) {
                    ok_build = false;
                }
                if (!bson_append_document_end(&idx_spec, &keys_doc)) {
                    ok_build = false;
                }
            } else {
                ok_build = false;
            }
            if (ok_build && (!bson_append_utf8(&idx_spec, "name", -1, name, -1) ||
                             (is_unique && !bson_append_bool(&idx_spec, "unique", -1, true)))) {
                ok_build = false;
            }
            if (!bson_append_document_end(&idxs_arr, &idx_spec)) {
                ok_build = false;
            }
        } else {
            ok_build = false;
        }
        if (!bson_append_array_end(&cmd, &idxs_arr)) {
            ok_build = false;
        }
    }
    if (!ok_build) {
        bson_destroy(&cmd);
        return CORM_ERR_NOMEM;
    }

    bson_t       reply;
    bson_error_t merr = {0};
    bool ok = mongoc_client_command_simple(mc->client, mc->db_name, &cmd, NULL, &reply, &merr);
    bson_destroy(&cmd);
    bson_destroy(&reply);
    if (!ok) {
        corm_set_err_msg(db, "MongoDB createIndexes failed: %s", merr.message);
        return CORM_ERR_BACKEND;
    }
    return CORM_OK;
}

/* qsort comparator (passed by address) — keep. */
static int
mongo_cmp_index_info(const void* a, const void* b)
{
    const corm_index_info_t* ia = (const corm_index_info_t*)a;
    const corm_index_info_t* ib = (const corm_index_info_t*)b;
    const char*              na = ia->name ? ia->name : "";
    const char*              nb = ib->name ? ib->name : "";
    int                      c = strcmp(na, nb);
    if (c != 0) {
        return c;
    }
    const char* ca = ia->column ? ia->column : "";
    const char* cb = ib->column ? ib->column : "";
    return strcmp(ca, cb);
}

/* List indexes on `table_name` via `listIndexes`, omitting built-in `_id_` index. */
corm_err_t
corm_mongo_describe_indexes(corm_t* db, const char* table_name, corm_index_info_t** out, int* count)
{
    mongo_conn_t* mc = db ? (mongo_conn_t*)db->conn : NULL;
    if (!mc || !mc->client || !table_name || !out || !count) {
        return CORM_ERR_NULL;
    }
    *out = NULL;
    *count = 0;
    if (!corm_is_simple_identifier(table_name)) {
        return CORM_ERR_TYPE;
    }

    mongoc_collection_t* coll = mongoc_client_get_collection(mc->client, mc->db_name, table_name);
    if (!coll) {
        return CORM_ERR_NOMEM;
    }

    mongoc_cursor_t* cursor = mongoc_collection_find_indexes_with_opts(coll, NULL);
    if (!cursor) {
        mongoc_collection_destroy(coll);
        return CORM_ERR_NOMEM;
    }

    int                cap = 16;
    int                n = 0;
    corm_index_info_t* list =
        (corm_index_info_t*)corm_calloc((size_t)cap, sizeof(corm_index_info_t));
    if (!list) {
        mongoc_cursor_destroy(cursor);
        mongoc_collection_destroy(coll);
        return CORM_ERR_NOMEM;
    }

    const bson_t* doc = NULL;
    while (mongoc_cursor_next(cursor, &doc)) {
        if (n >= cap) {
            if (cap > INT_MAX / 2) {
                corm_index_info_free(list, n);
                mongoc_cursor_destroy(cursor);
                mongoc_collection_destroy(coll);
                return CORM_ERR_BOUNDS;
            }
            cap *= 2;
            corm_index_info_t* tmp =
                (corm_index_info_t*)corm_realloc(list, (size_t)cap * sizeof(corm_index_info_t));
            if (!tmp) {
                corm_index_info_free(list, n);
                mongoc_cursor_destroy(cursor);
                mongoc_collection_destroy(coll);
                return CORM_ERR_NOMEM;
            }
            list = tmp;
        }

        memset(&list[n], 0, sizeof(list[n]));

        const char* idx_name = "";
        int         is_unique = 0;

        bson_iter_t it;
        if (bson_iter_init_find(&it, doc, "name") && BSON_ITER_HOLDS_UTF8(&it)) {
            idx_name = bson_iter_utf8(&it, NULL);
        }
        if (bson_iter_init_find(&it, doc, "key") && BSON_ITER_HOLDS_DOCUMENT(&it)) {
            bson_iter_t kit;
            if (bson_iter_recurse(&it, &kit)) {
                while (bson_iter_next(&kit)) {
                    corm_err_t aerr = corm_index_info_add_column(&list[n], bson_iter_key(&kit));
                    if (aerr != CORM_OK) {
                        corm_index_info_free(list, n + 1);
                        mongoc_cursor_destroy(cursor);
                        mongoc_collection_destroy(coll);
                        return aerr;
                    }
                }
            }
        }
        if (bson_iter_init_find(&it, doc, "unique") && BSON_ITER_HOLDS_BOOL(&it)) {
            is_unique = bson_iter_bool(&it) ? 1 : 0;
        } else if (strcmp(idx_name, "_id_") == 0) {
            is_unique = 1;
        }

        list[n].name = corm_strdup(idx_name);
        list[n].unique = is_unique;
        if (!list[n].name) {
            corm_index_info_free(list, n + 1);
            mongoc_cursor_destroy(cursor);
            mongoc_collection_destroy(coll);
            return CORM_ERR_NOMEM;
        }
        n++;
    }

    bson_error_t merr = {0};
    if (mongoc_cursor_error(cursor, &merr)) {
        corm_index_info_free(list, n);
        mongoc_cursor_destroy(cursor);
        mongoc_collection_destroy(coll);
        if (merr.code == 26) { /* NamespaceNotFound: collection has not been created yet */
            return CORM_OK;
        }
        corm_set_err_msg(db, "MongoDB describe_indexes failed: %s", merr.message);
        return CORM_ERR_BACKEND;
    }

    mongoc_cursor_destroy(cursor);
    mongoc_collection_destroy(coll);

    if (n == 0) {
        corm_free(list);
        list = NULL;
    } else if (n > 1) {
        qsort(list, (size_t)n, sizeof(corm_index_info_t), mongo_cmp_index_info);
    }
    *out = list;
    *count = n;
    return CORM_OK;
}

/* Drop a named index from `table` via `dropIndexes` command. */
corm_err_t
corm_mongo_drop_index(corm_t* db, const char* table, const char* name)
{
    mongo_conn_t* mc = db ? (mongo_conn_t*)db->conn : NULL;
    if (!mc || !mc->client || !name) {
        return CORM_ERR_NULL;
    }
    if (!corm_is_simple_identifier(name) || (table && !corm_is_simple_identifier(table))) {
        return CORM_ERR_TYPE;
    }

    char        found_tbl[256] = "";
    const char* target_tbl = table;
    if (!target_tbl) {
        mongoc_database_t* mdb = mongoc_client_get_database(mc->client, mc->db_name);
        if (!mdb) {
            return CORM_ERR_NOMEM;
        }
        bson_error_t merr = {0};
        char**       colls = mongoc_database_get_collection_names_with_opts(mdb, NULL, &merr);
        mongoc_database_destroy(mdb);
        if (!colls) {
            corm_set_err_msg(db, "MongoDB listCollections failed: %s", merr.message);
            return CORM_ERR_BACKEND;
        }
        for (size_t i = 0; colls[i] && !found_tbl[0]; i++) {
            mongoc_collection_t* coll =
                mongoc_client_get_collection(mc->client, mc->db_name, colls[i]);
            if (!coll) {
                continue;
            }
            mongoc_cursor_t* cur = mongoc_collection_find_indexes_with_opts(coll, NULL);
            const bson_t*    doc = NULL;
            while (cur && mongoc_cursor_next(cur, &doc)) {
                bson_iter_t it;
                if (bson_iter_init_find(&it, doc, "name") && BSON_ITER_HOLDS_UTF8(&it) &&
                    strcmp(bson_iter_utf8(&it, NULL), name) == 0) {
                    int n = snprintf(found_tbl, sizeof(found_tbl), "%s", colls[i]);
                    if (n < 0 || (size_t)n >= sizeof(found_tbl)) {
                        found_tbl[0] = '\0';
                        mongoc_cursor_destroy(cur);
                        mongoc_collection_destroy(coll);
                        bson_strfreev(colls);
                        return CORM_ERR_BOUNDS;
                    }
                    break;
                }
            }
            if (cur) {
                mongoc_cursor_destroy(cur);
            }
            mongoc_collection_destroy(coll);
        }
        bson_strfreev(colls);
        if (!found_tbl[0]) {
            return CORM_ERR_NOTFOUND;
        }
        target_tbl = found_tbl;
    }

    bson_t cmd;
    bson_init(&cmd);
    if (!bson_append_utf8(&cmd, "dropIndexes", -1, target_tbl, -1) ||
        !bson_append_utf8(&cmd, "index", -1, name, -1)) {
        bson_destroy(&cmd);
        return CORM_ERR_NOMEM;
    }

    bson_t       reply;
    bson_error_t merr = {0};
    bool ok = mongoc_client_command_simple(mc->client, mc->db_name, &cmd, NULL, &reply, &merr);
    bson_destroy(&cmd);
    bson_destroy(&reply);
    if (!ok) {
        corm_set_err_msg(db, "MongoDB dropIndexes failed: %s", merr.message);
        if (merr.code == 26 || merr.code == 27) {
            return CORM_ERR_NOTFOUND;
        }
        return CORM_ERR_BACKEND;
    }
    return CORM_OK;
}

corm_err_t
corm_mongo_ensure_model(corm_t* db, const struct corm_model* model)
{
    mongo_conn_t* mc = db ? (mongo_conn_t*)db->conn : NULL;
    if (!mc || !mc->client || !model) {
        return CORM_ERR_NULL;
    }
    if (corm_mongo_validate_model(model) != CORM_OK) {
        corm_set_err_msg(db, "MongoDB model/field name must be a simple identifier");
        return CORM_ERR_TYPE;
    }

    for (int i = 0; i < model->field_count; i++) {
        const corm_field_t* f = &model->fields[i];
        if ((f->flags & CORM_FLAG_PRIMARY) && (f->flags & CORM_FLAG_AUTOINC)) {
            continue; /* mapped to _id which is already unique-indexed */
        }
        bool is_non_int_pk = (f->flags & CORM_FLAG_PRIMARY) &&
                             (f->type != CORM_INT && f->type != CORM_INT64) &&
                             strcmp(f->name, "_id") != 0;
        if (!(f->flags & (CORM_FLAG_INDEX | CORM_FLAG_UNIQUE)) && !is_non_int_pk) {
            continue;
        }
        bool       is_unique = ((f->flags & CORM_FLAG_UNIQUE) != 0) || is_non_int_pk;
        corm_err_t cerr = corm_mongo_create_index(
            db, model->table_name, f->name, NULL, is_unique ? CORM_FLAG_UNIQUE : 0);
        if (cerr != CORM_OK) {
            return cerr;
        }
    }

    return CORM_OK;
}

#endif /* CORM_HAVE_MONGODB */
