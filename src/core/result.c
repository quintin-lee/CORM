/**
 * @file result.c
 * @brief Reference-counted result set management, row/column allocation, and typed accessors.
 */
#include "corm/corm.h"
#include "internal/corm_internal.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct corm_dt_str_node {
    int                      row;
    int                      col;
    int64_t                  ts;
    char                     str[32];
    struct corm_dt_str_node* next;
};

struct corm_dt_cache {
    struct corm_dt_str_node* buckets[CORM_DT_CACHE_BUCKETS];
};

static inline unsigned int
dt_hash(int row, int col, int64_t ts)
{
    unsigned int h = 5381;
    h = ((h << 5) + h) + (unsigned int)row;
    h = ((h << 5) + h) + (unsigned int)col;
    h = ((h << 5) + h) + (unsigned int)(ts ^ (ts >> 32));
    return h % CORM_DT_CACHE_BUCKETS;
}

void
corm_result_free_dt_cache(corm_result_t* r)
{
    if (!r || !r->_dt_cache) {
        return;
    }
    for (int b = 0; b < CORM_DT_CACHE_BUCKETS; b++) {
        struct corm_dt_str_node* cur = r->_dt_cache->buckets[b];
        while (cur) {
            struct corm_dt_str_node* next = cur->next;
            corm_free(cur);
            cur = next;
        }
    }
    corm_free(r->_dt_cache);
    r->_dt_cache = NULL;
}

static void
result_free_owned_payload(corm_value_t* v)
{
    if (!v || v->is_null) {
        return;
    }
    if ((v->type == CORM_TEXT || v->type == CORM_STRING || v->type == CORM_JSON ||
         v->type == CORM_JSONB) &&
        v->v.s) {
        corm_free(v->v.s);
        v->v.s = NULL;
    }
    if (v->type == CORM_BLOB && v->v.blob.data) {
        corm_free(v->v.blob.data);
        v->v.blob.data = NULL;
    }
}

/* ── Result set lifecycle & reference counting ── */

/* Allocate a result set with refcount=1; when row_count>0 uses one contiguous block
 * (`rows_block`) so release frees in O(1) without per-row allocations. */
corm_result_t*
corm_result_new(int column_count, int row_count)
{
    if (column_count < 0 || row_count < 0) {
        return NULL;
    }
    if (column_count > 0 &&
        (size_t)row_count > SIZE_MAX / sizeof(corm_value_t) / (size_t)column_count) {
        return NULL;
    }
    corm_result_t* r = (corm_result_t*)corm_calloc(1, sizeof(corm_result_t));
    if (!r) {
        return NULL;
    }

    r->column_count = column_count;
    r->row_count = row_count;
    r->current_row = -1;
    r->refcount = 1;
    if (pthread_mutex_init(&r->refcount_lock, NULL) != 0) {
        corm_free(r);
        return NULL;
    }

    if (column_count > 0) {
        r->column_names = (char**)corm_calloc((size_t)column_count, sizeof(char*));
        if (!r->column_names) {
            goto fail;
        }

        r->column_types =
            (corm_field_type_t*)corm_calloc((size_t)column_count, sizeof(corm_field_type_t));
        if (!r->column_types) {
            goto fail;
        }
    }

    if (row_count > 0 && column_count > 0) {
        r->rows = (corm_value_t**)corm_calloc((size_t)row_count, sizeof(corm_value_t*));
        if (!r->rows) {
            goto fail;
        }
        /* Single contiguous block for all row data — reduces N allocations to 1 */
        r->_data_block = (corm_value_t*)corm_calloc((size_t)row_count * (size_t)column_count,
                                                    sizeof(corm_value_t));
        if (!r->_data_block) {
            goto fail;
        }
        for (int i = 0; i < row_count; i++) {
            r->rows[i] = r->_data_block + (size_t)i * (size_t)column_count;
        }
    }

    return r;

fail:
    corm_free(r->_data_block);
    corm_free(r->rows);
    corm_free(r->column_types);
    corm_free(r->column_names);
    pthread_mutex_destroy(&r->refcount_lock);
    corm_free(r);
    return NULL;
}

