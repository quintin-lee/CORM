/**
 * @file mongodb_crud.c
 * @brief MongoDB CRUD operations, atomic sequence counters, and aggregation pipelines.
 */
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mongodb_internal.h"

/* Every declaration below is behind #ifdef CORM_HAVE_MONGODB, so this TU is empty
 * when the driver is disabled; the assertion keeps it a valid C11
 * translation unit without emitting a symbol. */
#if !defined(CORM_HAVE_MONGODB)
_Static_assert(1, "mongodb_crud has no symbols without CORM_HAVE_MONGODB");
#endif

#ifdef CORM_HAVE_MONGODB

/* Atomically increment and allocate `delta` sequence IDs in `_corm_counters`. */
static corm_err_t
mongo_next_seq_n(corm_t* db, const char* table_name, int64_t delta, int64_t* out_seq)
{
    mongo_conn_t* mc = db ? (mongo_conn_t*)db->conn : NULL;
    if (!mc || !mc->client || !table_name || !out_seq || delta <= 0) {
        return CORM_ERR_NULL;
    }
    bson_t cmd;
    bson_init(&cmd);
    bson_t query_doc, update_doc, inc_doc;
    bool   built = bson_append_utf8(&cmd, "findAndModify", -1, "_corm_counters", -1);
    if (built && bson_append_document_begin(&cmd, "query", -1, &query_doc)) {
        if (!bson_append_utf8(&query_doc, "_id", -1, table_name, -1)) {
            built = false;
        }
        if (!bson_append_document_end(&cmd, &query_doc)) {
            built = false;
        }
    } else {
        built = false;
    }
    if (built && bson_append_document_begin(&cmd, "update", -1, &update_doc)) {
        if (bson_append_document_begin(&update_doc, "$inc", -1, &inc_doc)) {
            if (!bson_append_int64(&inc_doc, "seq", -1, delta)) {
                built = false;
            }
            if (!bson_append_document_end(&update_doc, &inc_doc)) {
                built = false;
            }
        } else {
            built = false;
        }
        if (!bson_append_document_end(&cmd, &update_doc)) {
            built = false;
        }
    } else {
        built = false;
    }
    if (built) {
        built =
            bson_append_bool(&cmd, "new", -1, true) && bson_append_bool(&cmd, "upsert", -1, true);
    }
    if (!built) {
        bson_destroy(&cmd);
        return CORM_ERR_NOMEM;
    }
    bson_t       reply;
    bson_error_t berr;
    bool ok = mongoc_client_command_simple(mc->client, mc->db_name, &cmd, NULL, &reply, &berr);
    bson_destroy(&cmd);
    if (!ok) {
        bson_destroy(&reply);
        corm_set_err_msg(db, "MongoDB counter error: %s", berr.message);
        return CORM_ERR_BACKEND;
    }

    bson_iter_t iter, seq_iter;
    int64_t     seq = 0;
    if (bson_iter_init(&iter, &reply) && bson_iter_find_descendant(&iter, "value.seq", &seq_iter)) {
        seq = bson_iter_as_int64(&seq_iter);
    }
    bson_destroy(&reply);
    if (seq < delta) {
        corm_set_err_msg(db, "MongoDB counter returned invalid sequence");
        return CORM_ERR_BACKEND;
    }
    *out_seq = seq;
    return CORM_OK;
}

