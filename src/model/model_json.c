/**
 * @file model_json.c
 * @brief JSON tokenizing/escaping utilities and model ⇄ JSON record (de)serialization.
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

typedef enum { JSON_NULL, JSON_NUMBER, JSON_STRING, JSON_TRUE, JSON_FALSE, JSON_ERROR } json_type_t;

typedef struct {
    json_type_t type;
    const char* start;
    size_t      len;
} json_token_t;

/* ── JSON string escaping ── */

size_t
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

void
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
