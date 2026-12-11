#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef CORM_HAVE_MONGODB
#include <bson/bson.h>
#include <mongoc/mongoc.h>
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>
#endif

#include "corm/corm_pub.h"

#include "../internal/corm_internal.h"

/* ── MongoDB backend ── */

#define CORM_MONGO_LIKE_MAX_LEN 512
#define CORM_MONGO_LIKE_MAX_WILDCARDS 8

#ifdef CORM_HAVE_MONGODB

#define CORM_MONGO_MAX_HELD_LOCKS 16
#define CORM_MONGO_LOCK_LEASE_MS 30000LL

typedef struct {
    mongoc_client_t*         client;
    char                     db_name[128];
    mongoc_client_session_t* session;
    bool                     in_tx;
    int64_t                  last_insert_id_val;
    int                      rows_affected_val;
    char                     lock_owner[64];
    int64_t                  held_locks[CORM_MONGO_MAX_HELD_LOCKS];
    int                      held_lock_count;
} mongo_conn_t;

static pthread_once_t       g_mongo_once = PTHREAD_ONCE_INIT;
static atomic_uint_fast64_t g_mongo_owner_seq = 1;

#endif /* CORM_HAVE_MONGODB */

corm_err_t
corm_mongo_like_to_regex(const char* pattern, corm_strbuf_t* out)
{
    if (!pattern || !out) {
        return CORM_ERR_NULL;
    }
    size_t len = strlen(pattern);
    if (len > CORM_MONGO_LIKE_MAX_LEN) {
        return CORM_ERR_BOUNDS;
    }

    corm_err_t err = corm_strbuf_append(out, "^");
    if (err != CORM_OK) {
        corm_strbuf_free(out);
        return err;
    }
    int wildcard_groups = 0;
    for (const char* p = pattern; *p; p++) {
        if (*p == '%') {
            while (p[1] == '%') {
                p++;
            }
            wildcard_groups++;
            if (wildcard_groups > CORM_MONGO_LIKE_MAX_WILDCARDS) {
                corm_strbuf_free(out);
                return CORM_ERR_BOUNDS;
            }
            err = corm_strbuf_append(out, ".*");
        } else if (*p == '_') {
            err = corm_strbuf_append(out, ".");
        } else {
            if (strchr("\\.^$|?*+()[]{}", *p) != NULL) {
                err = corm_strbuf_appendn(out, "\\", 1);
                if (err != CORM_OK) {
                    corm_strbuf_free(out);
                    return err;
                }
            }
            err = corm_strbuf_appendn(out, p, 1);
        }
        if (err != CORM_OK) {
            corm_strbuf_free(out);
            return err;
        }
    }
    err = corm_strbuf_append(out, "$");
    if (err != CORM_OK) {
        corm_strbuf_free(out);
        return err;
    }
    return CORM_OK;
}

corm_err_t
corm_mongo_validate_model(const corm_model_t* model)
{
    if (!model) {
        return CORM_ERR_NULL;
    }
    if (!corm_is_simple_identifier(model->table_name)) {
        return CORM_ERR_TYPE;
    }
    if (model->field_count <= 0 || !model->fields) {
        return CORM_ERR_TYPE;
    }
    bool has_explicit_oid = false;
    bool has_primary_synth_oid = false;
    for (int i = 0; i < model->field_count; i++) {
        const char* name = model->fields[i].name;
        if (!corm_is_simple_identifier(name)) {
            return CORM_ERR_TYPE;
        }
        for (int j = 0; j < i; j++) {
            if (strcmp(model->fields[j].name, name) == 0) {
                return CORM_ERR_DUP;
            }
        }
        if (strcmp(name, "_id") == 0) {
            has_explicit_oid = true;
        } else if (model->fields[i].flags & CORM_FLAG_PRIMARY) {
            has_primary_synth_oid = true;
        }
    }
    if (has_explicit_oid && has_primary_synth_oid) {
        return CORM_ERR_DUP;
    }
    return CORM_OK;
}

corm_err_t
corm_mongo_validate_filter_query(corm_t* db, const corm_query_t* q)
{
    if (!q) {
        return CORM_OK;
    }
    if (q->build_err != CORM_OK) {
        if (db) {
            corm_set_err_msg(db, "MongoDB query has predicate build error");
        }
        return q->build_err;
    }
    if (q->model) {
        corm_err_t merr = corm_mongo_validate_model(q->model);
        if (merr != CORM_OK) {
            if (db) {
                corm_set_err_msg(db, "MongoDB model/field name must be a simple identifier");
            }
            return merr;
        }
    }
    if (q->joins.len > 0 || q->having.len > 0 || q->group.len > 0) {
        if (db) {
            corm_set_err_msg(db, "MongoDB backend does not support SQL JOIN/GROUP/HAVING");
        }
        return CORM_ERR_UNSUPPORTED;
    }
    if (q->distinct) {
        if (db) {
            corm_set_err_msg(db, "MongoDB backend does not support SQL DISTINCT");
        }
        return CORM_ERR_UNSUPPORTED;
    }
    if (q->preload_rel[0] != '\0') {
        if (db) {
            corm_set_err_msg(db, "MongoDB backend does not support relation preload");
        }
        return CORM_ERR_UNSUPPORTED;
    }
    if (q->returning.len > 0 || q->conflict_cols.len > 0 || q->conflict_action.len > 0) {
        if (db) {
            corm_set_err_msg(db, "MongoDB backend does not support SQL RETURNING or ON CONFLICT");
        }
        return CORM_ERR_UNSUPPORTED;
    }
    if (q->order.len > 0 && q->order_count == 0) {
        if (db) {
            corm_set_err_msg(db,
                             "MongoDB backend requires simple column ORDER BY clauses "
                             "(raw SQL ORDER expressions unsupported)");
        }
        return CORM_ERR_UNSUPPORTED;
    }
    if (q->select_cols.len > 0 && q->select_field_count == 0 &&
        strcmp(q->select_cols.buf ? q->select_cols.buf : "", "*") != 0) {
        if (db) {
            corm_set_err_msg(db, "MongoDB backend requires simple column projection in SELECT");
        }
        return CORM_ERR_UNSUPPORTED;
    }
    if (q->where.len > 0) {
        if (db) {
            corm_set_err_msg(db,
                             "MongoDB backend requires expression-tree WHERE "
                             "(corm_query_where_expr)");
        }
        return CORM_ERR_UNSUPPORTED;
    }
    return CORM_OK;
}