static corm_err_t
mongo_record_to_bson(corm_t*             db,
                     const corm_model_t* model,
                     const void*         record,
                     bson_t*             doc,
                     int64_t*            prealloc_seq,
                     int64_t*            out_id)
{
    corm_err_t merr = corm_mongo_validate_model(model);
    if (merr != CORM_OK) {
        return merr;
    }
    bson_init(doc);
    int64_t pk_id = 0;
    bool    wrote_oid = false;

    for (int i = 0; i < model->field_count; i++) {
        corm_field_t* f = (corm_field_t*)&model->fields[i];
        corm_value_t  v = corm_field_get_value((void*)record, f);

        if (f->flags & CORM_FLAG_AUTOINC) {
            if (v.v.i <= 0) {
                int64_t seq = 0;
                if (prealloc_seq && *prealloc_seq > 0) {
                    seq = (*prealloc_seq)++;
                } else {
                    corm_err_t serr = mongo_next_seq_n(db, model->table_name, 1, &seq);
                    if (serr != CORM_OK) {
                        bson_destroy(doc);
                        return serr;
                    }
                }
                v = (corm_value_t){.type = CORM_INT64, .is_null = false, .v.i = seq};
            }
            pk_id = v.v.i;
            if (!bson_append_int64(doc, f->name, -1, v.v.i)) {
                bson_destroy(doc);
                return CORM_ERR_NOMEM;
            }
            if (strcmp(f->name, "_id") == 0) {
                wrote_oid = true;
            } else if ((f->flags & CORM_FLAG_PRIMARY) && !wrote_oid) {
                if (!bson_append_int64(doc, "_id", -1, v.v.i)) {
                    bson_destroy(doc);
                    return CORM_ERR_NOMEM;
                }
                wrote_oid = true;
            }
            continue;
        }

        /* Leave zeroed nullable soft-delete string/datetime as null in document */
        if (f->flags & CORM_FLAG_SOFT_DELETE) {
            if ((v.type == CORM_DATETIME && v.v.i == 0) ||
                ((v.type == CORM_STRING || v.type == CORM_TEXT) && (!v.v.s || v.v.s[0] == '\0'))) {
                if (!bson_append_null(doc, f->name, -1)) {
                    bson_destroy(doc);
                    return CORM_ERR_NOMEM;
                }
                continue;
            }
        }

        if (!corm_mongo_bson_append_value(doc, f->name, &v)) {
            bson_destroy(doc);
            return CORM_ERR_NOMEM;
        }
        if (strcmp(f->name, "_id") == 0) {
            wrote_oid = true;
        } else if ((f->flags & CORM_FLAG_PRIMARY) && model->primary_key == f && !wrote_oid &&
                   (v.type == CORM_INT || v.type == CORM_INT64)) {
            pk_id = v.v.i;
            if (!bson_append_int64(doc, "_id", -1, v.v.i)) {
                bson_destroy(doc);
                return CORM_ERR_NOMEM;
            }
            wrote_oid = true;
        }
    }

    if (out_id) {
        *out_id = pk_id;
    }
    return CORM_OK;
}

/* Insert a single model document into MongoDB, backfilling autoinc ID when applicable. */
corm_err_t
corm_mongo_insert_record(corm_t*                  db,
                         const struct corm_model* model,
                         const void*              record,
                         int64_t*                 out_insert_id)
{
    mongo_conn_t* mc = db ? (mongo_conn_t*)db->conn : NULL;
    if (!mc || !mc->client || !model || !record) {
        return CORM_ERR_NULL;
    }
    if (!corm_is_simple_identifier(model->table_name)) {
        return CORM_ERR_TYPE;
    }

    bson_t     doc;
    int64_t    gen_id = 0;
    corm_err_t berr = mongo_record_to_bson(db, model, record, &doc, NULL, &gen_id);
    if (berr != CORM_OK) {
        return berr;
    }

    bson_t opts;
    bson_init(&opts);
    berr = corm_mongo_append_session_opt(mc, &opts, db);
    if (berr != CORM_OK) {
        bson_destroy(&opts);
        bson_destroy(&doc);
        return berr;
    }

    mongoc_collection_t* coll =
        mongoc_client_get_collection(mc->client, mc->db_name, model->table_name);
    if (!coll) {
        bson_destroy(&opts);
        bson_destroy(&doc);
        return CORM_ERR_NOMEM;
    }
    bson_t       reply;
    bson_error_t merr;
    bool         ok = mongoc_collection_insert_one(coll, &doc, &opts, &reply, &merr);
    bson_destroy(&reply);
    bson_destroy(&opts);
    bson_destroy(&doc);
    mongoc_collection_destroy(coll);

    if (!ok) {
        corm_set_err_msg(db, "MongoDB insert_one failed: %s", merr.message);
        if (merr.code == 11000) {
            return CORM_ERR_DUP;
        }
        return CORM_ERR_BACKEND;
    }

    mc->last_insert_id_val = gen_id;
    mc->rows_affected_val = 1;
    if (out_insert_id) {
        *out_insert_id = gen_id;
    }
    return CORM_OK;
}

