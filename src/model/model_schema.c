/**
 * @file model_schema.c
 * @brief Field encode/decode plus Protobuf / OpenAPI schema generation;
 *        JSON record (de)serialization lives in model_json.c.
 */
#include "corm/model.h"
#include "corm/model_schema.h"
#include "internal/corm_internal.h"
#include "internal/model_internal.h"
#include <ctype.h>
#include <inttypes.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Field iteration helpers ── */

int
corm_model_field_count(const corm_model_t* model)
{
    return model ? model->field_count : 0;
}

corm_field_t*
corm_model_field_at(const corm_model_t* model, int i)
{
    if (!model || i < 0 || i >= model->field_count) {
        return NULL;
    }
    return &model->fields[i];
}

const char*
corm_field_type_name(corm_field_type_t type)
{
    switch (type) {
    case CORM_INT:
        return "INT";
    case CORM_INT64:
        return "INT64";
    case CORM_FLOAT:
        return "FLOAT";
    case CORM_DOUBLE:
        return "DOUBLE";
    case CORM_STRING:
        return "STRING";
    case CORM_TEXT:
        return "TEXT";
    case CORM_BLOB:
        return "BLOB";
    case CORM_BOOL:
        return "BOOL";
    case CORM_DATETIME:
        return "DATETIME";
    case CORM_JSON:
        return "JSON";
    case CORM_JSONB:
        return "JSONB";
    default:
        return "UNKNOWN";
    }
}

int
corm_field_is_nullable(const corm_field_t* field)
{
    if (!field) {
        return 0;
    }
    /* Primary key fields are implicitly non-nullable */
    return !(field->flags & (CORM_FLAG_NOT_NULL | CORM_FLAG_PRIMARY));
}

unsigned int
corm_field_flags(const corm_field_t* field)
{
    return field ? field->flags : 0;
}

/* ── Field encode/decode ── */

