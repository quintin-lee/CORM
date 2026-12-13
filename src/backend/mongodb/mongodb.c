/**
 * @file mongodb.c
 * @brief MongoDB libmongoc core lifecycle, session transactions, LIKE regex, and BSON filter AST.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef CORM_HAVE_MONGODB
#include <bson/bson.h>
#include <mongoc/mongoc.h>
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#include <unistd.h>
#endif

#include "corm/corm.h"

#include "internal/corm_internal.h"
#include "mongodb_internal.h"

/* ── MongoDB backend ── */

#define CORM_MONGO_LIKE_MAX_LEN 512
#define CORM_MONGO_LIKE_MAX_WILDCARDS 8

#ifdef CORM_HAVE_MONGODB

static pthread_once_t       g_mongo_once = PTHREAD_ONCE_INIT;
static atomic_uint_fast64_t g_mongo_owner_seq = 1;

#endif /* CORM_HAVE_MONGODB */

/* Convert SQL LIKE pattern ('%' / '_') into bounded anchored regex (guards against ReDoS). */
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

/* Enforce MongoDB collection/field identifier rules and fail closed on duplicate `_id`. */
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

/* Fail closed on SQL-only clauses (JOIN/GROUP BY/HAVING/raw/DISTINCT) unsupported in Mongo. */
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
    if (q->preload_count > 0) {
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

/* Referenced only by address via pthread_once — keep. */
static void
mongo_global_init(void)
{
    mongoc_init();
}

corm_err_t
corm_mongo_append_session_opt(mongo_conn_t* mc, bson_t* opts, corm_t* db)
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

bool
corm_mongo_append_max_time_opt(const corm_t* db, bson_t* opts)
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
                 (uint64_t)ts.tv_sec * UINT64_C(1000) + (uint64_t)(ts.tv_nsec / 1000000L),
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
        if (berr.code == 18 ||
            (berr.domain == MONGOC_ERROR_CLIENT && berr.code == MONGOC_ERROR_CLIENT_AUTHENTICATE)) {
            return CORM_ERR_AUTH;
        }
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
    if (mc->in_tx) {
        return CORM_ERR_TX;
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

bool
corm_mongo_bson_append_value(bson_t* doc, const char* key, const corm_value_t* v)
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

static corm_err_t mongo_expr_to_bson(corm_t* db, const corm_expr_t* e, bson_t* out, int depth);

static corm_err_t
mongo_expr_binop_logical(corm_t*            db,
                         corm_expr_binop_t  op,
                         const corm_expr_t* left,
                         const corm_expr_t* right,
                         bson_t*            out,
                         int                depth)
{
    const char* key = (op == CORM_EXPR_OP_AND) ? "$and" : "$or";
    bson_t      arr;
    if (!bson_append_array_begin(out, key, -1, &arr)) {
        return CORM_ERR_NOMEM;
    }

    const corm_expr_t* sides[2] = {left, right};
    const char*        labels[2] = {"0", "1"};
    for (int i = 0; i < 2; i++) {
        bson_t sub;
        bson_init(&sub);
        corm_err_t err = mongo_expr_to_bson(db, sides[i], &sub, depth + 1);
        if (err != CORM_OK) {
            bson_destroy(&sub);
            bson_append_array_end(out, &arr);
            return err;
        }
        if (!bson_append_document(&arr, labels[i], -1, &sub)) {
            bson_destroy(&sub);
            bson_append_array_end(out, &arr);
            return CORM_ERR_NOMEM;
        }
        bson_destroy(&sub);
    }

    return bson_append_array_end(out, &arr) ? CORM_OK : CORM_ERR_NOMEM;
}

static corm_err_t
mongo_expr_binop_in(const char* col, const corm_expr_t* right, bson_t* out)
{
    if (!right || right->type != CORM_EXPR_LIST) {
        return CORM_ERR_UNSUPPORTED;
    }
    const corm_expr_list_t* list = &right->data.list;
    bson_t                  sub;
    bson_t                  arr;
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
        if (!corm_mongo_bson_append_value(&arr, idx, &list->items[i])) {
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

static corm_err_t
mongo_expr_binop_cmp(
    corm_t* db, corm_expr_binop_t op, const char* col, const corm_expr_t* right, bson_t* out)
{
    if (!right || right->type != CORM_EXPR_LITERAL) {
        corm_set_err_msg(db, "MongoDB expressions require literal value on right side");
        return CORM_ERR_UNSUPPORTED;
    }
    const corm_value_t* val = &right->data.lit.value;

    if (op == CORM_EXPR_OP_EQ) {
        return corm_mongo_bson_append_value(out, col, val) ? CORM_OK : CORM_ERR_NOMEM;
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
    if (!corm_mongo_bson_append_value(&sub, mop, val)) {
        bson_append_document_end(out, &sub);
        return CORM_ERR_NOMEM;
    }
    return bson_append_document_end(out, &sub) ? CORM_OK : CORM_ERR_NOMEM;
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
            return mongo_expr_binop_logical(
                db, op, e->data.bin.left, e->data.bin.right, out, depth);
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
            return mongo_expr_binop_in(col, e->data.bin.right, out);
        }
        return mongo_expr_binop_cmp(db, op, col, e->data.bin.right, out);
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
        bson_t arr;
        bson_t inner;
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

corm_err_t
corm_mongo_build_filter(corm_t* db, const corm_query_t* q, bson_t* filter)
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

static corm_backend_t mongodb_backend = {
    CORM_BACKEND_HEADER,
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
    .describe_indexes = corm_mongo_describe_indexes,
    .advisory_lock = corm_mongo_advisory_lock,
    .advisory_unlock = corm_mongo_advisory_unlock,
    .exec2 = mongo_raw_exec2,
    .find_query = corm_mongo_find_query,
    .insert_record = corm_mongo_insert_record,
    .insert_batch = corm_mongo_insert_batch,
    .update_query = corm_mongo_update_query,
    .delete_query = corm_mongo_delete_query,
    .aggregate_query = corm_mongo_aggregate_query,
    .ensure_model = corm_mongo_ensure_model,
    .create_index = corm_mongo_create_index,
    .drop_index = corm_mongo_drop_index,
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
    CORM_BACKEND_HEADER,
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