corm_err_t
corm_mongo_insert_batch(
    corm_t* db, const struct corm_model* model, const void* records, int count, int* out_inserted)
{
    mongo_conn_t* mc = db ? (mongo_conn_t*)db->conn : NULL;
    if (!mc || !mc->client || !model || !records || count <= 0) {
        return CORM_ERR_NULL;
    }
    if (!corm_is_simple_identifier(model->table_name)) {
        return CORM_ERR_TYPE;
    }

    bson_t*        docs = (bson_t*)corm_calloc((size_t)count, sizeof(bson_t));
    const bson_t** doc_ptrs = (const bson_t**)corm_calloc((size_t)count, sizeof(bson_t*));
    if (!docs || !doc_ptrs) {
        corm_free(docs);
        corm_free((void*)doc_ptrs);
        return CORM_ERR_NOMEM;
    }

    const uint8_t* bytes = (const uint8_t*)records;
    int64_t        need_seq = 0;
    for (int i = 0; i < count; i++) {
        const void* rec = bytes + (size_t)i * model->struct_size;
        for (int f_idx = 0; f_idx < model->field_count; f_idx++) {
            const corm_field_t* f = &model->fields[f_idx];
            if (f->flags & CORM_FLAG_AUTOINC) {
                corm_value_t v = corm_field_get_value((void*)rec, (corm_field_t*)f);
                if (v.v.i <= 0) {
                    need_seq++;
                }
            }
        }
    }

    int64_t next_seq = 0;
    if (need_seq > 0) {
        int64_t    end_seq = 0;
        corm_err_t serr = mongo_next_seq_n(db, model->table_name, need_seq, &end_seq);
        if (serr != CORM_OK) {
            corm_free(docs);
            corm_free((void*)doc_ptrs);
            return serr;
        }
        next_seq = end_seq - need_seq + 1;
    }

    int built = 0;
    for (int i = 0; i < count; i++) {
        corm_err_t berr = mongo_record_to_bson(
            db, model, bytes + (size_t)i * model->struct_size, &docs[i], &next_seq, NULL);
        if (berr != CORM_OK) {
            for (int j = 0; j < built; j++) {
                bson_destroy(&docs[j]);
            }
            corm_free(docs);
            corm_free((void*)doc_ptrs);
            return berr;
        }
        doc_ptrs[i] = &docs[i];
        built++;
    }

    bson_t opts;
    bson_init(&opts);
    corm_err_t serr = corm_mongo_append_session_opt(mc, &opts, db);
    if (serr != CORM_OK) {
        bson_destroy(&opts);
        for (int j = 0; j < built; j++) {
            bson_destroy(&docs[j]);
        }
        corm_free(docs);
        corm_free((void*)doc_ptrs);
        return serr;
    }

    mongoc_collection_t* coll =
        mongoc_client_get_collection(mc->client, mc->db_name, model->table_name);
    if (!coll) {
        bson_destroy(&opts);
        for (int j = 0; j < built; j++) {
            bson_destroy(&docs[j]);
        }
        corm_free(docs);
        corm_free((void*)doc_ptrs);
        return CORM_ERR_NOMEM;
    }
    bson_t       reply;
    bson_error_t merr;
    bool ok = mongoc_collection_insert_many(coll, doc_ptrs, (size_t)count, &opts, &reply, &merr);
    int  inserted = 0;
    if (ok) {
        bson_iter_t it;
        inserted = bson_iter_init_find(&it, &reply, "insertedCount") ? (int)bson_iter_as_int64(&it)
                                                                     : count;
    }
    bson_destroy(&reply);
    bson_destroy(&opts);
    mongoc_collection_destroy(coll);
    for (int j = 0; j < built; j++) {
        bson_destroy(&docs[j]);
    }
    corm_free(docs);
    corm_free((void*)doc_ptrs);

    if (!ok) {
        corm_set_err_msg(db, "MongoDB insert_many failed: %s", merr.message);
        return merr.code == 11000 ? CORM_ERR_DUP : CORM_ERR_BACKEND;
    }

    mc->rows_affected_val = inserted;
    if (out_inserted) {
        *out_inserted = inserted;
    }
    return CORM_OK;
}