static int
schema_hex_nibble(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static corm_err_t
schema_format_real(double dv, bool is_float, char* buf, size_t bufsz)
{
    if (!isfinite(dv)) {
        return CORM_ERR_TYPE;
    }
    int n = is_float ? snprintf(buf, bufsz, "%.9g", dv) : snprintf(buf, bufsz, "%.15g", dv);
    if (n < 0 || (size_t)n >= bufsz) {
        if (bufsz > 0) {
            buf[0] = '\0';
        }
        return CORM_ERR_BOUNDS;
    }
    const struct lconv* lc = localeconv();
    const char*         dp = (lc && lc->decimal_point) ? lc->decimal_point : ".";
    if (dp[0] != '\0' && (dp[0] != '.' || dp[1] != '\0')) {
        size_t dp_len = strlen(dp);
        char*  hit = strstr(buf, dp);
        if (hit && dp_len >= 1) {
            *hit = '.';
            if (dp_len > 1) {
                memmove(hit + 1, hit + dp_len, strlen(hit + dp_len) + 1);
            }
        }
    }
    return CORM_OK;
}

corm_err_t
corm_field_encode(const corm_field_t* field, const void* record, char* buf, size_t bufsz)
{
    if (!field || !buf || bufsz == 0) {
        return CORM_ERR_NULL;
    }
    buf[0] = '\0';

    if (!record) {
        return CORM_ERR_NULL;
    }

    if (field->encode) {
        return field->encode(field, record, buf, bufsz);
    }

    uint8_t* ptr = (uint8_t*)record + field->offset;

    switch (field->type) {
    case CORM_INT:
        snprintf(buf, bufsz, "%d", *(int*)ptr);
        break;
    case CORM_INT64:
        snprintf(buf, bufsz, "%" PRId64, *(int64_t*)ptr);
        break;
    case CORM_FLOAT:
        return schema_format_real((double)(*(float*)ptr), true, buf, bufsz);
    case CORM_DOUBLE:
        return schema_format_real(*(double*)ptr, false, buf, bufsz);
    case CORM_STRING:
        snprintf(buf, bufsz, "%s", (char*)ptr);
        break;
    case CORM_TEXT:
    case CORM_JSON:
    case CORM_JSONB: {
        char* s = *(char**)ptr;
        snprintf(buf, bufsz, "%s", s ? s : "");
        break;
    }
    case CORM_BOOL:
        snprintf(buf, bufsz, "%s", *(bool*)ptr ? "true" : "false");
        break;
    case CORM_BLOB: {
        /* Emit hex so the value round-trips through corm_field_decode. */
        size_t   blob_len = field->size;
        uint8_t* blob = ptr;
        if (blob_len == 0) {
            buf[0] = '\0';
            break;
        }
        if (blob_len > (SIZE_MAX - 1) / 2 || blob_len * 2 + 1 > bufsz) {
            return CORM_ERR_BOUNDS;
        }
        static const char hex_digits[] = "0123456789abcdef";
        for (size_t i = 0; i < blob_len; i++) {
            buf[i * 2] = hex_digits[blob[i] >> 4];
            buf[i * 2 + 1] = hex_digits[blob[i] & 0x0F];
        }
        buf[blob_len * 2] = '\0';
        break;
    }
    case CORM_DATETIME: {
        int64_t ts = *(int64_t*)ptr;
        char*   iso = corm_datetime_to_iso(ts, buf, bufsz);
        if (!iso) {
            snprintf(buf, bufsz, "0");
        }
        break;
    }
    default:
        return CORM_ERR_TYPE;
    }
    return CORM_OK;
}

corm_err_t
corm_field_decode(const corm_field_t* field, void* record, const char* src)
{
    if (!field || !record || !src) {
        return CORM_ERR_NULL;
    }

    if (field->decode) {
        return field->decode(field, record, src);
    }

    uint8_t* ptr = (uint8_t*)record + field->offset;

    switch (field->type) {
    case CORM_INT:
        *(int*)ptr = (int)strtol(src, NULL, 10);
        break;
    case CORM_INT64:
        *(int64_t*)ptr = strtoll(src, NULL, 10);
        break;
    case CORM_FLOAT: {
        char*  end = NULL;
        double dv = strtod(src, &end);
        if (end == src || !isfinite(dv)) {
            return CORM_ERR_TYPE;
        }
        *(float*)ptr = (float)dv;
        break;
    }
    case CORM_DOUBLE: {
        char*  end = NULL;
        double dv = strtod(src, &end);
        if (end == src || !isfinite(dv)) {
            return CORM_ERR_TYPE;
        }
        *(double*)ptr = dv;
        break;
    }
    case CORM_STRING:
        if (field->size > 0) {
            size_t slen = strlen(src);
            if (slen >= field->size) {
                return CORM_ERR_BOUNDS;
            }
            memcpy(ptr, src, slen + 1);
        }
        break;
    case CORM_TEXT: {
        char* dup = corm_strdup(src);
        if (!dup) {
            return CORM_ERR_NOMEM;
        }
        char* old = *(char**)ptr;
        *(char**)ptr = dup;
        corm_free(old);
        break;
    }
    case CORM_BOOL:
        *(bool*)ptr = (strcmp(src, "true") == 0 || strcmp(src, "1") == 0);
        break;
    case CORM_BLOB: {
        /* Symmetric with encode: lowercase hex. The legacy "<blob N bytes>"
         * placeholder carried no binary data, so reject it instead of
         * silently zeroing the field. */
        size_t slen = strlen(src);
        if (strncmp(src, "<blob ", 6) == 0) {
            return CORM_ERR_TYPE;
        }
        if (slen == 0) {
            memset(ptr, 0, field->size);
            break;
        }
        if (slen % 2 != 0) {
            return CORM_ERR_TYPE;
        }
        if (slen / 2 > field->size) {
            return CORM_ERR_BOUNDS;
        }
        for (size_t i = 0; i < slen; i += 2) {
            int hi = schema_hex_nibble(src[i]);
            int lo = schema_hex_nibble(src[i + 1]);
            if (hi < 0 || lo < 0) {
                return CORM_ERR_TYPE;
            }
            ptr[i / 2] = (uint8_t)((hi << 4) | lo);
        }
        if (slen / 2 < field->size) {
            memset(ptr + slen / 2, 0, field->size - slen / 2);
        }
        break;
    }
    case CORM_DATETIME: {
        corm_err_t err = CORM_OK;
        int64_t    ts = corm_datetime_from_iso(src, &err);
        if (err != CORM_OK) {
            return err;
        }
        *(int64_t*)ptr = ts;
        break;
    }
    case CORM_JSON:
    case CORM_JSONB: {
        char* dup = corm_strdup(src);
        if (!dup) {
            return CORM_ERR_NOMEM;
        }
        char* old = *(char**)ptr;
        *(char**)ptr = dup;
        corm_free(old);
        break;
    }
    }
    return CORM_OK;
}

/* ── JSON type mapping ── */

const char*
corm_field_json_type(const corm_field_t* field)
{
    if (!field) {
        return "string";
    }
    switch (field->type) {
    case CORM_INT:
    case CORM_INT64:
        return "integer";
    case CORM_FLOAT:
    case CORM_DOUBLE:
        return "number";
    case CORM_STRING:
    case CORM_TEXT:
    case CORM_BLOB:
    case CORM_JSON:
    case CORM_JSONB:
        return "string";
    case CORM_BOOL:
        return "boolean";
    case CORM_DATETIME:
        return "string"; /* format: date-time */
    default:
        return "string";
    }
}

const char*
corm_field_proto_type(const corm_field_t* field)
{
    if (!field) {
        return "string";
    }
    switch (field->type) {
    case CORM_INT:
        return "int32";
    case CORM_INT64:
        return "int64";
    case CORM_FLOAT:
        return "float";
    case CORM_DOUBLE:
        return "double";
    case CORM_STRING:
    case CORM_TEXT:
        return "string";
    case CORM_BLOB:
        return "bytes";
    case CORM_BOOL:
        return "bool";
    case CORM_DATETIME:
        return "int64";
    case CORM_JSON:
    case CORM_JSONB:
        return "string";
    default:
        return "string";
    }
}

/* ── Model → protobuf ── */

int
corm_model_to_proto(const corm_model_t* model, char* buf, size_t bufsz)
{
    if (!model || !model->table_name) {
        return -1;
    }

    /* Convert table_name to PascalCase for message name */
    char   msg_name[128];
    size_t ni = 0;
    int    capitalize = 1;
    for (const char* s = model->table_name; *s && ni < sizeof(msg_name) - 1; s++) {
        if (*s == '_') {
            capitalize = 1;
        } else {
            if (capitalize && ni < sizeof(msg_name) - 1) {
                msg_name[ni++] = (char)toupper((unsigned char)*s);
            } else {
                msg_name[ni++] = *s;
            }
            capitalize = 0;
        }
    }
    msg_name[ni] = '\0';

    if (!buf || bufsz == 0) {
        /* Size query mode */
        int needed = snprintf(NULL, 0, "message %s {\n", msg_name);
        for (int i = 0; i < model->field_count; i++) {
            corm_field_t* f = &model->fields[i];
            needed += snprintf(NULL,
                               0,
                               "  %s %s %s = %d;\n",
                               corm_field_proto_type(f),
                               f->name,
                               (f->flags & CORM_FLAG_NOT_NULL) ? "required" : "optional",
                               i + 1);
        }
        needed += snprintf(NULL, 0, "}\n");
        return needed;
    }

    int written = snprintf(buf, bufsz, "message %s {\n", msg_name);
    if (written < 0 || (size_t)written >= bufsz) {
        return -1;
    }
    char*  p = buf + written;
    size_t remaining = bufsz - (size_t)written;

    for (int i = 0; i < model->field_count; i++) {
        corm_field_t* f = &model->fields[i];
        const char*   card = (f->flags & CORM_FLAG_NOT_NULL) ? "required" : "optional";
        int           n = snprintf(
            p, remaining, "  %s %s %s = %d;\n", card, corm_field_proto_type(f), f->name, i + 1);
        if (n < 0 || (size_t)n >= remaining) {
            return -1;
        }
        p += n;
        remaining -= (size_t)n;
    }

    int n = snprintf(p, remaining, "}\n");
    if (n < 0 || (size_t)n >= remaining) {
        return -1;
    }

    return (int)(p - buf) + n;
}

/* ── Model → OpenAPI ── */

static corm_err_t
openapi_append_json_string(char** p, size_t* remaining, const char* s)
{
    size_t len = strlen(s);
    size_t esc_len = corm__model_json_escape_len(s, len);
    if (esc_len + 2 >= *remaining) {
        return CORM_ERR_BOUNDS;
    }
    *(*p)++ = '"';
    corm__model_json_escape(*p, s, len);
    *p += esc_len;
    *(*p)++ = '"';
    *remaining -= esc_len + 2;
    return CORM_OK;
}

corm_err_t
corm_model_to_openapi(const corm_model_t* model, char* buf, size_t bufsz)
{
    if (!model || !buf || bufsz == 0) {
        return CORM_ERR_NULL;
    }
    buf[0] = '\0';

    if (bufsz < 16) {
        return CORM_ERR_BOUNDS;
    }

    int n = snprintf(buf, bufsz, "{\"type\":\"object\",\"properties\":{");
    if (n < 0 || (size_t)n >= bufsz) {
        return CORM_ERR_BOUNDS;
    }
    char*  p = buf + n;
    size_t remaining = bufsz - (size_t)n;

    int first = 1;
    for (int i = 0; i < model->field_count; i++) {
        corm_field_t* f = &model->fields[i];
        if (!first) {
            n = snprintf(p, remaining, ",");
            if (n < 0 || (size_t)n >= remaining) {
                return CORM_ERR_BOUNDS;
            }
            p += n;
            remaining -= (size_t)n;
        }
        first = 0;

        /* key */
        if (openapi_append_json_string(&p, &remaining, f->name) != CORM_OK) {
            return CORM_ERR_BOUNDS;
        }
        n = snprintf(p, remaining, ":{");
        if (n < 0 || (size_t)n >= remaining) {
            return CORM_ERR_BOUNDS;
        }
        p += n;
        remaining -= (size_t)n;

        /* type */
        const char* jt = corm_field_json_type(f);
        if (f->type == CORM_DATETIME) {
            n = snprintf(p, remaining, "\"type\":\"%s\",\"format\":\"date-time\"", jt);
        } else {
            n = snprintf(p, remaining, "\"type\":\"%s\"", jt);
        }
        if (n < 0 || (size_t)n >= remaining) {
            return CORM_ERR_BOUNDS;
        }
        p += n;
        remaining -= (size_t)n;

        /* description */
        if (f->description) {
            n = snprintf(p, remaining, ",\"description\":\"");
            if (n < 0 || (size_t)n >= remaining) {
                return CORM_ERR_BOUNDS;
            }
            p += n;
            remaining -= (size_t)n;
            size_t desc_len = strlen(f->description);
            size_t esc_len = corm__model_json_escape_len(f->description, desc_len);
            if (esc_len + 2 >= remaining) {
                return CORM_ERR_BOUNDS;
            }
            corm__model_json_escape(p, f->description, desc_len);
            p += esc_len;
            remaining -= esc_len;
            n = snprintf(p, remaining, "\"");
            if (n < 0 || (size_t)n >= remaining) {
                return CORM_ERR_BOUNDS;
            }
            p += n;
            remaining -= (size_t)n;
        }

        n = snprintf(p, remaining, "}");
        if (n < 0 || (size_t)n >= remaining) {
            return CORM_ERR_BOUNDS;
        }
        p += n;
        remaining -= (size_t)n;
    }

    /* Close properties, add required array if any NOT_NULL fields */
    n = snprintf(p, remaining, "},\"required\":[");
    if (n < 0 || (size_t)n >= remaining) {
        return CORM_ERR_BOUNDS;
    }
    p += n;
    remaining -= (size_t)n;

    first = 1;
    for (int i = 0; i < model->field_count; i++) {
        unsigned int fl = model->fields[i].flags;
        /* Primary keys and NOT_NULL fields are required */
        if (fl & (CORM_FLAG_NOT_NULL | CORM_FLAG_PRIMARY)) {
            if (!first) {
                n = snprintf(p, remaining, ",");
                if (n < 0 || (size_t)n >= remaining) {
                    return CORM_ERR_BOUNDS;
                }
                p += n;
                remaining -= (size_t)n;
            }
            first = 0;
            if (openapi_append_json_string(&p, &remaining, model->fields[i].name) != CORM_OK) {
                return CORM_ERR_BOUNDS;
            }
        }
    }
    n = snprintf(p, remaining, "]}");
    if (n < 0 || (size_t)n >= remaining) {
        return CORM_ERR_BOUNDS;
    }

    return CORM_OK;
}
