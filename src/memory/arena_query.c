#include "corm/arena_query.h"
#include "internal/corm_internal.h"
#include <string.h>

/* ── Helper: free a single param value (handles deep-copied strings) ── */
static void
arena_query_free_param(corm_value_t* val)
{
    if ((val->type == CORM_TEXT || val->type == CORM_STRING || val->type == CORM_JSON ||
         val->type == CORM_JSONB) &&
        val->v.s) {
        corm_free(val->v.s);
        val->v.s = NULL;
    }
    if (val->type == CORM_BLOB && val->v.blob.data) {
        corm_free(val->v.blob.data);
        val->v.blob.data = NULL;
    }
}

corm_arena_query_t*
corm_arena_query_new(corm_t* db, corm_model_t* model, size_t initial_arena_cap)
{
    corm_arena_t* arena;
    if (corm_arena_create(initial_arena_cap, &arena) != 0) {
        return NULL;
    }

    /* Allocate the struct from the arena so it survives arena destroy */
    corm_arena_query_t* aq =
        (corm_arena_query_t*)corm_arena_calloc(arena, 1, sizeof(corm_arena_query_t));
    if (!aq) {
        corm_arena_destroy(arena);
        return NULL;
    }
    aq->arena = arena;

    corm_query_t* q = &aq->base;
    q->db = db;
    q->model = model;
    q->op = CORM_OP_SELECT;
    q->limit = 0;
    q->offset = 0;
    q->param_count = 0;
    q->param_cap = 0;
    q->distinct = false;
    q->unscoped = false;
    q->preload_rel[0] = '\0';

    /* Allocate all strbuf buffers from arena (64 bytes each to start) */
    q->select_cols.buf = (char*)corm_arena_alloc(arena, 64);
    q->select_cols.len = 0;
    q->select_cols.cap = 64;

    q->where.buf = (char*)corm_arena_alloc(arena, 64);
    q->where.len = 0;
    q->where.cap = 64;

    q->order.buf = (char*)corm_arena_alloc(arena, 64);
    q->order.len = 0;
    q->order.cap = 64;

    q->group.buf = (char*)corm_arena_alloc(arena, 64);
    q->group.len = 0;
    q->group.cap = 64;

    q->having.buf = (char*)corm_arena_alloc(arena, 64);
    q->having.len = 0;
    q->having.cap = 64;

    q->joins.buf = (char*)corm_arena_alloc(arena, 64);
    q->joins.len = 0;
    q->joins.cap = 64;

    q->set_clause.buf = (char*)corm_arena_alloc(arena, 64);
    q->set_clause.len = 0;
    q->set_clause.cap = 64;

    q->conflict_cols.buf = (char*)corm_arena_alloc(arena, 64);
    q->conflict_cols.len = 0;
    q->conflict_cols.cap = 64;

    q->conflict_action.buf = (char*)corm_arena_alloc(arena, 64);
    q->conflict_action.len = 0;
    q->conflict_action.cap = 64;

    q->returning.buf = (char*)corm_arena_alloc(arena, 64);
    q->returning.len = 0;
    q->returning.cap = 64;

    /* Allocate params array (8 slots to start) */
    q->params = (corm_value_t*)corm_arena_alloc(arena, 8 * sizeof(corm_value_t));
    if (!q->params) {
        corm_arena_destroy(arena);
        return NULL;
    }
    q->param_cap = 8;
    q->param_count = 0;

    return aq;
}

void
corm_arena_query_free(corm_arena_query_t* aq)
{
    if (!aq) {
        return;
    }
    /* Free expression tree if present (may be from global heap, not arena) */
    corm_query_t* q = &aq->base;
    corm_expr_free(q->expr_where);
    q->expr_where = NULL;
    /* Free deep-copied param strings (allocated via global corm_strdup in
    * corm_query_bind) to avoid leaks. */
    for (int i = 0; i < q->param_count; i++) {
        arena_query_free_param(&q->params[i]);
    }
    corm_query_free_structured_fields(q);
    /* Reset arena for strbufs and params array (O(1)) */
    corm_arena_reset(aq->arena);
    corm_arena_destroy(aq->arena);
}

void
corm_arena_query_reset(corm_arena_query_t* aq)
{
    if (!aq) {
        return;
    }
    corm_query_t* q = &aq->base;
    q->op = CORM_OP_SELECT;
    q->limit = 0;
    q->offset = 0;
    q->distinct = false;
    q->unscoped = false;
    q->no_cache = false;
    q->preload_rel[0] = '\0';
    q->param_count = 0;
    corm_query_free_structured_fields(q);

    /* Clear all strbufs — just reset lengths, no malloc/free */
    q->select_cols.len = 0;
    q->select_cols.buf[0] = '\0';
    q->where.len = 0;
    q->where.buf[0] = '\0';
    q->order.len = 0;
    q->order.buf[0] = '\0';
    q->group.len = 0;
    q->group.buf[0] = '\0';
    q->having.len = 0;
    q->having.buf[0] = '\0';
    q->joins.len = 0;
    q->joins.buf[0] = '\0';
    q->set_clause.len = 0;
    q->set_clause.buf[0] = '\0';
    q->conflict_cols.len = 0;
    q->conflict_cols.buf[0] = '\0';
    q->conflict_action.len = 0;
    q->conflict_action.buf[0] = '\0';
    q->returning.len = 0;
    q->returning.buf[0] = '\0';

    /* Reset arena to reclaim deep-copied param strings */
    corm_arena_reset(aq->arena);
}

corm_err_t
corm_arena_query_find(corm_arena_query_t* aq, corm_result_t** out)
{
    if (!aq || !out) {
        return CORM_ERR_NULL;
    }
    return corm_find(&aq->base, out);
}
