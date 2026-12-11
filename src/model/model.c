/**
 * @file model.c
 * @brief Model registry, DDL default/FK validation, and struct field offset read/write helpers.
 */
#include "corm/corm_pub.h"
#include <stdlib.h>
#include <string.h>

#include "internal/corm_internal.h"

corm_err_t
corm_model_registry_init(corm_registry_t* reg)
{
    corm_err_t err;
    err = corm_hash_init(&reg->models_by_table, 32);
    if (err) {
        return err;
    }
    return CORM_OK;
}

void
corm_model_registry_free(corm_registry_t* reg)
{
    corm_hash_free(&reg->models_by_table);
}

static size_t
field_required_size(const corm_field_t* f)
{
    switch (f->type) {
    case CORM_INT:
        return sizeof(int);
    case CORM_INT64:
    case CORM_DATETIME:
        return sizeof(int64_t);
    case CORM_FLOAT:
        return sizeof(float);
    case CORM_DOUBLE:
        return sizeof(double);
    case CORM_BOOL:
        return sizeof(bool);
    case CORM_TEXT:
    case CORM_JSON:
    case CORM_JSONB:
        return sizeof(char*);
    case CORM_STRING:
    case CORM_BLOB:
        return f->size;
    }
    return 0;
}

static bool
model_ci_eq(const char* s, size_t len, const char* kw)
{
    size_t kwlen = strlen(kw);
    if (len != kwlen) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char a = (unsigned char)s[i];
        unsigned char b = (unsigned char)kw[i];
        if (a >= 'A' && a <= 'Z') {
            a = (unsigned char)(a - 'A' + 'a');
        }
        if (b >= 'A' && b <= 'Z') {
            b = (unsigned char)(b - 'A' + 'a');
        }
        if (a != b) {
            return false;
        }
    }
    return true;
}

static void
field_set_null_value(uint8_t* ptr, const corm_field_t* field)
{
    switch (field->type) {
    case CORM_INT:
        *(int*)ptr = 0;
        break;
    case CORM_INT64:
    case CORM_DATETIME:
        *(int64_t*)ptr = 0;
        break;
    case CORM_FLOAT:
        *(float*)ptr = 0.0f;
        break;
    case CORM_DOUBLE:
        *(double*)ptr = 0.0;
        break;
    case CORM_STRING:
        if (field->size > 0) {
            ((char*)ptr)[0] = '\0';
        }
        break;
    case CORM_BOOL:
        *(bool*)ptr = false;
        break;
    case CORM_BLOB:
        if (field->size > 0) {
            memset(ptr, 0, field->size);
        }
        break;
    case CORM_TEXT:
    case CORM_JSON:
    case CORM_JSONB: {
        char* old = *(char**)ptr;
        *(char**)ptr = NULL;
        corm_free(old);
        break;
    }
    }
}

/* Validate "table.column" or "table" foreign-key reference against simple identifier rules. */
bool
corm_is_valid_fk_ref(const char* ref)
{
    if (!ref || !*ref) {
        return false;
    }
    const char* dot = strchr(ref, '.');
    if (!dot) {
        return corm_is_simple_identifier(ref);
    }
    size_t tlen = (size_t)(dot - ref);
    if (tlen == 0 || tlen >= 128) {
        return false;
    }
    char tbl[128];
    memcpy(tbl, ref, tlen);
    tbl[tlen] = '\0';
    return corm_is_simple_identifier(tbl) && corm_is_simple_identifier(dot + 1);
}

/* Validate DDL DEFAULT literal/expression (numbers, booleans, NULL, quoted strings, timestamps). */
bool
corm_is_valid_default_value(const char* val)
{
    if (!val) {
        return false;
    }
    const char* p = val;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    const char* end = p + strlen(p);
    while (end > p && (end[-1] == ' ' || end[-1] == '\t')) {
        end--;
    }
    if (end == p) {
        return false;
    }

    /* Single-quoted SQL string literal with '' escapes */
    if (*p == '\'') {
        p++;
        while (p < end) {
            if (*p == '\'') {
                if (p + 1 < end && p[1] == '\'') {
                    p += 2;
                    continue;
                }
                return (p + 1 == end);
            }
            p++;
        }
        return false;
    }

    /* Signed integer or floating-point number */
    const char* cur = p;
    if (*cur == '+' || *cur == '-') {
        cur++;
    }
    if (cur < end && *cur >= '0' && *cur <= '9') {
        while (cur < end && *cur >= '0' && *cur <= '9') {
            cur++;
        }
        if (cur < end && *cur == '.') {
            cur++;
            if (cur >= end || *cur < '0' || *cur > '9') {
                return false;
            }
            while (cur < end && *cur >= '0' && *cur <= '9') {
                cur++;
            }
        }
        return cur == end;
    }

    size_t len = (size_t)(end - p);
    return model_ci_eq(p, len, "null") || model_ci_eq(p, len, "true") ||
           model_ci_eq(p, len, "false") || model_ci_eq(p, len, "current_timestamp") ||
           model_ci_eq(p, len, "current_date") || model_ci_eq(p, len, "current_time");
}

