#include "corm/model.h"
#include "corm/model_schema.h"
#include "internal/corm_internal.h"
#include <ctype.h>
#include <inttypes.h>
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

/* ── JSON string escaping ── */

static size_t
json_escape_len(const char* s, size_t len)
{
    size_t out = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"':
        case '\\':
            out += 2;
            break;
        case '\b':
            out += 2;
            break;
        case '\f':
            out += 2;
            break;
        case '\n':
            out += 2;
            break;
        case '\r':
            out += 2;
            break;
        case '\t':
            out += 2;
            break;
        default:
            if (c < 0x20) {
                out += 6; /* \u00xx */
            } else {
                out += 1;
            }
            break;
        }
    }
    return out;
}

static void
json_escape(char* dst, const char* s, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"':
            *dst++ = '\\';
            *dst++ = '"';
            break;
        case '\\':
            *dst++ = '\\';
            *dst++ = '\\';
            break;
        case '\b':
            *dst++ = '\\';
            *dst++ = 'b';
            break;
        case '\f':
            *dst++ = '\\';
            *dst++ = 'f';
            break;
        case '\n':
            *dst++ = '\\';
            *dst++ = 'n';
            break;
        case '\r':
            *dst++ = '\\';
            *dst++ = 'r';
            break;
        case '\t':
            *dst++ = '\\';
            *dst++ = 't';
            break;
        default:
            if (c < 0x20) {
                dst += snprintf(dst, 7, "\\u00%02x", c);
            } else {
                *dst++ = (char)c;
            }
            break;
        }
    }
    *dst = '\0';
}

/* ── Simple JSON tokenizer (minimal, no allocation) ── */

typedef enum { JSON_NULL, JSON_NUMBER, JSON_STRING, JSON_TRUE, JSON_FALSE, JSON_ERROR } json_type_t;

typedef struct {
    json_type_t type;
    const char* start;
    size_t      len;
} json_token_t;

static const char*
json_skip_ws(const char* p)
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
        p++;
    }
    return p;
}

static json_token_t
json_parse_token(const char* s)
{
    json_token_t t = {JSON_ERROR, NULL, 0};
    s = json_skip_ws(s);
    if (!*s) {
        return t;
    }

    if (*s == '"') {
        /* string literal */
        const char* start = s;
        s++;
        while (*s && *s != '"') {
            if (*s == '\\') {
                if (s[1] == '\0') {
                    return t; /* truncated escape */
                }
                s += 2;
            } else {
                s++;
            }
        }
        if (*s == '"') {
            t.type = JSON_STRING;
            t.start = start;
            t.len = (size_t)(s - start + 1);
        }
    } else if (*s == '{' || *s == '[') {
        /* nested object/array — skip for our simple parser */
        t.type = JSON_ERROR;
    } else {
        /* number or literal — check literals first to avoid zero-length match */
        const char* start = s;
        if (strncmp(start, "true", 4) == 0) {
            t.type = JSON_TRUE;
            t.start = start;
            t.len = 4;
        } else if (strncmp(start, "false", 5) == 0) {
            t.type = JSON_FALSE;
            t.start = start;
            t.len = 5;
        } else if (strncmp(start, "null", 4) == 0) {
            t.type = JSON_NULL;
            t.start = start;
            t.len = 4;
        } else {
            /* numeric literal */
            if (*s == '-') {
                s++;
            }
            while (*s && isdigit((unsigned char)*s)) {
                s++;
            }
            if (*s == '.') {
                s++;
                while (*s && isdigit((unsigned char)*s)) {
                    s++;
                }
            }
            if (*s == 'e' || *s == 'E') {
                s++;
                if (*s == '+' || *s == '-') {
                    s++;
                }
                while (*s && isdigit((unsigned char)*s)) {
                    s++;
                }
            }
            if (s - start > 0) {
                t.type = JSON_NUMBER;
                t.start = start;
                t.len = (size_t)(s - start);
            }
        }
    }
    return t;
}