corm_err_t
corm_result_set_column(corm_result_t* r, int col, const char* name, corm_field_type_t type)
{
    if (!r) {
        return CORM_ERR_NULL;
    }
    if (!r->column_names || !r->column_types || col < 0 || col >= r->column_count) {
        return CORM_ERR_BOUNDS;
    }
    char* dup = NULL;
    if (name) {
        dup = corm_strdup(name);
        if (!dup) {
            return CORM_ERR_NOMEM;
        }
    }
    if (!r->is_arena_backed) {
        corm_free(r->column_names[col]);
    }
    r->column_names[col] = dup;
    r->column_types[col] = type;
    return CORM_OK;
}

corm_err_t
corm_result_set_cell(corm_result_t* r, int row, int col, const corm_value_t* val)
{
    if (!r) {
        return CORM_ERR_NULL;
    }
    if (!r->rows || row < 0 || row >= r->row_count || col < 0 || col >= r->column_count) {
        return CORM_ERR_BOUNDS;
    }
    corm_value_t copy;
    memset(&copy, 0, sizeof(copy));
    if (!val || val->is_null) {
        copy.is_null = true;
        if (val) {
            copy.type = val->type;
        }
    } else {
        copy = *val;
        if ((copy.type == CORM_STRING || copy.type == CORM_TEXT || copy.type == CORM_JSON ||
             copy.type == CORM_JSONB) &&
            val->v.s) {
            copy.v.s = corm_strdup(val->v.s);
            if (!copy.v.s) {
                return CORM_ERR_NOMEM;
            }
        } else if (copy.type == CORM_BLOB) {
            if (val->v.blob.data && val->v.blob.len > 0) {
                void* buf = corm_malloc(val->v.blob.len);
                if (!buf) {
                    return CORM_ERR_NOMEM;
                }
                memcpy(buf, val->v.blob.data, val->v.blob.len);
                copy.v.blob.data = buf;
            } else {
                copy.v.blob.data = NULL;
                copy.v.blob.len = 0;
            }
        }
    }
    if (!r->is_arena_backed) {
        result_free_owned_payload(&r->rows[row][col]);
    }
    r->rows[row][col] = copy;
    return CORM_OK;
}

/* Atomically increment reference count for shared ownership across threads. */
void
corm_result_retain(corm_result_t* r)
{
    if (!r) {
        return;
    }
    pthread_mutex_lock(&r->refcount_lock);
    r->refcount++;
    pthread_mutex_unlock(&r->refcount_lock);
}

/* Decrement reference count and free rows, column names, datetime cache, and preloads at 0. */
void
corm_result_release(corm_result_t* r)
{
    if (!r) {
        return;
    }
    bool last;
    pthread_mutex_lock(&r->refcount_lock);
    if (r->refcount <= 0) {
        /* Defensive: a concurrent double release must not underflow and free
         * the same result twice. Sequential release-after-free is still UB. */
        pthread_mutex_unlock(&r->refcount_lock);
        return;
    }
    r->refcount--;
    last = (r->refcount <= 0);
    pthread_mutex_unlock(&r->refcount_lock);
    if (!last || r->is_arena_backed) {
        return;
    }

    for (int i = 0; i < r->row_count; i++) {
        if (r->rows && r->rows[i]) {
            for (int j = 0; j < r->column_count; j++) {
                corm_value_t* v = &r->rows[i][j];
                if (v->is_null) {
                    continue;
                }
                if ((v->type == CORM_TEXT || v->type == CORM_STRING || v->type == CORM_JSON ||
                     v->type == CORM_JSONB) &&
                    v->v.s) {
                    corm_free(v->v.s);
                }
                if (v->type == CORM_BLOB && v->v.blob.data) {
                    corm_free(v->v.blob.data);
                }
            }
        }
    }
    /* Free individually-allocated rows BEFORE freeing _data_block, comparing
     * integer addresses (uintptr_t) so we neither read a dangling pointer nor
     * perform UB relational pointer comparisons across unrelated objects. */
    uintptr_t block_start = (uintptr_t)r->_data_block;
    uintptr_t block_end =
        (block_start != 0 && r->row_count > 0 && r->column_count > 0)
            ? (block_start + (size_t)r->row_count * (size_t)r->column_count * sizeof(corm_value_t))
            : 0;
    for (int i = 0; i < r->row_count; i++) {
        if (r->rows && r->rows[i]) {
            uintptr_t row_addr = (uintptr_t)r->rows[i];
            if (block_start == 0 || r->column_count == 0 || row_addr < block_start ||
                row_addr >= block_end) {
                /* Individually allocated row — free it */
                corm_free(r->rows[i]);
            }
        }
    }
    corm_free(r->_data_block);
    corm_free(r->rows);
    for (int j = 0; j < r->column_count; j++) {
        corm_free(r->column_names[j]);
    }
    corm_free(r->column_names);
    if (r->preloaded_slots) {
        for (int s = 0; s < r->preloaded_slot_count; s++) {
            corm_free(r->preloaded_slots[s].name);
            if (r->preloaded_slots[s].rows) {
                for (int i = 0; i < r->row_count; i++) {
                    if (r->preloaded_slots[s].rows[i]) {
                        corm_result_release(r->preloaded_slots[s].rows[i]);
                    }
                }
                corm_free(r->preloaded_slots[s].rows);
            }
        }
        corm_free(r->preloaded_slots);
        r->preloaded = NULL;
    } else if (r->preloaded) {
        for (int i = 0; i < r->row_count; i++) {
            if (r->preloaded[i]) {
                corm_result_release(r->preloaded[i]);
            }
        }
        corm_free(r->preloaded);
    }
    corm_free(r->column_types);
    corm_result_free_dt_cache(r);
    pthread_mutex_destroy(&r->refcount_lock);
    corm_free(r);
}