corm_err_t
corm_mongo_validate_update_query(corm_t* db, const corm_query_t* q)
{
    if (!q) {
        return CORM_ERR_NULL;
    }
    corm_err_t ferr = corm_mongo_validate_filter_query(db, q);
    if (ferr != CORM_OK) {
        return ferr;
    }
    if (q->set_count <= 0) {
        if (db) {
            corm_set_err_msg(
                db,
                "MongoDB update requires structured corm_query_set() (raw SQL SET unsupported)");
        }
        return CORM_ERR_UNSUPPORTED;
    }
    for (int i = 0; i < q->set_count; i++) {
        const char* f = q->set_items[i].field;
        if (!corm_is_simple_identifier(f)) {
            return CORM_ERR_TYPE;
        }
        if (strcmp(f, "_id") == 0) {
            if (db) {
                corm_set_err_msg(db, "MongoDB _id field is immutable and cannot be updated");
            }
            return CORM_ERR_TYPE;
        }
        for (int j = 0; j < i; j++) {
            if (strcmp(q->set_items[j].field, f) == 0) {
                if (db) {
                    corm_set_err_msg(db, "MongoDB update contains duplicate SET field");
                }
                return CORM_ERR_DUP;
            }
        }
    }
    return CORM_OK;
}

#ifdef CORM_HAVE_MONGODB

static void
mongo_global_init(void)
{
    mongoc_init();
}

static corm_err_t
mongo_append_session_opt(mongo_conn_t* mc, bson_t* opts, corm_t* db)
{
    if (!mc->session || !mc->in_tx) {
        return CORM_OK;
    }
    bson_error_t berr;
    if (!mongoc_client_session_append(mc->session, opts, &berr)) {
        corm_set_err_msg(db, "MongoDB session append failed: %s", berr.message);
        return CORM_ERR_BACKEND;
    }
    return CORM_OK;
}

static bool
mongo_append_max_time_opt(const corm_t* db, bson_t* opts)
{
    if (db && db->config.timeout_ms > 0) {
        return bson_append_int64(opts, "maxTimeMS", -1, db->config.timeout_ms);
    }
    return true;
}

static corm_err_t
mongo_open(corm_t* db, const char* dsn)
{
    pthread_once(&g_mongo_once, mongo_global_init);

    bson_error_t  berr;
    mongoc_uri_t* uri = mongoc_uri_new_with_error(dsn, &berr);
    if (!uri) {
        corm_set_err_msg(db, "Invalid MongoDB URI: %s", berr.message);
        return CORM_ERR_CONN;
    }

    if (db && db->config.timeout_ms > 0) {
        int64_t raw_tms = db->config.timeout_ms;
        int32_t tms = raw_tms > INT32_MAX ? INT32_MAX : (int32_t)raw_tms;
        if (!mongoc_uri_set_option_as_int32(uri, MONGOC_URI_CONNECTTIMEOUTMS, tms) ||
            !mongoc_uri_set_option_as_int32(uri, MONGOC_URI_SOCKETTIMEOUTMS, tms) ||
            !mongoc_uri_set_option_as_int32(uri, MONGOC_URI_SERVERSELECTIONTIMEOUTMS, tms)) {
            mongoc_uri_destroy(uri);
            corm_set_err_msg(db, "Failed to apply MongoDB timeout_ms URI options");
            return CORM_ERR_TYPE;
        }
    }

    const char* uri_db = mongoc_uri_get_database(uri);
    const char* db_name = (uri_db && uri_db[0]) ? uri_db : "corm";
    if (strlen(db_name) >= sizeof(((mongo_conn_t*)NULL)->db_name)) {
        mongoc_uri_destroy(uri);
        corm_set_err_msg(db, "MongoDB database name exceeds maximum length");
        return CORM_ERR_BOUNDS;
    }

    mongoc_client_t* client = mongoc_client_new_from_uri(uri);
    if (!client) {
        mongoc_uri_destroy(uri);
        corm_set_err_msg(db, "Failed to create MongoDB client");
        return CORM_ERR_NOMEM;
    }

    mongo_conn_t* mc = (mongo_conn_t*)corm_calloc(1, sizeof(mongo_conn_t));
    if (!mc) {
        mongoc_client_destroy(client);
        mongoc_uri_destroy(uri);
        return CORM_ERR_NOMEM;
    }

    mc->client = client;
    snprintf(mc->db_name, sizeof(mc->db_name), "%s", db_name);
    {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t seq = atomic_fetch_add_explicit(&g_mongo_owner_seq, 1, memory_order_relaxed);
        snprintf(mc->lock_owner,
                 sizeof(mc->lock_owner),
                 "corm-%ld-%" PRIu64 "-%" PRIu64,
                 (long)getpid(),
                 (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L),
                 seq);
    }
    mongoc_uri_destroy(uri);

    /* Verify connectivity immediately */
    bson_t cmd;
    bson_init(&cmd);
    if (!bson_append_int32(&cmd, "ping", -1, 1)) {
        bson_destroy(&cmd);
        mongoc_client_destroy(client);
        corm_free(mc);
        return CORM_ERR_NOMEM;
    }
    bson_t reply;
    bool   ok = mongoc_client_command_simple(client, mc->db_name, &cmd, NULL, &reply, &berr);
    bson_destroy(&cmd);
    bson_destroy(&reply);
    if (!ok) {
        corm_set_err_msg(db, "MongoDB ping failed: %s", berr.message);
        mongoc_client_destroy(client);
        corm_free(mc);
        return CORM_ERR_CONN;
    }

    db->conn = mc;
    return CORM_OK;
}