/* Find a JSON key by name in the top-level '{...}' object. Returns token or JSON_ERROR. */
static json_token_t
json_find_key(const char* json, const char* key)
{
    const char* p = json_skip_ws(json);
    size_t      key_len = strlen(key);

    if (*p != '{') {
        return (json_token_t){JSON_ERROR, NULL, 0};
    }
    p++;

    while (*p) {
        p = json_skip_ws(p);
        if (*p == '}') {
            return (json_token_t){JSON_ERROR, NULL, 0};
        }
        if (*p != '"') {
            return (json_token_t){JSON_ERROR, NULL, 0};
        }
        /* find end of key string */
        const char* ks = p;
        p++;
        while (*p && *p != '"') {
            if (*p == '\\') {
                if (p[1] == '\0') {
                    return (json_token_t){JSON_ERROR, NULL, 0};
                }
                p += 2;
            } else {
                p++;
            }
        }
        if (*p != '"') {
            return (json_token_t){JSON_ERROR, NULL, 0};
        }
        size_t klen = (size_t)(p - ks) - 1; /* exclude opening quote */
        if (klen == key_len && strncmp(ks + 1, key, key_len) == 0) {
            /* found key, skip to colon */
            p++;
            p = json_skip_ws(p);
            if (*p != ':') {
                return (json_token_t){JSON_ERROR, NULL, 0};
            }
            p++;
            return json_parse_token(p);
        }
        /* key not matched — advance past closing quote, colon, and value */
        p++; /* skip closing '"' of key */
        p = json_skip_ws(p);
        if (*p != ':') {
            return (json_token_t){JSON_ERROR, NULL, 0};
        }
        p++;
        p = json_skip_ws(p);
        /* skip value */
        if (*p == '"') {
            p++;
            while (*p && *p != '"') {
                if (*p == '\\') {
                    if (p[1] == '\0') {
                        return (json_token_t){JSON_ERROR, NULL, 0};
                    }
                    p += 2;
                } else {
                    p++;
                }
            }
            if (*p == '"') {
                p++;
            }
        } else if (*p == '{' || *p == '[') {
            /* skip nested — track strings so braces inside strings don't skew depth */
            char open = *p;
            char close = (open == '{') ? '}' : ']';
            int  depth = 1;
            bool in_str = false;
            p++;
            while (*p && depth > 0) {
                if (in_str) {
                    if (*p == '\\') {
                        if (p[1] == '\0') {
                            return (json_token_t){JSON_ERROR, NULL, 0};
                        }
                        p += 2;
                        continue;
                    } else if (*p == '"') {
                        in_str = false;
                    }
                } else {
                    if (*p == '"') {
                        in_str = true;
                    } else if (*p == open) {
                        depth++;
                    } else if (*p == close) {
                        depth--;
                    }
                }
                p++;
            }
            if (depth > 0) {
                return (json_token_t){JSON_ERROR, NULL, 0};
            }
        } else {
            while (*p && *p != ',' && *p != '}' && *p != ']') {
                p++;
            }
        }
        p = json_skip_ws(p);
        if (*p == ',') {
            p++;
        }
    }
    return (json_token_t){JSON_ERROR, NULL, 0};
}