static bool
bson_iter_to_corm_value(const bson_iter_t* it, corm_field_type_t target_type, corm_value_t* out)
{
    memset(out, 0, sizeof(*out));
    out->type = target_type;
    bson_type_t btype = bson_iter_type(it);
    if (btype == BSON_TYPE_NULL || btype == BSON_TYPE_UNDEFINED) {
        out->is_null = true;
        return true;
    }

    switch (target_type) {
    case CORM_INT:
    case CORM_INT64:
    case CORM_DATETIME:
        if (btype == BSON_TYPE_INT32 || btype == BSON_TYPE_INT64 || btype == BSON_TYPE_DOUBLE ||
            btype == BSON_TYPE_BOOL) {
            out->v.i = bson_iter_as_int64(it);
        } else if (btype == BSON_TYPE_DATE_TIME) {
            out->v.i = bson_iter_date_time(it) / 1000;
        } else {
            out->is_null = true;
        }
        return true;
    case CORM_FLOAT:
    case CORM_DOUBLE:
        if (btype == BSON_TYPE_DOUBLE || btype == BSON_TYPE_INT32 || btype == BSON_TYPE_INT64) {
            out->v.f = bson_iter_as_double(it);
        } else {
            out->is_null = true;
        }
        return true;
    case CORM_BOOL:
        out->v.b = bson_iter_as_bool(it);
        return true;
    case CORM_BLOB:
        if (btype == BSON_TYPE_BINARY) {
            bson_subtype_t sub;
            uint32_t       len = 0;
            const uint8_t* data = NULL;
            bson_iter_binary(it, &sub, &len, &data);
            if (len > 0 && data) {
                out->v.blob.data = (uint8_t*)corm_malloc(len);
                if (!out->v.blob.data) {
                    return false;
                }
                memcpy(out->v.blob.data, data, len);
                out->v.blob.len = len;
            }
        } else {
            out->is_null = true;
        }
        return true;
    default:
        if (btype == BSON_TYPE_UTF8) {
            uint32_t    len = 0;
            const char* s = bson_iter_utf8(it, &len);
            if (len == UINT32_MAX) {
                return false;
            }
            char* copy = (char*)corm_malloc((size_t)len + 1);
            if (!copy) {
                return false;
            }
            if (len > 0 && s) {
                memcpy(copy, s, len);
            }
            copy[len] = '\0';
            out->v.s = copy;
        } else {
            out->is_null = true;
        }
        return true;
    }
}

static void
mongo_destroy_docs(bson_t** docs, int count)
{
    if (!docs) {
        return;
    }
    for (int i = 0; i < count; i++) {
        bson_destroy(docs[i]);
    }
    corm_free(docs);
}

static corm_err_t
mongo_build_find_opts(corm_t* db, mongo_conn_t* mc, const struct corm_query* q, bson_t* opts)
{
    bson_init(opts);
    corm_err_t err = corm_mongo_append_session_opt(mc, opts, db);
    if (err != CORM_OK) {
        bson_destroy(opts);
        return err;
    }
    if (!corm_mongo_append_max_time_opt(db, opts) ||
        (q->limit > 0 && !bson_append_int64(opts, "limit", -1, q->limit)) ||
        (q->offset > 0 && !bson_append_int64(opts, "skip", -1, q->offset))) {
        bson_destroy(opts);
        return CORM_ERR_NOMEM;
    }
    if (q->order_count > 0) {
        bson_t sort_doc;
        if (!bson_append_document_begin(opts, "sort", -1, &sort_doc)) {
            bson_destroy(opts);
            return CORM_ERR_NOMEM;
        }
        for (int i = 0; i < q->order_count; i++) {
            if (!bson_append_int32(
                    &sort_doc, q->order_items[i].field, -1, q->order_items[i].desc ? -1 : 1)) {
                bson_append_document_end(opts, &sort_doc);
                bson_destroy(opts);
                return CORM_ERR_NOMEM;
            }
        }
        if (!bson_append_document_end(opts, &sort_doc)) {
            bson_destroy(opts);
            return CORM_ERR_NOMEM;
        }
    }
    if (q->select_field_count > 0) {
        bson_t proj_doc;
        if (!bson_append_document_begin(opts, "projection", -1, &proj_doc)) {
            bson_destroy(opts);
            return CORM_ERR_NOMEM;
        }
        for (int i = 0; i < q->select_field_count; i++) {
            if (!bson_append_int32(&proj_doc, q->select_fields[i], -1, 1)) {
                bson_append_document_end(opts, &proj_doc);
                bson_destroy(opts);
                return CORM_ERR_NOMEM;
            }
        }
        if (!bson_append_document_end(opts, &proj_doc)) {
            bson_destroy(opts);
            return CORM_ERR_NOMEM;
        }
    }
    return CORM_OK;
}