static corm_err_t
mongo_close(corm_t* db)
{
    mongo_conn_t* mc = db ? (mongo_conn_t*)db->conn : NULL;
    if (mc) {
        if (mc->client && mc->held_lock_count > 0) {
            mongoc_collection_t* lcoll =
                mongoc_client_get_collection(mc->client, mc->db_name, "_corm_locks");
            if (lcoll) {
                for (int i = 0; i < mc->held_lock_count; i++) {
                    bson_t lf;
                    bson_init(&lf);
                    if (bson_append_int64(&lf, "_id", -1, mc->held_locks[i]) &&
                        bson_append_utf8(&lf, "owner", -1, mc->lock_owner, -1)) {
                        (void)mongoc_collection_delete_one(lcoll, &lf, NULL, NULL, NULL);
                    }
                    bson_destroy(&lf);
                }
                mongoc_collection_destroy(lcoll);
            }
            mc->held_lock_count = 0;
        }
        if (mc->session) {
            if (mc->in_tx) {
                mongoc_client_session_abort_transaction(mc->session, NULL);
            }
            mongoc_client_session_destroy(mc->session);
            mc->session = NULL;
        }
        if (mc->client) {
            mongoc_client_destroy(mc->client);
            mc->client = NULL;
        }
        corm_free(mc);
        db->conn = NULL;
    }
    return CORM_OK;
}

static corm_err_t
mongo_ping(corm_t* db)
{
    mongo_conn_t* mc = db ? (mongo_conn_t*)db->conn : NULL;
    if (!mc || !mc->client) {
        return CORM_ERR_CLOSED;
    }
    bson_t cmd;
    bson_init(&cmd);
    if (!bson_append_int32(&cmd, "ping", -1, 1)) {
        bson_destroy(&cmd);
        return CORM_ERR_NOMEM;
    }
    bson_t       reply;
    bson_error_t berr;
    bool ok = mongoc_client_command_simple(mc->client, mc->db_name, &cmd, NULL, &reply, &berr);
    bson_destroy(&cmd);
    bson_destroy(&reply);
    if (!ok) {
        corm_set_err_msg(db, "MongoDB ping failed: %s", berr.message);
        return CORM_ERR_CONN;
    }
    return CORM_OK;
}

static corm_err_t
mongo_raw_exec(corm_t* db, const char* sql, corm_value_t* params, int param_count)
{
    (void)sql;
    (void)params;
    (void)param_count;
    corm_set_err_msg(db, "MongoDB backend does not support raw SQL execution");
    return CORM_ERR_UNSUPPORTED;
}

static corm_err_t
mongo_raw_exec2(corm_t*       db,
                const char*   sql,
                corm_value_t* params,
                int           param_count,
                int64_t*      out_last_id,
                int*          out_affected)
{
    (void)out_last_id;
    (void)out_affected;
    return mongo_raw_exec(db, sql, params, param_count);
}

static corm_err_t
mongo_raw_query(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, corm_result_t** out)
{
    (void)sql;
    (void)params;
    (void)param_count;
    if (out) {
        *out = NULL;
    }
    corm_set_err_msg(db, "MongoDB backend does not support raw SQL queries");
    return CORM_ERR_UNSUPPORTED;
}

static corm_err_t
mongo_begin(corm_t* db)
{
    mongo_conn_t* mc = db ? (mongo_conn_t*)db->conn : NULL;
    if (!mc || !mc->client) {
        return CORM_ERR_CLOSED;
    }
    bson_error_t berr;
    if (!mc->session) {
        mc->session = mongoc_client_start_session(mc->client, NULL, &berr);
        if (!mc->session) {
            corm_set_err_msg(db, "MongoDB transactions unsupported: %s", berr.message);
            return CORM_ERR_UNSUPPORTED;
        }
    }
    if (!mongoc_client_session_start_transaction(mc->session, NULL, &berr)) {
        corm_set_err_msg(db, "MongoDB start transaction failed: %s", berr.message);
        return CORM_ERR_UNSUPPORTED;
    }
    mc->in_tx = true;
    return CORM_OK;
}

static corm_err_t
mongo_commit(corm_t* db)
{
    mongo_conn_t* mc = db ? (mongo_conn_t*)db->conn : NULL;
    if (!mc || !mc->session || !mc->in_tx) {
        return CORM_ERR_TX;
    }
    bson_t       reply;
    bson_error_t berr;
    bool         ok = mongoc_client_session_commit_transaction(mc->session, &reply, &berr);
    bson_destroy(&reply);
    mc->in_tx = false;
    if (!ok) {
        corm_set_err_msg(db, "MongoDB commit failed: %s", berr.message);
        return CORM_ERR_TX;
    }
    return CORM_OK;
}

static corm_err_t
mongo_rollback(corm_t* db)
{
    mongo_conn_t* mc = db ? (mongo_conn_t*)db->conn : NULL;
    if (!mc || !mc->session || !mc->in_tx) {
        return CORM_ERR_TX;
    }
    bson_error_t berr;
    bool         ok = mongoc_client_session_abort_transaction(mc->session, &berr);
    mc->in_tx = false;
    if (!ok) {
        corm_set_err_msg(db, "MongoDB abort failed: %s", berr.message);
        return CORM_ERR_TX;
    }
    return CORM_OK;
}

static int64_t
mongo_last_id(corm_t* db)
{
    mongo_conn_t* mc = db ? (mongo_conn_t*)db->conn : NULL;
    return mc ? mc->last_insert_id_val : 0;
}

static int
mongo_affected(corm_t* db)
{
    mongo_conn_t* mc = db ? (mongo_conn_t*)db->conn : NULL;
    return mc ? mc->rows_affected_val : 0;
}

/* ── BSON helpers ── */