/* ── Field encode/decode ── */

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
        snprintf(buf, bufsz, "%.9g", *(float*)ptr);
        break;
    case CORM_DOUBLE:
        snprintf(buf, bufsz, "%.15g", *(double*)ptr);
        break;
    case CORM_STRING:
        snprintf(buf, bufsz, "%s", (char*)ptr);
        break;
    case CORM_TEXT: {
        char* s = *(char**)ptr;
        snprintf(buf, bufsz, "%s", s ? s : "");
        break;
    }
    case CORM_BOOL:
        snprintf(buf, bufsz, "%s", *(bool*)ptr ? "true" : "false");
        break;
    case CORM_BLOB:
        snprintf(buf, bufsz, "<blob %zu bytes>", field->size);
        break;
    case CORM_DATETIME: {
        int64_t ts = *(int64_t*)ptr;
        char*   iso = corm_datetime_to_iso(ts, buf, bufsz);
        if (!iso) {
            snprintf(buf, bufsz, "0");
        }
        break;
    }
    case CORM_JSON: {
        char* s = *(char**)ptr;
        snprintf(buf, bufsz, "%s", s ? s : "");
        break;
    }
    case CORM_JSONB: {
        snprintf(buf, bufsz, "<jsonb %zu bytes>", field->size);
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
    case CORM_FLOAT:
        *(float*)ptr = (float)atof(src);
        break;
    case CORM_DOUBLE:
        *(double*)ptr = atof(src);
        break;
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
    case CORM_BLOB:
        /* decode from hex string */
        if (strncmp(src, "<blob ", 6) == 0) {
            memset(ptr, 0, field->size);
        }
        break;
    case CORM_DATETIME: {
        corm_err_t err = 0;
        int64_t    ts = corm_datetime_from_iso(src, &err);
        (void)err;
        *(int64_t*)ptr = ts;
        break;
    }
    case CORM_JSON: {
        char* dup = corm_strdup(src);
        if (!dup) {
            return CORM_ERR_NOMEM;
        }
        char* old = *(char**)ptr;
        *(char**)ptr = dup;
        corm_free(old);
        break;
    }
    case CORM_JSONB:
        break;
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

/* ── Model → JSON ── */

corm_err_t
corm_model_to_json(const corm_model_t* model, const void* record, char** out)
{
    if (!model || !record || !out) {
        return CORM_ERR_NULL;
    }
    *out = NULL;

    /* Two-pass: first compute total length */
    size_t total = 2;                 /* {} */
    for (int i = 0; i < model->field_count; i++) {
        corm_field_t* f = &model->fields[i];
        total += 2;                   /* ", " */
        total += strlen(f->name) + 3; /* "name": */
        total += 2;                   /* " " */

        char tmp[512];
        corm_field_encode(f, record, tmp, sizeof(tmp));
        size_t escaped = json_escape_len(tmp, strlen(tmp));
        total += escaped + 2; /* escaped string + quotes */
    }

    char* buf = (char*)corm_malloc(total + 1);
    if (!buf) {
        return CORM_ERR_NOMEM;
    }

    char*  p = buf;
    size_t remaining = total + 1;
    int    n = snprintf(p, remaining, "{");
    if (n < 0 || (size_t)n >= remaining) {
        corm_free(buf);
        return CORM_ERR_BOUNDS;
    }
    p += n;
    remaining -= (size_t)n;
    int first = 1;
    for (int i = 0; i < model->field_count; i++) {
        corm_field_t* f = &model->fields[i];
        if (!first) {
            n = snprintf(p, remaining, ",");
            if (n < 0 || (size_t)n >= remaining) {
                corm_free(buf);
                return CORM_ERR_BOUNDS;
            }
            p += n;
            remaining -= (size_t)n;
        }
        first = 0;

        n = snprintf(p, remaining, "\"%s\": ", f->name);
        if (n < 0 || (size_t)n >= remaining) {
            corm_free(buf);
            return CORM_ERR_BOUNDS;
        }
        p += n;
        remaining -= (size_t)n;

        char encoded[512];
        corm_field_encode(f, record, encoded, sizeof(encoded));

        if (f->type == CORM_INT || f->type == CORM_INT64 || f->type == CORM_FLOAT ||
            f->type == CORM_DOUBLE || f->type == CORM_BOOL) {
            n = snprintf(p, remaining, "%s", encoded);
            if (n < 0 || (size_t)n >= remaining) {
                corm_free(buf);
                return CORM_ERR_BOUNDS;
            }
            p += n;
            remaining -= (size_t)n;
        } else {
            size_t escaped = json_escape_len(encoded, strlen(encoded));
            if (escaped + 3 > remaining) {
                corm_free(buf);
                return CORM_ERR_BOUNDS;
            }
            *p++ = '"';
            remaining--;
            json_escape(p, encoded, strlen(encoded));
            size_t w = strlen(p);
            p += w;
            remaining -= w;
            *p++ = '"';
            remaining--;
        }
    }
    n = snprintf(p, remaining, "}");
    if (n < 0 || (size_t)n >= remaining) {
        corm_free(buf);
        return CORM_ERR_BOUNDS;
    }

    *out = buf;
    return CORM_OK;
}

/* ── JSON → Model ── */

corm_err_t
corm_model_from_json(const corm_model_t* model, void* record, const char* json)
{
    if (!model || !record || !json) {
        return CORM_ERR_NULL;
    }

    for (int i = 0; i < model->field_count; i++) {
        corm_field_t* f = &model->fields[i];
        json_token_t  tok = json_find_key(json, f->name);
        if (tok.type == JSON_ERROR) {
            /* Field not present — skip (leave as-is) */
            continue;
        }

        char   buf[512];
        size_t copy_len = tok.len;
        if (copy_len >= sizeof(buf)) {
            return CORM_ERR_BOUNDS;
        }
        memcpy(buf, tok.start, copy_len);
        buf[copy_len] = '\0';

        /* Strip quotes from string tokens and unescape */
        if (tok.type == JSON_STRING && copy_len >= 2) {
            /* Move content from buf[1..copy_len-2] to buf[0..] */
            char*  src = buf + 1;
            size_t slen = copy_len - 2;
            size_t di = 0;
            for (size_t si = 0; si < slen && di < sizeof(buf) - 1; si++) {
                if (src[si] == '\\' && si + 1 < slen) {
                    switch (src[si + 1]) {
                    case '"':
                        buf[di++] = '"';
                        si++;
                        break;
                    case '\\':
                        buf[di++] = '\\';
                        si++;
                        break;
                    case 'b':
                        buf[di++] = '\b';
                        si++;
                        break;
                    case 'f':
                        buf[di++] = '\f';
                        si++;
                        break;
                    case '/':
                        buf[di++] = '/';
                        si++;
                        break;
                    case 'n':
                        buf[di++] = '\n';
                        si++;
                        break;
                    case 't':
                        buf[di++] = '\t';
                        si++;
                        break;
                    case 'r':
                        buf[di++] = '\r';
                        si++;
                        break;
                    case 'u': {
                        /* \uXXXX decodes to UTF-8; malformed escapes are hard
                         * errors, never silent data loss. */
                        if (si + 5 >= slen) {
                            return CORM_ERR_BOUNDS; /* truncated escape */
                        }
                        unsigned cp = 0;
                        for (int k = 2; k <= 5; k++) {
                            char c = src[si + (size_t)k];
                            cp <<= 4;
                            if (c >= '0' && c <= '9') {
                                cp |= (unsigned)(c - '0');
                            } else if (c >= 'a' && c <= 'f') {
                                cp |= (unsigned)(c - 'a' + 10);
                            } else if (c >= 'A' && c <= 'F') {
                                cp |= (unsigned)(c - 'A' + 10);
                            } else {
                                return CORM_ERR_TYPE; /* invalid hex digit */
                            }
                        }
                        if (cp == 0 || (cp >= 0xD800 && cp <= 0xDFFF)) {
                            return CORM_ERR_TYPE; /* NUL byte or lone surrogate */
                        }
                        if (di + 3 >= sizeof(buf)) {
                            return CORM_ERR_BOUNDS;
                        }
                        if (cp < 0x80) {
                            buf[di++] = (char)cp;
                        } else if (cp < 0x800) {
                            buf[di++] = (char)(0xC0 | (cp >> 6));
                            buf[di++] = (char)(0x80 | (cp & 0x3F));
                        } else {
                            buf[di++] = (char)(0xE0 | (cp >> 12));
                            buf[di++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                            buf[di++] = (char)(0x80 | (cp & 0x3F));
                        }
                        si += 5;
                        break;
                    }
                    default:
                        buf[di++] = src[si];
                        break;
                    }
                } else {
                    buf[di++] = src[si];
                }
            }
            buf[di] = '\0';
            corm_err_t derr = corm_field_decode(f, record, buf);
            if (derr != CORM_OK) {
                return derr;
            }
        } else if (tok.type == JSON_NUMBER) {
            corm_err_t derr = corm_field_decode(f, record, buf);
            if (derr != CORM_OK) {
                return derr;
            }
        } else if (tok.type == JSON_TRUE) {
            char       one[] = "1";
            corm_err_t derr = corm_field_decode(f, record, one);
            if (derr != CORM_OK) {
                return derr;
            }
        } else if (tok.type == JSON_FALSE) {
            char       zero[] = "0";
            corm_err_t derr = corm_field_decode(f, record, zero);
            if (derr != CORM_OK) {
                return derr;
            }
        }
        /* JSON_NULL: skip, leave field unchanged */
    }
    return CORM_OK;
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
        n = snprintf(p, remaining, "\"%s\":{", f->name);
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
            size_t esc_len = json_escape_len(f->description, desc_len);
            if (esc_len + 2 >= remaining) {
                return CORM_ERR_BOUNDS;
            }
            json_escape(p, f->description, desc_len);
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
            n = snprintf(p, remaining, "\"%s\"", model->fields[i].name);
            if (n < 0 || (size_t)n >= remaining) {
                return CORM_ERR_BOUNDS;
            }
            p += n;
            remaining -= (size_t)n;
        }
    }
    n = snprintf(p, remaining, "]}");
    if (n < 0 || (size_t)n >= remaining) {
        return CORM_ERR_BOUNDS;
    }

    return CORM_OK;
}
