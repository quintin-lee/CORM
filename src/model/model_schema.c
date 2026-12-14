/**
 * @file model_schema.c
 * @brief JSON record serialization and JSON Schema / Protobuf / OpenAPI schema generators.
 */
#include "corm/model.h"
#include "corm/model_schema.h"
#include "internal/corm_internal.h"
#include <ctype.h>
#include <inttypes.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum { JSON_NULL, JSON_NUMBER, JSON_STRING, JSON_TRUE, JSON_FALSE, JSON_ERROR } json_type_t;

typedef struct {
    json_type_t type;
    const char* start;
    size_t      len;
} json_token_t;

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

/* ── Model → JSON ── */

static corm_err_t
json_append_escaped_str(corm_strbuf_t* js, const char* s)
{
    size_t slen = strlen(s);
    size_t esclen = json_escape_len(s, slen);
    if (corm_strbuf_grow(js, esclen + 2) != CORM_OK) {
        return CORM_ERR_NOMEM;
    }
    js->buf[js->len++] = '"';
    json_escape(js->buf + js->len, s, slen);
    js->len += esclen;
    js->buf[js->len++] = '"';
    js->buf[js->len] = '\0';
    return CORM_OK;
}

corm_err_t
corm_model_to_json(const corm_model_t* model, const void* record, char** out)
{
    if (!model || !record || !out) {
        return CORM_ERR_NULL;
    }
    *out = NULL;

    corm_strbuf_t js;
    corm_strbuf_init(&js);
    if (corm_strbuf_append(&js, "{") != CORM_OK) {
        corm_strbuf_free(&js);
        return CORM_ERR_NOMEM;
    }

    for (int i = 0; i < model->field_count; i++) {
        corm_field_t* f = &model->fields[i];
        if (i > 0 && corm_strbuf_append(&js, ",") != CORM_OK) {
            corm_strbuf_free(&js);
            return CORM_ERR_NOMEM;
        }
        if (json_append_escaped_str(&js, f->name ? f->name : "") != CORM_OK ||
            corm_strbuf_append(&js, ": ") != CORM_OK) {
            corm_strbuf_free(&js);
            return CORM_ERR_NOMEM;
        }

        /* Heap string types (TEXT/JSON/JSONB) avoid fixed 512B truncation when using default encode */
        if (!f->encode && (f->type == CORM_TEXT || f->type == CORM_JSON || f->type == CORM_JSONB)) {
            const char* raw = *(const char* const*)((const uint8_t*)record + f->offset);
            if (json_append_escaped_str(&js, raw ? raw : "") != CORM_OK) {
                corm_strbuf_free(&js);
                return CORM_ERR_NOMEM;
            }
            continue;
        }

        size_t enc_cap = (f->size > 512 && f->size <= (16ULL * 1024ULL * 1024ULL)) ? f->size : 512;
        char   stack_enc[512];
        char*  dyn_enc = NULL;
        char*  encoded = stack_enc;
        if (enc_cap > sizeof(stack_enc)) {
            dyn_enc = (char*)corm_malloc(enc_cap);
            if (!dyn_enc) {
                corm_strbuf_free(&js);
                return CORM_ERR_NOMEM;
            }
            encoded = dyn_enc;
        }

        corm_err_t eerr = corm_field_encode(f, record, encoded, enc_cap);
        if (eerr != CORM_OK) {
            corm_free(dyn_enc);
            corm_strbuf_free(&js);
            return eerr;
        }

        corm_err_t app_err = CORM_OK;
        if (f->type == CORM_INT || f->type == CORM_INT64 || f->type == CORM_FLOAT ||
            f->type == CORM_DOUBLE || f->type == CORM_BOOL) {
            app_err = corm_strbuf_append(&js, encoded);
        } else {
            app_err = json_append_escaped_str(&js, encoded);
        }
        corm_free(dyn_enc);
        if (app_err != CORM_OK) {
            corm_strbuf_free(&js);
            return app_err;
        }
    }

    if (corm_strbuf_append(&js, "}") != CORM_OK) {
        corm_strbuf_free(&js);
        return CORM_ERR_NOMEM;
    }

    *out = js.buf;
    return CORM_OK;
}

/* ── JSON → Model ── */

static corm_err_t
json_decode_unicode_escape(
    const char* src, size_t slen, size_t* io_si, char* buf, size_t bufsz, size_t* io_di)
{
    size_t si = *io_si;
    size_t di = *io_di;
    if (si + 5 >= slen) {
        return CORM_ERR_BOUNDS;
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
            return CORM_ERR_TYPE;
        }
    }
    if (cp == 0 || (cp >= 0xD800 && cp <= 0xDFFF)) {
        return CORM_ERR_TYPE;
    }
    if (di + 3 >= bufsz) {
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
    *io_si = si + 5;
    *io_di = di;
    return CORM_OK;
}

static corm_err_t
json_unescape_string_inplace(char* buf, size_t copy_len, size_t bufsz)
{
    char*  src = buf + 1;
    size_t slen = copy_len - 2;
    size_t di = 0;

    for (size_t si = 0; si < slen && di < bufsz - 1; si++) {
        if (src[si] != '\\' || si + 1 >= slen) {
            buf[di++] = src[si];
            continue;
        }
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
            corm_err_t uerr = json_decode_unicode_escape(src, slen, &si, buf, bufsz, &di);
            if (uerr != CORM_OK) {
                return uerr;
            }
            break;
        }
        default:
            buf[di++] = src[si];
            break;
        }
    }
    buf[di] = '\0';
    return CORM_OK;
}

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
            continue;
        }

        char   stack_buf[512];
        char*  dyn_buf = NULL;
        char*  buf = stack_buf;
        size_t bufsz = sizeof(stack_buf);
        size_t copy_len = tok.len;
        if (copy_len >= (16ULL * 1024ULL * 1024ULL)) {
            return CORM_ERR_BOUNDS;
        }
        if (copy_len >= sizeof(stack_buf)) {
            dyn_buf = (char*)corm_malloc(copy_len + 1);
            if (!dyn_buf) {
                return CORM_ERR_NOMEM;
            }
            buf = dyn_buf;
            bufsz = copy_len + 1;
        }
        memcpy(buf, tok.start, copy_len);
        buf[copy_len] = '\0';

        corm_err_t derr = CORM_OK;
        if (tok.type == JSON_STRING && copy_len >= 2) {
            derr = json_unescape_string_inplace(buf, copy_len, bufsz);
            if (derr == CORM_OK) {
                derr = corm_field_decode(f, record, buf);
            }
        } else if (tok.type == JSON_NUMBER) {
            derr = corm_field_decode(f, record, buf);
        } else if (tok.type == JSON_TRUE) {
            char one[] = "1";
            derr = corm_field_decode(f, record, one);
        } else if (tok.type == JSON_FALSE) {
            char zero[] = "0";
            derr = corm_field_decode(f, record, zero);
        }
        corm_free(dyn_buf);
        if (derr != CORM_OK) {
            return derr;
        }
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

static corm_err_t
openapi_append_json_string(char** p, size_t* remaining, const char* s)
{
    size_t len = strlen(s);
    size_t esc_len = json_escape_len(s, len);
    if (esc_len + 2 >= *remaining) {
        return CORM_ERR_BOUNDS;
    }
    *(*p)++ = '"';
    json_escape(*p, s, len);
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