static bool
bson_append_corm_value(bson_t* doc, const char* key, const corm_value_t* v)
{
    if (!v || v->is_null) {
        return bson_append_null(doc, key, -1);
    }
    switch (v->type) {
    case CORM_INT:
    case CORM_INT64:
    case CORM_DATETIME:
        return bson_append_int64(doc, key, -1, v->v.i);
    case CORM_FLOAT:
    case CORM_DOUBLE:
        return bson_append_double(doc, key, -1, v->v.f);
    case CORM_BOOL:
        return bson_append_bool(doc, key, -1, v->v.b);
    case CORM_STRING:
    case CORM_TEXT:
    case CORM_JSON:
    case CORM_JSONB:
        if (!v->v.s) {
            return bson_append_null(doc, key, -1);
        }
        return bson_append_utf8(doc, key, -1, v->v.s, -1);
    case CORM_BLOB: {
        if (corm_validate_param_bounds(CORM_BACKEND_MONGODB, v) != CORM_OK) {
            return false;
        }
        static const uint8_t empty_blob = 0;
        const uint8_t*       bptr = v->v.blob.data ? v->v.blob.data : &empty_blob;
        return bson_append_binary(doc, key, -1, BSON_SUBTYPE_BINARY, bptr, (uint32_t)v->v.blob.len);
    }
    default:
        return bson_append_null(doc, key, -1);
    }
}

static corm_err_t
mongo_expr_to_bson(corm_t* db, const corm_expr_t* e, bson_t* out, int depth)
{
    if (!e) {
        return CORM_ERR_NULL;
    }
    if (depth > CORM_EXPR_MAX_DEPTH) {
        corm_set_err_msg(db, "MongoDB expression nesting exceeds maximum depth");
        return CORM_ERR_BOUNDS;
    }

    switch (e->type) {
    case CORM_EXPR_BINOP: {
        corm_expr_binop_t op = e->data.bin.op;
        if (op == CORM_EXPR_OP_AND || op == CORM_EXPR_OP_OR) {
            const char* key = (op == CORM_EXPR_OP_AND) ? "$and" : "$or";
            bson_t      arr;
            if (!bson_append_array_begin(out, key, -1, &arr)) {
                return CORM_ERR_NOMEM;
            }
            bson_t lhs, rhs;
            bson_init(&lhs);
            corm_err_t err = mongo_expr_to_bson(db, e->data.bin.left, &lhs, depth + 1);
            if (err != CORM_OK) {
                bson_destroy(&lhs);
                bson_append_array_end(out, &arr);
                return err;
            }
            if (!bson_append_document(&arr, "0", -1, &lhs)) {
                bson_destroy(&lhs);
                bson_append_array_end(out, &arr);
                return CORM_ERR_NOMEM;
            }
            bson_destroy(&lhs);

            bson_init(&rhs);
            err = mongo_expr_to_bson(db, e->data.bin.right, &rhs, depth + 1);
            if (err != CORM_OK) {
                bson_destroy(&rhs);
                bson_append_array_end(out, &arr);
                return err;
            }
            if (!bson_append_document(&arr, "1", -1, &rhs)) {
                bson_destroy(&rhs);
                bson_append_array_end(out, &arr);
                return CORM_ERR_NOMEM;
            }
            bson_destroy(&rhs);

            if (!bson_append_array_end(out, &arr)) {
                return CORM_ERR_NOMEM;
            }
            return CORM_OK;
        }

        if (!e->data.bin.left || e->data.bin.left->type != CORM_EXPR_COLUMN) {
            corm_set_err_msg(db, "MongoDB expressions require column name on left side");
            return CORM_ERR_UNSUPPORTED;
        }
        const char* col = e->data.bin.left->data.col.name;
        if (!corm_is_simple_identifier(col)) {
            corm_set_err_msg(db, "MongoDB field name must be a simple identifier");
            return CORM_ERR_TYPE;
        }

        if (op == CORM_EXPR_OP_IN) {
            if (!e->data.bin.right || e->data.bin.right->type != CORM_EXPR_LIST) {
                return CORM_ERR_UNSUPPORTED;
            }
            const corm_expr_list_t* list = &e->data.bin.right->data.list;
            bson_t                  sub, arr;
            if (!bson_append_document_begin(out, col, -1, &sub)) {
                return CORM_ERR_NOMEM;
            }
            if (!bson_append_array_begin(&sub, "$in", -1, &arr)) {
                bson_append_document_end(out, &sub);
                return CORM_ERR_NOMEM;
            }
            for (int i = 0; i < list->count; i++) {
                char idx[16];
                snprintf(idx, sizeof(idx), "%d", i);
                if (!bson_append_corm_value(&arr, idx, &list->items[i])) {
                    bson_append_array_end(&sub, &arr);
                    bson_append_document_end(out, &sub);
                    return CORM_ERR_NOMEM;
                }
            }
            if (!bson_append_array_end(&sub, &arr) || !bson_append_document_end(out, &sub)) {
                return CORM_ERR_NOMEM;
            }
            return CORM_OK;
        }

        if (!e->data.bin.right || e->data.bin.right->type != CORM_EXPR_LITERAL) {
            corm_set_err_msg(db, "MongoDB expressions require literal value on right side");
            return CORM_ERR_UNSUPPORTED;
        }
        const corm_value_t* val = &e->data.bin.right->data.lit.value;

        if (op == CORM_EXPR_OP_EQ) {
            if (!bson_append_corm_value(out, col, val)) {
                return CORM_ERR_NOMEM;
            }
            return CORM_OK;
        }
        if (op == CORM_EXPR_OP_LIKE) {
            if (val->is_null || (val->type != CORM_TEXT && val->type != CORM_STRING) || !val->v.s) {
                return CORM_ERR_TYPE;
            }
            corm_strbuf_t re;
            corm_strbuf_init(&re);
            corm_err_t lerr = corm_mongo_like_to_regex(val->v.s, &re);
            if (lerr != CORM_OK) {
                corm_strbuf_free(&re);
                return lerr;
            }
            bool ok = bson_append_regex(out, col, -1, corm_strbuf_cstr(&re), "s");
            corm_strbuf_free(&re);
            return ok ? CORM_OK : CORM_ERR_NOMEM;
        }

        const char* mop = NULL;
        switch (op) {
        case CORM_EXPR_OP_NEQ:
            mop = "$ne";
            break;
        case CORM_EXPR_OP_GT:
            mop = "$gt";
            break;
        case CORM_EXPR_OP_GE:
            mop = "$gte";
            break;
        case CORM_EXPR_OP_LT:
            mop = "$lt";
            break;
        case CORM_EXPR_OP_LE:
            mop = "$lte";
            break;
        default:
            return CORM_ERR_UNSUPPORTED;
        }
        bson_t sub;
        if (!bson_append_document_begin(out, col, -1, &sub)) {
            return CORM_ERR_NOMEM;
        }
        if (!bson_append_corm_value(&sub, mop, val)) {
            bson_append_document_end(out, &sub);
            return CORM_ERR_NOMEM;
        }
        return bson_append_document_end(out, &sub) ? CORM_OK : CORM_ERR_NOMEM;
    }
    case CORM_EXPR_UNOP: {
        if (!e->data.unop.operand || e->data.unop.operand->type != CORM_EXPR_COLUMN) {
            return CORM_ERR_UNSUPPORTED;
        }
        const char* col = e->data.unop.operand->data.col.name;
        if (!corm_is_simple_identifier(col)) {
            corm_set_err_msg(db, "MongoDB field name must be a simple identifier");
            return CORM_ERR_TYPE;
        }
        if (e->data.unop.op == CORM_EXPR_UNOP_IS_NULL) {
            return bson_append_null(out, col, -1) ? CORM_OK : CORM_ERR_NOMEM;
        }
        bson_t sub;
        if (!bson_append_document_begin(out, col, -1, &sub)) {
            return CORM_ERR_NOMEM;
        }
        if (!bson_append_null(&sub, "$ne", -1)) {
            bson_append_document_end(out, &sub);
            return CORM_ERR_NOMEM;
        }
        return bson_append_document_end(out, &sub) ? CORM_OK : CORM_ERR_NOMEM;
    }
    case CORM_EXPR_NOT: {
        bson_t arr, inner;
        if (!bson_append_array_begin(out, "$nor", -1, &arr)) {
            return CORM_ERR_NOMEM;
        }
        bson_init(&inner);
        corm_err_t err = mongo_expr_to_bson(db, e->data.unop.operand, &inner, depth + 1);
        if (err != CORM_OK) {
            bson_destroy(&inner);
            bson_append_array_end(out, &arr);
            return err;
        }
        if (!bson_append_document(&arr, "0", -1, &inner)) {
            bson_destroy(&inner);
            bson_append_array_end(out, &arr);
            return CORM_ERR_NOMEM;
        }
        bson_destroy(&inner);
        return bson_append_array_end(out, &arr) ? CORM_OK : CORM_ERR_NOMEM;
    }
    default:
        corm_set_err_msg(db, "Unsupported MongoDB expression node");
        return CORM_ERR_UNSUPPORTED;
    }
}