/* Verify table/column identifiers, zero/negative field bounds, and struct alignment/bounds. */
corm_err_t
corm_validate_model(const corm_model_t* model)
{
    if (!model || !model->table_name || model->field_count <= 0 || !model->fields) {
        return CORM_ERR_NULL;
    }
    size_t table_len = strlen(model->table_name);
    if (table_len == 0 || table_len > CORM_MAX_TABLE_NAME_LEN) {
        return CORM_ERR_BOUNDS;
    }
    if (!corm_is_simple_identifier(model->table_name)) {
        return CORM_ERR_TYPE;
    }
    if (model->struct_size == 0) {
        return CORM_ERR_BOUNDS;
    }

    int version_count = 0;
    for (int i = 0; i < model->field_count; i++) {
        const corm_field_t* f1 = &model->fields[i];
        if (!f1->name || !corm_is_simple_identifier(f1->name)) {
            return CORM_ERR_TYPE;
        }
        if (f1->flags & CORM_FLAG_VERSION) {
            if (f1->type != CORM_INT && f1->type != CORM_INT64) {
                return CORM_ERR_TYPE;
            }
            version_count++;
            if (version_count > 1) {
                return CORM_ERR_TYPE;
            }
        }
        size_t need = field_required_size(f1);
        if (need == 0) {
            return (f1->type == CORM_STRING || f1->type == CORM_BLOB) ? CORM_ERR_BOUNDS
                                                                      : CORM_ERR_TYPE;
        }
        if (f1->offset > model->struct_size || need > model->struct_size - f1->offset) {
            return CORM_ERR_BOUNDS;
        }
        if (f1->size > 0 && f1->size > model->struct_size - f1->offset) {
            return CORM_ERR_BOUNDS;
        }

        if (f1->default_value && f1->default_value[0] &&
            !corm_is_valid_default_value(f1->default_value)) {
            return CORM_ERR_TYPE;
        }
        if (f1->fk_ref && !corm_is_valid_fk_ref(f1->fk_ref)) {
            return CORM_ERR_TYPE;
        }

        /* Check for duplicate field names */
        for (int j = i + 1; j < model->field_count; j++) {
            const corm_field_t* f2 = &model->fields[j];
            if (f2->name && strcmp(f1->name, f2->name) == 0) {
                return CORM_ERR_DUP;
            }
        }
    }
    return CORM_OK;
}