static corm_err_t
mongo_collect_cursor_docs(corm_t* db, mongoc_cursor_t* cursor, bson_t*** out_docs, int* out_count)
{
    int           doc_count = 0;
    int           doc_cap = 0;
    bson_t**      docs = NULL;
    const bson_t* cur_doc = NULL;

    while (mongoc_cursor_next(cursor, &cur_doc)) {
        if (doc_count >= doc_cap) {
            if (doc_cap > INT_MAX / 2) {
                mongo_destroy_docs(docs, doc_count);
                return CORM_ERR_BOUNDS;
            }
            int      new_cap = doc_cap == 0 ? 16 : doc_cap * 2;
            bson_t** next = (bson_t**)corm_realloc(docs, (size_t)new_cap * sizeof(bson_t*));
            if (!next) {
                mongo_destroy_docs(docs, doc_count);
                return CORM_ERR_NOMEM;
            }
            docs = next;
            doc_cap = new_cap;
        }
        docs[doc_count] = bson_copy(cur_doc);
        if (!docs[doc_count]) {
            mongo_destroy_docs(docs, doc_count);
            return CORM_ERR_NOMEM;
        }
        doc_count++;
    }

    bson_error_t merr;
    if (mongoc_cursor_error(cursor, &merr)) {
        corm_set_err_msg(db, "MongoDB find failed: %s", merr.message);
        mongo_destroy_docs(docs, doc_count);
        return CORM_ERR_BACKEND;
    }

    *out_docs = docs;
    *out_count = doc_count;
    return CORM_OK;
}

static corm_err_t
mongo_docs_to_result(const struct corm_query* q,
                     bson_t**                 docs,
                     int                      doc_count,
                     struct corm_result**     out)
{
    int col_count = q->select_field_count > 0 ? q->select_field_count : q->model->field_count;
    if (col_count <= 0) {
        return CORM_ERR_TYPE;
    }
    corm_result_t* res = corm_result_new(col_count, doc_count);
    if (!res) {
        return CORM_ERR_NOMEM;
    }

    for (int c = 0; c < col_count; c++) {
        const char* cname =
            q->select_field_count > 0 ? q->select_fields[c] : q->model->fields[c].name;
        corm_field_t* mf = corm_find_field(q->model, cname);
        res->column_names[c] = corm_strdup(cname ? cname : "");
        if (!res->column_names[c]) {
            corm_result_release(res);
            return CORM_ERR_NOMEM;
        }
        res->column_types[c] = mf ? mf->type : CORM_TEXT;
    }

    for (int r = 0; r < doc_count; r++) {
        for (int c = 0; c < col_count; c++) {
            bson_iter_t it;
            if (res->column_names[c][0] != '\0' &&
                bson_iter_init_find(&it, docs[r], res->column_names[c])) {
                if (!bson_iter_to_corm_value(&it, res->column_types[c], &res->rows[r][c])) {
                    corm_result_release(res);
                    return CORM_ERR_NOMEM;
                }
            } else {
                res->rows[r][c].type = res->column_types[c];
                res->rows[r][c].is_null = true;
            }
        }
    }

    *out = res;
    return CORM_OK;
}

/* Execute structured `q` as a MongoDB `find` cursor and materialize typed `corm_result_t`. */
corm_err_t
corm_mongo_find_query(corm_t* db, const struct corm_query* q, struct corm_result** out)
{
    mongo_conn_t* mc = db ? (mongo_conn_t*)db->conn : NULL;
    if (!mc || !mc->client || !q || !q->model || !out) {
        return CORM_ERR_NULL;
    }
    if (q->lock_mode != CORM_LOCK_NONE) {
        return CORM_ERR_UNSUPPORTED;
    }
    if (!corm_is_simple_identifier(corm_query_effective_table(q))) {
        return CORM_ERR_TYPE;
    }
    for (int i = 0; i < q->order_count; i++) {
        if (!corm_is_simple_identifier(q->order_items[i].field)) {
            return CORM_ERR_TYPE;
        }
    }
    for (int i = 0; i < q->select_field_count; i++) {
        if (!corm_is_simple_identifier(q->select_fields[i])) {
            return CORM_ERR_TYPE;
        }
    }

    bson_t     filter;
    corm_err_t err = corm_mongo_build_filter(db, q, &filter);
    if (err != CORM_OK) {
        return err;
    }

    bson_t opts;
    err = mongo_build_find_opts(db, mc, q, &opts);
    if (err != CORM_OK) {
        bson_destroy(&filter);
        return err;
    }

    mongoc_collection_t* coll =
        mongoc_client_get_collection(mc->client, mc->db_name, corm_query_effective_table(q));
    if (!coll) {
        bson_destroy(&opts);
        bson_destroy(&filter);
        return CORM_ERR_NOMEM;
    }
    mongoc_cursor_t* cursor = mongoc_collection_find_with_opts(coll, &filter, &opts, NULL);
    bson_destroy(&opts);
    bson_destroy(&filter);
    if (!cursor) {
        mongoc_collection_destroy(coll);
        return CORM_ERR_NOMEM;
    }

    bson_t** docs = NULL;
    int      doc_count = 0;
    err = mongo_collect_cursor_docs(db, cursor, &docs, &doc_count);
    mongoc_cursor_destroy(cursor);
    mongoc_collection_destroy(coll);
    if (err != CORM_OK) {
        return err;
    }

    err = mongo_docs_to_result(q, docs, doc_count, out);
    mongo_destroy_docs(docs, doc_count);
    return err;
}