static corm_err_t
mongo_build_filter(corm_t* db, const corm_query_t* q, bson_t* filter)
{
    bson_init(filter);
    if (!q) {
        return CORM_OK;
    }
    corm_err_t verr = corm_mongo_validate_filter_query(db, q);
    if (verr != CORM_OK) {
        bson_destroy(filter);
        return verr;
    }

    const char* sd_field = NULL;
    if (q->model && !q->unscoped) {
        for (int i = 0; i < q->model->field_count; i++) {
            if (q->model->fields[i].flags & CORM_FLAG_SOFT_DELETE) {
                sd_field = q->model->fields[i].name;
                break;
            }
        }
    }

    if (q->expr_where && sd_field) {
        bson_t arr, expr_doc, sd_doc;
        if (!bson_append_array_begin(filter, "$and", -1, &arr)) {
            bson_destroy(filter);
            return CORM_ERR_NOMEM;
        }
        bson_init(&expr_doc);
        corm_err_t err = mongo_expr_to_bson(db, q->expr_where, &expr_doc, 0);
        if (err != CORM_OK) {
            bson_destroy(&expr_doc);
            bson_append_array_end(filter, &arr);
            bson_destroy(filter);
            return err;
        }
        if (!bson_append_document(&arr, "0", -1, &expr_doc)) {
            bson_destroy(&expr_doc);
            bson_append_array_end(filter, &arr);
            bson_destroy(filter);
            return CORM_ERR_NOMEM;
        }
        bson_destroy(&expr_doc);

        bson_init(&sd_doc);
        if (!bson_append_null(&sd_doc, sd_field, -1) ||
            !bson_append_document(&arr, "1", -1, &sd_doc)) {
            bson_destroy(&sd_doc);
            bson_append_array_end(filter, &arr);
            bson_destroy(filter);
            return CORM_ERR_NOMEM;
        }
        bson_destroy(&sd_doc);
        if (!bson_append_array_end(filter, &arr)) {
            bson_destroy(filter);
            return CORM_ERR_NOMEM;
        }
        return CORM_OK;
    }

    if (q->expr_where) {
        corm_err_t err = mongo_expr_to_bson(db, q->expr_where, filter, 0);
        if (err != CORM_OK) {
            bson_destroy(filter);
            return err;
        }
    } else if (sd_field) {
        if (!bson_append_null(filter, sd_field, -1)) {
            bson_destroy(filter);
            return CORM_ERR_NOMEM;
        }
    }

    return CORM_OK;
}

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

        if (!bson_append_corm_value(doc, f->name, &v)) {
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

static corm_err_t
mongo_insert_record(corm_t*                  db,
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
    berr = mongo_append_session_opt(mc, &opts, db);
    if (berr != CORM_OK) {
        bson_destroy(&opts);
        bson_destroy(&doc);
        return berr;
    }

    mongoc_collection_t* coll =
        mongoc_client_get_collection(mc->client, mc->db_name, model->table_name);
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

static corm_err_t
mongo_insert_batch(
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
    corm_err_t serr = mongo_append_session_opt(mc, &opts, db);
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

static corm_err_t
mongo_find_query(corm_t* db, const struct corm_query* q, struct corm_result** out)
{
    mongo_conn_t* mc = db ? (mongo_conn_t*)db->conn : NULL;
    if (!mc || !mc->client || !q || !q->model || !out) {
        return CORM_ERR_NULL;
    }
    if (!corm_is_simple_identifier(q->model->table_name)) {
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
    corm_err_t err = mongo_build_filter(db, q, &filter);
    if (err != CORM_OK) {
        return err;
    }

    bson_t opts;
    bson_init(&opts);
    err = mongo_append_session_opt(mc, &opts, db);
    if (err != CORM_OK) {
        bson_destroy(&opts);
        bson_destroy(&filter);
        return err;
    }
    if (!mongo_append_max_time_opt(db, &opts)) {
        bson_destroy(&opts);
        bson_destroy(&filter);
        return CORM_ERR_NOMEM;
    }

    if (q->limit > 0 && !bson_append_int64(&opts, "limit", -1, q->limit)) {
        bson_destroy(&opts);
        bson_destroy(&filter);
        return CORM_ERR_NOMEM;
    }
    if (q->offset > 0 && !bson_append_int64(&opts, "skip", -1, q->offset)) {
        bson_destroy(&opts);
        bson_destroy(&filter);
        return CORM_ERR_NOMEM;
    }
    if (q->order_count > 0) {
        bson_t sort_doc;
        if (!bson_append_document_begin(&opts, "sort", -1, &sort_doc)) {
            bson_destroy(&opts);
            bson_destroy(&filter);
            return CORM_ERR_NOMEM;
        }
        for (int i = 0; i < q->order_count; i++) {
            if (!bson_append_int32(
                    &sort_doc, q->order_items[i].field, -1, q->order_items[i].desc ? -1 : 1)) {
                bson_append_document_end(&opts, &sort_doc);
                bson_destroy(&opts);
                bson_destroy(&filter);
                return CORM_ERR_NOMEM;
            }
        }
        if (!bson_append_document_end(&opts, &sort_doc)) {
            bson_destroy(&opts);
            bson_destroy(&filter);
            return CORM_ERR_NOMEM;
        }
    }
    if (q->select_field_count > 0) {
        bson_t proj_doc;
        if (!bson_append_document_begin(&opts, "projection", -1, &proj_doc)) {
            bson_destroy(&opts);
            bson_destroy(&filter);
            return CORM_ERR_NOMEM;
        }
        for (int i = 0; i < q->select_field_count; i++) {
            if (!bson_append_int32(&proj_doc, q->select_fields[i], -1, 1)) {
                bson_append_document_end(&opts, &proj_doc);
                bson_destroy(&opts);
                bson_destroy(&filter);
                return CORM_ERR_NOMEM;
            }
        }
        if (!bson_append_document_end(&opts, &proj_doc)) {
            bson_destroy(&opts);
            bson_destroy(&filter);
            return CORM_ERR_NOMEM;
        }
    }

    mongoc_collection_t* coll =
        mongoc_client_get_collection(mc->client, mc->db_name, q->model->table_name);
    mongoc_cursor_t* cursor = mongoc_collection_find_with_opts(coll, &filter, &opts, NULL);
    bson_destroy(&opts);
    bson_destroy(&filter);

    /* Collect BSON documents dynamically */
    int           doc_count = 0, doc_cap = 0;
    bson_t**      docs = NULL;
    const bson_t* cur_doc = NULL;
    while (mongoc_cursor_next(cursor, &cur_doc)) {
        if (doc_count >= doc_cap) {
            int      new_cap = doc_cap == 0 ? 16 : doc_cap * 2;
            bson_t** next = (bson_t**)corm_realloc(docs, (size_t)new_cap * sizeof(bson_t*));
            if (!next) {
                for (int i = 0; i < doc_count; i++) {
                    bson_destroy(docs[i]);
                }
                corm_free(docs);
                mongoc_cursor_destroy(cursor);
                mongoc_collection_destroy(coll);
                return CORM_ERR_NOMEM;
            }
            docs = next;
            doc_cap = new_cap;
        }
        docs[doc_count] = bson_copy(cur_doc);
        if (!docs[doc_count]) {
            for (int i = 0; i < doc_count; i++) {
                bson_destroy(docs[i]);
            }
            corm_free(docs);
            mongoc_cursor_destroy(cursor);
            mongoc_collection_destroy(coll);
            return CORM_ERR_NOMEM;
        }
        doc_count++;
    }

    bson_error_t merr;
    if (mongoc_cursor_error(cursor, &merr)) {
        corm_set_err_msg(db, "MongoDB find failed: %s", merr.message);
        for (int i = 0; i < doc_count; i++) {
            bson_destroy(docs[i]);
        }
        corm_free(docs);
        mongoc_cursor_destroy(cursor);
        mongoc_collection_destroy(coll);
        return CORM_ERR_BACKEND;
    }
    mongoc_cursor_destroy(cursor);
    mongoc_collection_destroy(coll);

    /* Determine result columns from select_fields or model definition */
    int col_count = q->select_field_count > 0 ? q->select_field_count : q->model->field_count;
    if (col_count <= 0) {
        for (int i = 0; i < doc_count; i++) {
            bson_destroy(docs[i]);
        }
        corm_free(docs);
        return CORM_ERR_TYPE;
    }
    corm_result_t* res = corm_result_new(col_count, doc_count);
    if (!res) {
        for (int i = 0; i < doc_count; i++) {
            bson_destroy(docs[i]);
        }
        corm_free(docs);
        return CORM_ERR_NOMEM;
    }

    for (int c = 0; c < col_count; c++) {
        const char* cname =
            q->select_field_count > 0 ? q->select_fields[c] : q->model->fields[c].name;
        corm_field_t* mf = corm_find_field(q->model, cname);
        res->column_names[c] = corm_strdup(cname ? cname : "");
        if (!res->column_names[c]) {
            corm_result_release(res);
            for (int i = 0; i < doc_count; i++) {
                bson_destroy(docs[i]);
            }
            corm_free(docs);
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
                    for (int i = r; i < doc_count; i++) {
                        bson_destroy(docs[i]);
                    }
                    corm_free(docs);
                    return CORM_ERR_NOMEM;
                }
            } else {
                res->rows[r][c].type = res->column_types[c];
                res->rows[r][c].is_null = true;
            }
        }
        bson_destroy(docs[r]);
    }
    corm_free(docs);

    *out = res;
    return CORM_OK;
}

static corm_err_t
mongo_update_query(corm_t* db, const struct corm_query* q, int* out_affected)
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
    corm_err_t err = mongo_build_filter(db, q, &filter);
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
        if (!bson_append_corm_value(&set_doc, q->set_items[i].field, &q->set_items[i].value)) {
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
    err = mongo_append_session_opt(mc, &opts, db);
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
        mongoc_client_get_collection(mc->client, mc->db_name, q->model->table_name);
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

static corm_err_t
mongo_delete_query(corm_t* db, const struct corm_query* q, int* out_affected)
{
    mongo_conn_t* mc = db ? (mongo_conn_t*)db->conn : NULL;
    if (!mc || !mc->client || !q || !q->model) {
        return CORM_ERR_NULL;
    }
    if (!corm_is_simple_identifier(q->model->table_name)) {
        return CORM_ERR_TYPE;
    }

    bson_t     filter;
    corm_err_t err = mongo_build_filter(db, q, &filter);
    if (err != CORM_OK) {
        return err;
    }

    bson_t opts;
    bson_init(&opts);
    err = mongo_append_session_opt(mc, &opts, db);
    if (err != CORM_OK) {
        bson_destroy(&opts);
        bson_destroy(&filter);
        return err;
    }
    /* Note: mongoc_collection_delete_many does not accept maxTimeMS in opts
     * (socketTimeoutMS in mongo_open() already bounds write operations). */

    mongoc_collection_t* coll =
        mongoc_client_get_collection(mc->client, mc->db_name, q->model->table_name);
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
mongo_aggregate_query(corm_t*                  db,
                      const struct corm_query* q,
                      corm_agg_op_t            op,
                      const char*              field,
                      corm_value_t*            out_val)
{
    mongo_conn_t* mc = db ? (mongo_conn_t*)db->conn : NULL;
    if (!mc || !mc->client || !q || !q->model || !out_val) {
        return CORM_ERR_NULL;
    }
    if (!corm_is_simple_identifier(q->model->table_name)) {
        return CORM_ERR_TYPE;
    }
    memset(out_val, 0, sizeof(*out_val));

    bson_t     filter;
    corm_err_t err = mongo_build_filter(db, q, &filter);
    if (err != CORM_OK) {
        return err;
    }

    bson_t opts;
    bson_init(&opts);
    err = mongo_append_session_opt(mc, &opts, db);
    if (err != CORM_OK) {
        bson_destroy(&opts);
        bson_destroy(&filter);
        return err;
    }
    if (!mongo_append_max_time_opt(db, &opts)) {
        bson_destroy(&opts);
        bson_destroy(&filter);
        return CORM_ERR_NOMEM;
    }

    mongoc_collection_t* coll =
        mongoc_client_get_collection(mc->client, mc->db_name, q->model->table_name);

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

    if (!field) {
        bson_destroy(&opts);
        bson_destroy(&filter);
        mongoc_collection_destroy(coll);
        return CORM_ERR_NULL;
    }
    if (!corm_is_simple_identifier(field) || strlen(field) + 2 > 160) {
        bson_destroy(&opts);
        bson_destroy(&filter);
        mongoc_collection_destroy(coll);
        return CORM_ERR_TYPE;
    }

    const char* agg_key = NULL;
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
        bson_destroy(&opts);
        bson_destroy(&filter);
        mongoc_collection_destroy(coll);
        return CORM_ERR_UNSUPPORTED;
    }

    char field_ref[160];
    snprintf(field_ref, sizeof(field_ref), "$%s", field);

    bson_t pipeline;
    bson_init(&pipeline);
    {
        bson_t stages, stage0, stage1, grp_doc, agg_op_doc;
        bool   ok = true;
        if (!bson_append_array_begin(&pipeline, "pipeline", -1, &stages)) {
            ok = false;
        } else {
            if (bson_append_document_begin(&stages, "0", -1, &stage0)) {
                if (!bson_append_document(&stage0, "$match", -1, &filter)) {
                    ok = false;
                }
                if (!bson_append_document_end(&stages, &stage0)) {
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
                        if (!bson_append_utf8(&agg_op_doc, agg_key, -1, field_ref, -1)) {
                            ok = false;
                        }
                        if (!bson_append_document_end(&grp_doc, &agg_op_doc)) {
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
            if (!bson_append_array_end(&pipeline, &stages)) {
                ok = false;
            }
        }
        if (!ok) {
            bson_destroy(&pipeline);
            bson_destroy(&opts);
            bson_destroy(&filter);
            mongoc_collection_destroy(coll);
            return CORM_ERR_NOMEM;
        }
    }

    mongoc_cursor_t* cursor =
        mongoc_collection_aggregate(coll, MONGOC_QUERY_NONE, &pipeline, &opts, NULL);
    bson_destroy(&pipeline);
    bson_destroy(&opts);
    bson_destroy(&filter);

    const bson_t* doc = NULL;
    if (mongoc_cursor_next(cursor, &doc)) {
        bson_iter_t it;
        if (bson_iter_init_find(&it, doc, "val")) {
            bson_type_t btype = bson_iter_type(&it);
            if (btype == BSON_TYPE_NULL || btype == BSON_TYPE_UNDEFINED) {
                out_val->is_null = true;
            } else if (op == CORM_AGG_SUM || op == CORM_AGG_AVG) {
                out_val->type = CORM_DOUBLE;
                out_val->v.f = bson_iter_as_double(&it);
            } else if (btype == BSON_TYPE_DOUBLE) {
                out_val->type = CORM_DOUBLE;
                out_val->v.f = bson_iter_as_double(&it);
            } else if (btype == BSON_TYPE_DATE_TIME) {
                out_val->type = CORM_DATETIME;
                out_val->v.i = bson_iter_date_time(&it) / 1000;
            } else {
                out_val->type = CORM_INT64;
                out_val->v.i = bson_iter_as_int64(&it);
            }
        } else {
            out_val->is_null = true;
        }
    } else {
        out_val->is_null = true;
    }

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

static corm_err_t
mongo_advisory_lock(corm_t* db, int64_t lock_id)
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

        bson_t filter, or_arr, b0, b1, exp_doc, update, set_doc, opts, reply;
        bson_init(&filter);
        bson_init(&update);
        bson_init(&opts);

        bool ok_build = bson_append_int64(&filter, "_id", -1, lock_id) &&
                        bson_append_array_begin(&filter, "$or", -1, &or_arr);
        if (ok_build) {
            if (bson_append_document_begin(&or_arr, "0", -1, &b0)) {
                if (bson_append_document_begin(&b0, "expires_at", -1, &exp_doc)) {
                    if (!bson_append_int64(&exp_doc, "$lte", -1, now_utc)) {
                        ok_build = false;
                    }
                    if (!bson_append_document_end(&b0, &exp_doc)) {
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
                if (!bson_append_utf8(&b1, "owner", -1, mc->lock_owner, -1)) {
                    ok_build = false;
                }
                if (!bson_append_document_end(&or_arr, &b1)) {
                    ok_build = false;
                }
            } else {
                ok_build = false;
            }
            if (!bson_append_array_end(&filter, &or_arr)) {
                ok_build = false;
            }
        }

        if (ok_build) {
            if (bson_append_document_begin(&update, "$set", -1, &set_doc)) {
                if (!bson_append_utf8(&set_doc, "owner", -1, mc->lock_owner, -1) ||
                    !bson_append_int64(&set_doc, "expires_at", -1, expires_at)) {
                    ok_build = false;
                }
                if (!bson_append_document_end(&update, &set_doc)) {
                    ok_build = false;
                }
            } else {
                ok_build = false;
            }
        }

        if (ok_build && !bson_append_bool(&opts, "upsert", -1, true)) {
            ok_build = false;
        }

        if (!ok_build) {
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

static corm_err_t
mongo_advisory_unlock(corm_t* db, int64_t lock_id)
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

static corm_err_t
mongo_create_index(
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

static corm_err_t
mongo_describe_indexes(corm_t* db, const char* table_name, corm_index_info_t** out, int* count)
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

static corm_err_t
mongo_drop_index(corm_t* db, const char* table, const char* name)
{
    mongo_conn_t* mc = db ? (mongo_conn_t*)db->conn : NULL;
    if (!mc || !mc->client || !name) {
        return CORM_ERR_NULL;
    }
    if (!corm_is_simple_identifier(name) || (table && !corm_is_simple_identifier(table))) {
        return CORM_ERR_TYPE;
    }

    char        found_tbl[128] = "";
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
                    snprintf(found_tbl, sizeof(found_tbl), "%s", colls[i]);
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

static corm_err_t
mongo_ensure_model(corm_t* db, const struct corm_model* model)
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
        corm_err_t cerr = mongo_create_index(
            db, model->table_name, f->name, NULL, is_unique ? CORM_FLAG_UNIQUE : 0);
        if (cerr != CORM_OK) {
            return cerr;
        }
    }

    return CORM_OK;
}

static corm_backend_t mongodb_backend = {
    .name = "mongodb",
    .type = CORM_BACKEND_MONGODB,
    .open = mongo_open,
    .close = mongo_close,
    .ping = mongo_ping,
    .exec = mongo_raw_exec,
    .query = mongo_raw_query,
    .begin = mongo_begin,
    .commit = mongo_commit,
    .rollback = mongo_rollback,
    .last_insert_id = mongo_last_id,
    .rows_affected = mongo_affected,
    .describe_indexes = mongo_describe_indexes,
    .advisory_lock = mongo_advisory_lock,
    .advisory_unlock = mongo_advisory_unlock,
    .exec2 = mongo_raw_exec2,
    .find_query = mongo_find_query,
    .insert_record = mongo_insert_record,
    .insert_batch = mongo_insert_batch,
    .update_query = mongo_update_query,
    .delete_query = mongo_delete_query,
    .aggregate_query = mongo_aggregate_query,
    .ensure_model = mongo_ensure_model,
    .create_index = mongo_create_index,
    .drop_index = mongo_drop_index,
};

__attribute__((constructor)) static void
mongo_register(void)
{
    corm_register_backend(CORM_BACKEND_MONGODB, &mongodb_backend);
}

corm_err_t
corm_register_mongodb_backend(void)
{
    return corm_register_backend(CORM_BACKEND_MONGODB, &mongodb_backend);
}

#else  /* CORM_HAVE_MONGODB */

static corm_backend_t mongodb_stub_backend = {
    .name = "mongodb (unavailable)",
    .type = CORM_BACKEND_MONGODB,
};

__attribute__((constructor)) static void
mongo_stub_register(void)
{
    corm_register_backend(CORM_BACKEND_MONGODB, &mongodb_stub_backend);
}

corm_err_t
corm_register_mongodb_backend(void)
{
    return corm_register_backend(CORM_BACKEND_MONGODB, &mongodb_stub_backend);
}

#endif /* CORM_HAVE_MONGODB */