int
corm_result_row_count(const corm_result_t* r)
{
    return r ? r->row_count : 0;
}
int
corm_result_col_count(const corm_result_t* r)
{
    return r ? r->column_count : 0;
}
const char*
corm_result_col_name(const corm_result_t* r, int col)
{
    if (!r || !r->column_names || col < 0 || col >= r->column_count) {
        return NULL;
    }
    return r->column_names[col];
}
int
corm_result_col_index(const corm_result_t* r, const char* name)
{
    if (!r || !name || !r->column_names || r->column_count <= 0) {
        return -1;
    }
    for (int i = 0; i < r->column_count; i++) {
        if (r->column_names[i] && strcmp(r->column_names[i], name) == 0) {
            return i;
        }
    }
    return -1;
}
corm_field_type_t
corm_result_col_type(const corm_result_t* r, int col)
{
    if (!r || !r->column_types || col < 0 || col >= r->column_count) {
        return CORM_TEXT;
    }
    return r->column_types[col];
}

corm_value_t*
corm_result_value(corm_result_t* r, int row, int col)
{
    if (!r || !r->rows || row < 0 || row >= r->row_count || !r->rows[row] || col < 0 ||
        col >= r->column_count) {
        return NULL;
    }
    return &r->rows[row][col];
}

bool
corm_result_next(corm_result_t* r)
{
    if (!r) {
        return false;
    }
    if (r->current_row + 1 >= r->row_count) {
        r->current_row = r->row_count;
        return false;
    }
    r->current_row++;
    return true;
}

void
corm_result_reset(corm_result_t* r)
{
    if (!r) {
        return;
    }
    r->current_row = -1;
}

/* ── Scalar helpers ── */

int64_t
corm_result_int(corm_result_t* r, int row, int col)
{
    corm_value_t* v = corm_result_value(r, row, col);
    if (!v || v->is_null) {
        return 0;
    }
    switch (v->type) {
    case CORM_INT:
    case CORM_INT64:
    case CORM_DATETIME:
        return v->v.i;
    case CORM_BOOL:
        return v->v.b ? 1 : 0;
    case CORM_FLOAT:
    case CORM_DOUBLE:
        return corm_safe_double_to_i64(v->v.f);
    default:
        return 0;
    }
}

double
corm_result_double(corm_result_t* r, int row, int col)
{
    corm_value_t* v = corm_result_value(r, row, col);
    if (!v || v->is_null) {
        return 0.0;
    }
    switch (v->type) {
    case CORM_FLOAT:
    case CORM_DOUBLE:
        return v->v.f;
    case CORM_INT:
    case CORM_INT64:
    case CORM_DATETIME:
        return (double)v->v.i;
    case CORM_BOOL:
        return v->v.b ? 1.0 : 0.0;
    default:
        return 0.0;
    }
}