/* Execute structured `q` as `update_many` ($set) honoring soft-delete filter rules. */
corm_err_t
corm_mongo_update_query(corm_t* db, const struct corm_query* q, int* out_affected)
{
    mongo_conn_t* mc = db ? (mongo_conn_t*)db->conn : NULL;
    if (!mc || !mc->client || !q || !q->model) {
        return CORM_ERR_NULL;
    }
    corm_err_t verr = corm_mongo_validate_update_query(db, q);
    if (verr != CORM_OK) {
        return verr;
    }

    bson_t     filter;
    corm_err_t err = corm_mongo_build_filter(db, q, &filter);
    if (err != CORM_OK) {
        return err;
    }

    bson_t update, set_doc;
    bson_init(&update);
    if (!bson_append_document_begin(&update, "$set", -1, &set_doc)) {
        bson_destroy(&update);
        bson_destroy(&filter);
        return CORM_ERR_NOMEM;
    }
    for (int i = 0; i < q->set_count; i++) {
        if (!corm_mongo_bson_append_value(
                &set_doc, q->set_items[i].field, &q->set_items[i].value)) {
            bson_append_document_end(&update, &set_doc);
            bson_destroy(&update);
            bson_destroy(&filter);
            return CORM_ERR_NOMEM;
        }
    }
    if (!bson_append_document_end(&update, &set_doc)) {
        bson_destroy(&update);
        bson_destroy(&filter);
        return CORM_ERR_NOMEM;
    }

    bson_t opts;
    bson_init(&opts);
    err = corm_mongo_append_session_opt(mc, &opts, db);
    if (err != CORM_OK) {
        bson_destroy(&opts);
        bson_destroy(&update);
        bson_destroy(&filter);
        return err;
    }
    /* Note: mongoc_collection_update_many does not accept maxTimeMS in opts
     * (libmongoc forwards unknown keys into updates[0]); socketTimeoutMS in
     * mongo_open() already bounds write operations. */

    mongoc_collection_t* coll =
        mongoc_client_get_collection(mc->client, mc->db_name, corm_query_effective_table(q));
    if (!coll) {
        bson_destroy(&opts);
        bson_destroy(&update);
        bson_destroy(&filter);
        return CORM_ERR_NOMEM;
    }
    bson_t       reply;
    bson_error_t merr;
    bool         ok = mongoc_collection_update_many(coll, &filter, &update, &opts, &reply, &merr);
    int          affected = 0;
    if (ok) {
        bson_iter_t it;
        if (bson_iter_init_find(&it, &reply, "modifiedCount")) {
            affected = (int)bson_iter_as_int64(&it);
        } else if (bson_iter_init_find(&it, &reply, "matchedCount")) {
            affected = (int)bson_iter_as_int64(&it);
        }
    }
    bson_destroy(&reply);
    bson_destroy(&opts);
    bson_destroy(&update);
    bson_destroy(&filter);
    mongoc_collection_destroy(coll);

    if (!ok) {
        corm_set_err_msg(db, "MongoDB update_many failed: %s", merr.message);
        return CORM_ERR_BACKEND;
    }

    mc->rows_affected_val = affected;
    if (out_affected) {
        *out_affected = affected;
    }
    return CORM_OK;
}

