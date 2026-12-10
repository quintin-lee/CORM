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
    corm_arena_t* arena = NULL;
    if (corm_arena_create(initial_arena_cap, &arena) != 0) {
        return NULL;
    }

    /* Allocate the wrapper outside the arena so corm_arena_reset() never
     * invalidates aq itself, and keep dynamic strbufs/params heap-backed so
     * corm_realloc() never receives an interior pointer into the arena. */
    corm_arena_query_t* aq = (corm_arena_query_t*)corm_calloc(1, sizeof(corm_arena_query_t));
    if (!aq) {
        corm_arena_destroy(arena);
        return NULL;
    }
    aq->arena = arena;
    (void)corm_arena_alloc(arena, 64);

    corm_query_t* q = &aq->base;
    q->db = db;
    q->model = model;
    q->op = CORM_OP_SELECT;
    q->limit = 0;
    q->offset = 0;
    q->param_count = 0;
    q->param_cap = 0;
    q->params = NULL;
    q->distinct = false;
    q->unscoped = false;
    q->no_cache = false;
    q->expr_where = NULL;
    q->preload_rel[0] = '\0';

    corm_strbuf_init(&q->select_cols);
    corm_strbuf_init(&q->where);
    corm_strbuf_init(&q->order);
    corm_strbuf_init(&q->group);
    corm_strbuf_init(&q->having);
    corm_strbuf_init(&q->joins);
    corm_strbuf_init(&q->set_clause);
    corm_strbuf_init(&q->conflict_cols);
    corm_strbuf_init(&q->conflict_action);
    corm_strbuf_init(&q->returning);

    return aq;
}

void
corm_arena_query_free(corm_arena_query_t* aq)
{
    if (!aq) {
        return;
    }
    corm_query_t* q = &aq->base;
    corm_strbuf_free(&q->select_cols);
    corm_strbuf_free(&q->where);
    corm_strbuf_free(&q->order);
    corm_strbuf_free(&q->group);
    corm_strbuf_free(&q->having);
    corm_strbuf_free(&q->joins);
    corm_strbuf_free(&q->set_clause);
    corm_strbuf_free(&q->conflict_cols);
    corm_strbuf_free(&q->conflict_action);
    corm_strbuf_free(&q->returning);
    corm_expr_free(q->expr_where);
    q->expr_where = NULL;
    for (int i = 0; i < q->param_count; i++) {
        arena_query_free_param(&q->params[i]);
    }
    corm_free(q->params);
    q->params = NULL;
    q->param_count = 0;
    q->param_cap = 0;
    corm_query_free_structured_fields(q);
    corm_arena_reset(aq->arena);
    corm_arena_destroy(aq->arena);
    corm_free(aq);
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

    corm_expr_free(q->expr_where);
    q->expr_where = NULL;
    for (int i = 0; i < q->param_count; i++) {
        arena_query_free_param(&q->params[i]);
    }
    q->param_count = 0;
    corm_query_free_structured_fields(q);

    corm_strbuf_clear(&q->select_cols);
    corm_strbuf_clear(&q->where);
    corm_strbuf_clear(&q->order);
    corm_strbuf_clear(&q->group);
    corm_strbuf_clear(&q->having);
    corm_strbuf_clear(&q->joins);
    corm_strbuf_clear(&q->set_clause);
    corm_strbuf_clear(&q->conflict_cols);
    corm_strbuf_clear(&q->conflict_action);
    corm_strbuf_clear(&q->returning);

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