/* Validate and register `model` in `db->registry` under `db->backend_lock`. */
corm_err_t
corm_register_model(corm_t* db, corm_model_t* model)
{
    if (!db || !model) {
        return CORM_ERR_NULL;
    }
    corm_err_t err = corm_validate_model(model);
    if (err != CORM_OK) {
        return err;
    }
    pthread_mutex_lock(&db->backend_lock);
    err = corm_hash_insert(&db->registry.models_by_table, model->table_name, model);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

/* Look up a registered model by table name under `db->backend_lock` (borrowed pointer). */
corm_model_t*
corm_find_model(corm_t* db, const char* table_name)
{
    if (!db || !table_name) {
        return NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_model_t* found = (corm_model_t*)corm_hash_find(&db->registry.models_by_table, table_name);
    pthread_mutex_unlock(&db->backend_lock);
    return found;
}

corm_field_t*
corm_find_field(corm_model_t* model, const char* field_name)
{
    if (!model || !field_name) {
        return NULL;
    }
    for (int i = 0; i < model->field_count; i++) {
        if (strcmp(model->fields[i].name, field_name) == 0) {
            return &model->fields[i];
        }
    }
    return NULL;
}

/* Extract a field value from a struct by field descriptor */
corm_value_t
corm_field_get_value(void* record, corm_field_t* field)
{
    corm_value_t val;
    if (!record || !field) {
        val.is_null = true;
        val.type = CORM_TEXT;
        val.v.s = NULL;
        return val;
    }
    val.is_null = false;
    val.type = field->type;
    uint8_t* ptr = (uint8_t*)record + field->offset;

    switch (field->type) {
    case CORM_INT:
        val.v.i = *(int*)ptr;
        break;
    case CORM_INT64:
        val.v.i = *(int64_t*)ptr;
        break;
    case CORM_FLOAT:
        val.v.f = *(float*)ptr;
        break;
    case CORM_DOUBLE:
        val.v.f = *(double*)ptr;
        break;
    case CORM_STRING:
        val.v.s = (char*)ptr; /* points into struct */
        break;
    case CORM_TEXT:
    case CORM_JSON:
    case CORM_JSONB: {
        char* s = *(char**)ptr;
        if (!s) {
            val.is_null = true;
            val.v.s = NULL;
        } else {
            val.v.s = s;
        }
        break;
    }
    case CORM_BOOL:
        val.v.b = *(bool*)ptr;
        break;
    case CORM_BLOB:
        val.v.blob.data = ptr;
        val.v.blob.len = field->size;
        break;
    case CORM_DATETIME:
        val.v.i = *(int64_t*)ptr;
        break;
    }
    if (!val.is_null && (field->flags & CORM_FLAG_SOFT_DELETE)) {
        if ((field->type == CORM_DATETIME || field->type == CORM_INT ||
             field->type == CORM_INT64) &&
            val.v.i == 0) {
            val.is_null = true;
        } else if ((field->type == CORM_STRING || field->type == CORM_TEXT) &&
                   (!val.v.s || val.v.s[0] == '\0')) {
            val.is_null = true;
            val.v.s = NULL;
        }
    }
    return val;
}

/* Write a SQL/backend value into the C struct field at `field->offset` (coercing safely). */
void
corm_field_set_value(void* record, corm_field_t* field, corm_value_t* val)
{
    if (!record || !field || !val) {
        return;
    }
    uint8_t* ptr = (uint8_t*)record + field->offset;
    if (val->is_null) {
        field_set_null_value(ptr, field);
        return;
    }
    switch (field->type) {
    case CORM_INT: {
        int iv = 0;
        if (val->type == CORM_INT || val->type == CORM_INT64 || val->type == CORM_DATETIME) {
            iv = (int)val->v.i;
        } else if (val->type == CORM_BOOL) {
            iv = val->v.b ? 1 : 0;
        } else if (val->type == CORM_FLOAT || val->type == CORM_DOUBLE) {
            int64_t tmp = corm_safe_double_to_i64(val->v.f);
            iv = (tmp < INT_MIN || tmp > INT_MAX) ? 0 : (int)tmp;
        }
        *(int*)ptr = iv;
        break;
    }
    case CORM_INT64:
    case CORM_DATETIME: {
        int64_t iv = 0;
        if (val->type == CORM_INT || val->type == CORM_INT64 || val->type == CORM_DATETIME) {
            iv = val->v.i;
        } else if (val->type == CORM_BOOL) {
            iv = val->v.b ? 1 : 0;
        } else if (val->type == CORM_FLOAT || val->type == CORM_DOUBLE) {
            iv = corm_safe_double_to_i64(val->v.f);
        } else if (field->type == CORM_DATETIME &&
                   (val->type == CORM_TEXT || val->type == CORM_STRING) && val->v.s) {
            iv = corm_datetime_from_iso(val->v.s, NULL);
        }
        *(int64_t*)ptr = iv;
        break;
    }
    case CORM_FLOAT: {
        float fv = 0.0f;
        if (val->type == CORM_FLOAT || val->type == CORM_DOUBLE) {
            fv = (float)val->v.f;
        } else if (val->type == CORM_INT || val->type == CORM_INT64) {
            fv = (float)val->v.i;
        }
        *(float*)ptr = fv;
        break;
    }
    case CORM_DOUBLE: {
        double dv = 0.0;
        if (val->type == CORM_FLOAT || val->type == CORM_DOUBLE) {
            dv = val->v.f;
        } else if (val->type == CORM_INT || val->type == CORM_INT64) {
            dv = (double)val->v.i;
        }
        *(double*)ptr = dv;
        break;
    }
    case CORM_STRING:
        if (field->size > 0) {
            bool is_str = (val->type == CORM_STRING || val->type == CORM_TEXT ||
                           val->type == CORM_JSON || val->type == CORM_JSONB);
            if (is_str && val->v.s) {
                strncpy((char*)ptr, val->v.s, field->size - 1);
                ((char*)ptr)[field->size - 1] = '\0';
            } else {
                ((char*)ptr)[0] = '\0';
            }
        }
        break;
    case CORM_TEXT:
    case CORM_JSON:
    case CORM_JSONB: {
        bool  is_str = (val->type == CORM_STRING || val->type == CORM_TEXT ||
                       val->type == CORM_JSON || val->type == CORM_JSONB);
        char* old = *(char**)ptr;
        *(char**)ptr = (is_str && val->v.s) ? corm_strdup(val->v.s) : NULL;
        corm_free(old);
        break;
    }
    case CORM_BOOL:
        if (val->type == CORM_BOOL) {
            *(bool*)ptr = val->v.b;
        } else if (val->type == CORM_INT || val->type == CORM_INT64) {
            *(bool*)ptr = val->v.i != 0;
        } else {
            *(bool*)ptr = false;
        }
        break;
    case CORM_BLOB:
        if (val->type == CORM_BLOB && val->v.blob.data && val->v.blob.len <= field->size) {
            memcpy(ptr, val->v.blob.data, val->v.blob.len);
        }
        break;
    }
}