/* Return string value or lazily cached ISO-8601 formatting for CORM_DATETIME columns. */
const char*
corm_result_string(corm_result_t* r, int row, int col)
{
    corm_value_t* v = corm_result_value(r, row, col);
    if (!v || v->is_null) {
        return NULL;
    }
    if (v->type == CORM_DATETIME) {
        char tmp[32];
        if (!corm_datetime_to_iso(v->v.i, tmp, sizeof(tmp))) {
            return NULL;
        }
        pthread_mutex_lock(&r->refcount_lock);
        if (!r->_dt_cache) {
            r->_dt_cache = (struct corm_dt_cache*)corm_calloc(1, sizeof(struct corm_dt_cache));
            if (!r->_dt_cache) {
                pthread_mutex_unlock(&r->refcount_lock);
                return NULL;
            }
        }
        unsigned int             bucket = dt_hash(row, col, v->v.i);
        struct corm_dt_str_node* cur = r->_dt_cache->buckets[bucket];
        while (cur) {
            if (cur->row == row && cur->col == col && cur->ts == v->v.i) {
                pthread_mutex_unlock(&r->refcount_lock);
                return cur->str;
            }
            cur = cur->next;
        }
        struct corm_dt_str_node* node =
            (struct corm_dt_str_node*)corm_malloc(sizeof(struct corm_dt_str_node));
        if (!node) {
            pthread_mutex_unlock(&r->refcount_lock);
            return NULL;
        }
        node->row = row;
        node->col = col;
        node->ts = v->v.i;
        memcpy(node->str, tmp, sizeof(node->str));
        node->next = r->_dt_cache->buckets[bucket];
        r->_dt_cache->buckets[bucket] = node;
        pthread_mutex_unlock(&r->refcount_lock);
        return node->str;
    }
    if (v->type != CORM_STRING && v->type != CORM_TEXT && v->type != CORM_JSON &&
        v->type != CORM_JSONB) {
        return NULL;
    }
    return v->v.s;
}

char*
corm_result_string_dup(corm_result_t* r, int row, int col)
{
    const char* s = corm_result_string(r, row, col);
    if (!s) {
        return NULL;
    }
    size_t len = strlen(s) + 1;
    char*  out = (char*)corm_malloc(len);
    if (out) {
        memcpy(out, s, len);
    }
    return out;
}

char*
corm_result_datetime_iso(corm_result_t* r, int row, int col, char* buf, size_t bufsz)
{
    if (buf && bufsz > 0) {
        buf[0] = '\0';
    }
    corm_value_t* v = corm_result_value(r, row, col);
    if (!v || v->is_null || v->type != CORM_DATETIME) {
        return NULL;
    }
    return corm_datetime_to_iso(v->v.i, buf, bufsz);
}

bool
corm_result_bool(corm_result_t* r, int row, int col)
{
    corm_value_t* v = corm_result_value(r, row, col);
    if (!v || v->is_null) {
        return false;
    }
    switch (v->type) {
    case CORM_BOOL:
        return v->v.b;
    case CORM_INT:
    case CORM_INT64:
    case CORM_DATETIME:
        return v->v.i != 0;
    default:
        return false;
    }
}

bool
corm_result_is_null(corm_result_t* r, int row, int col)
{
    corm_value_t* v = corm_result_value(r, row, col);
    return !v || v->is_null;
}

/** Get a JSON or JSONB string value from the result set.
 *  The caller must NOT free the returned pointer; it belongs to the result row.
 */
const char*
corm_result_json(corm_result_t* r, int row, int col)
{
    corm_value_t* v = corm_result_value(r, row, col);
    if (!v || v->is_null || (v->type != CORM_JSON && v->type != CORM_JSONB)) {
        return NULL;
    }
    return v->v.s;
}

corm_result_t*
corm_result_preloaded(corm_result_t* r, int row)
{
    if (!r || !r->preloaded || row < 0 || row >= r->row_count) {
        return NULL;
    }
    return r->preloaded[row];
}

corm_result_t*
corm_result_preloaded_by_name(corm_result_t* r, int row, const char* rel_name)
{
    if (!r || !rel_name || !rel_name[0] || row < 0 || row >= r->row_count) {
        return NULL;
    }
    for (int s = 0; s < r->preloaded_slot_count; s++) {
        if (r->preloaded_slots[s].name && strcmp(r->preloaded_slots[s].name, rel_name) == 0) {
            return r->preloaded_slots[s].rows ? r->preloaded_slots[s].rows[row] : NULL;
        }
    }
    return NULL;
}