corm_err_t
corm_mongo_delete_query(corm_t* db, const struct corm_query* q, int* out_affected)
{
    mongo_conn_t* mc = db ? (mongo_conn_t*)db->conn : NULL;
    if (!mc || !mc->client || !q || !q->model) {
        return CORM_ERR_NULL;
    }
    if (!corm_is_simple_identifier(corm_query_effective_table(q))) {
        return CORM_ERR_TYPE;
    }

    bson_t     filter;
    corm_err_t err = corm_mongo_build_filter(db, q, &filter);
    if (err != CORM_OK) {
        return err;
    }

    bson_t opts;
    bson_init(&opts);
    err = corm_mongo_append_session_opt(mc, &opts, db);
    if (err != CORM_OK) {
        bson_destroy(&opts);
        bson_destroy(&filter);
        return err;
    }
    /* Note: mongoc_collection_delete_many does not accept maxTimeMS in opts
     * (socketTimeoutMS in mongo_open() already bounds write operations). */

    mongoc_collection_t* coll =
        mongoc_client_get_collection(mc->client, mc->db_name, corm_query_effective_table(q));
    if (!coll) {
        bson_destroy(&opts);
        bson_destroy(&filter);
        return CORM_ERR_NOMEM;
    }
    bson_t       reply;
    bson_error_t merr;
    bool         ok = mongoc_collection_delete_many(coll, &filter, &opts, &reply, &merr);
    int          deleted = 0;
    if (ok) {
        bson_iter_t it;
        if (bson_iter_init_find(&it, &reply, "deletedCount")) {
            deleted = (int)bson_iter_as_int64(&it);
        }
    }
    bson_destroy(&reply);
    bson_destroy(&opts);
    bson_destroy(&filter);
    mongoc_collection_destroy(coll);

    if (!ok) {
        corm_set_err_msg(db, "MongoDB delete_many failed: %s", merr.message);
        return CORM_ERR_BACKEND;
    }

    mc->rows_affected_val = deleted;
    if (out_affected) {
        *out_affected = deleted;
    }
    return CORM_OK;
}

static corm_err_t
mongo_build_agg_pipeline(const bson_t* filter,
                         const char*   agg_key,
                         const char*   field_ref,
                         bson_t*       pipeline)
{
    bson_init(pipeline);
    bson_t stages;
    bson_t stage0;
    bson_t stage1;
    bson_t grp_doc;
    bson_t agg_op_doc;
    bool   ok = bson_append_array_begin(pipeline, "pipeline", -1, &stages);

    if (ok) {
        if (bson_append_document_begin(&stages, "0", -1, &stage0)) {
            if (!bson_append_document(&stage0, "$match", -1, filter) ||
                !bson_append_document_end(&stages, &stage0)) {
                ok = false;
            }
        } else {
            ok = false;
        }
        if (ok && bson_append_document_begin(&stages, "1", -1, &stage1)) {
            if (bson_append_document_begin(&stage1, "$group", -1, &grp_doc)) {
                if (!bson_append_null(&grp_doc, "_id", -1)) {
                    ok = false;
                }
                if (ok && bson_append_document_begin(&grp_doc, "val", -1, &agg_op_doc)) {
                    if (!bson_append_utf8(&agg_op_doc, agg_key, -1, field_ref, -1) ||
                        !bson_append_document_end(&grp_doc, &agg_op_doc)) {
                        ok = false;
                    }
                } else {
                    ok = false;
                }
                if (!bson_append_document_end(&stage1, &grp_doc)) {
                    ok = false;
                }
            } else {
                ok = false;
            }
            if (!bson_append_document_end(&stages, &stage1)) {
                ok = false;
            }
        } else {
            ok = false;
        }
        if (!bson_append_array_end(pipeline, &stages)) {
            ok = false;
        }
    }

    if (!ok) {
        bson_destroy(pipeline);
        return CORM_ERR_NOMEM;
    }
    return CORM_OK;
}

static void
mongo_extract_agg_val(const bson_t* doc, corm_agg_op_t op, corm_value_t* out_val)
{
    bson_iter_t it;
    if (!doc || !bson_iter_init_find(&it, doc, "val")) {
        out_val->is_null = true;
        return;
    }
    bson_type_t btype = bson_iter_type(&it);
    if (btype == BSON_TYPE_NULL || btype == BSON_TYPE_UNDEFINED) {
        out_val->is_null = true;
    } else if (op == CORM_AGG_SUM || op == CORM_AGG_AVG || btype == BSON_TYPE_DOUBLE) {
        out_val->type = CORM_DOUBLE;
        out_val->v.f = bson_iter_as_double(&it);
    } else if (btype == BSON_TYPE_DATE_TIME) {
        out_val->type = CORM_DATETIME;
        out_val->v.i = bson_iter_date_time(&it) / 1000;
    } else {
        out_val->type = CORM_INT64;
        out_val->v.i = bson_iter_as_int64(&it);
    }
}

corm_err_t
corm_mongo_aggregate_query(corm_t*                  db,
                           const struct corm_query* q,
                           corm_agg_op_t            op,
                           const char*              field,
                           corm_value_t*            out_val)
{
    mongo_conn_t* mc = db ? (mongo_conn_t*)db->conn : NULL;
    if (!mc || !mc->client || !q || !q->model || !out_val) {
        return CORM_ERR_NULL;
    }
    if (!corm_is_simple_identifier(corm_query_effective_table(q))) {
        return CORM_ERR_TYPE;
    }
    memset(out_val, 0, sizeof(*out_val));

    bson_t     filter;
    corm_err_t err = corm_mongo_build_filter(db, q, &filter);
    if (err != CORM_OK) {
        return err;
    }

    bson_t opts;
    bson_init(&opts);
    err = corm_mongo_append_session_opt(mc, &opts, db);
    if (err != CORM_OK || !corm_mongo_append_max_time_opt(db, &opts)) {
        bson_destroy(&opts);
        bson_destroy(&filter);
        return err != CORM_OK ? err : CORM_ERR_NOMEM;
    }

    mongoc_collection_t* coll =
        mongoc_client_get_collection(mc->client, mc->db_name, corm_query_effective_table(q));
    if (!coll) {
        bson_destroy(&opts);
        bson_destroy(&filter);
        return CORM_ERR_NOMEM;
    }

    if (op == CORM_AGG_COUNT) {
        bson_error_t merr;
        int64_t cnt = mongoc_collection_count_documents(coll, &filter, &opts, NULL, NULL, &merr);
        bson_destroy(&opts);
        bson_destroy(&filter);
        mongoc_collection_destroy(coll);
        if (cnt < 0) {
            corm_set_err_msg(db, "MongoDB count_documents failed: %s", merr.message);
            return CORM_ERR_BACKEND;
        }
        *out_val = (corm_value_t){.type = CORM_INT64, .is_null = false, .v.i = cnt};
        return CORM_OK;
    }

    const char* agg_key = NULL;
    if (!field) {
        err = CORM_ERR_NULL;
    } else if (!corm_is_simple_identifier(field) || strlen(field) + 2 > 160) {
        err = CORM_ERR_TYPE;
    } else {
        switch (op) {
        case CORM_AGG_SUM:
            agg_key = "$sum";
            break;
        case CORM_AGG_AVG:
            agg_key = "$avg";
            break;
        case CORM_AGG_MIN:
            agg_key = "$min";
            break;
        case CORM_AGG_MAX:
            agg_key = "$max";
            break;
        default:
            err = CORM_ERR_UNSUPPORTED;
            break;
        }
    }
    if (err != CORM_OK) {
        bson_destroy(&opts);
        bson_destroy(&filter);
        mongoc_collection_destroy(coll);
        return err;
    }

    char field_ref[160];
    snprintf(field_ref, sizeof(field_ref), "$%s", field);

    bson_t pipeline;
    err = mongo_build_agg_pipeline(&filter, agg_key, field_ref, &pipeline);
    if (err != CORM_OK) {
        bson_destroy(&opts);
        bson_destroy(&filter);
        mongoc_collection_destroy(coll);
        return err;
    }

    mongoc_cursor_t* cursor =
        mongoc_collection_aggregate(coll, MONGOC_QUERY_NONE, &pipeline, &opts, NULL);
    bson_destroy(&pipeline);
    bson_destroy(&opts);
    bson_destroy(&filter);
    if (!cursor) {
        mongoc_collection_destroy(coll);
        return CORM_ERR_NOMEM;
    }

    const bson_t* doc = NULL;
    mongo_extract_agg_val(mongoc_cursor_next(cursor, &doc) ? doc : NULL, op, out_val);

    bson_error_t merr;
    if (mongoc_cursor_error(cursor, &merr)) {
        corm_set_err_msg(db, "MongoDB aggregate failed: %s", merr.message);
        mongoc_cursor_destroy(cursor);
        mongoc_collection_destroy(coll);
        return CORM_ERR_BACKEND;
    }

    mongoc_cursor_destroy(cursor);
    mongoc_collection_destroy(coll);
    return CORM_OK;
}

#endif /* CORM_HAVE_MONGODB */
