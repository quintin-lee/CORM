/**
 * @file cache_codec.c
 * @brief SHA-256 query key builder and bounds-checked binary codec for cached result sets.
 */
#include "corm/cache.h"
#include "internal/corm_internal.h"
#include "cache_internal.h"

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Codec & SHA-256 constants and types ── */

#define SHA256_ROTR(a, b) (((a) >> (b)) | ((a) << (32 - (b))))

typedef struct {
    uint8_t* buf;
    size_t   len;
    size_t   cap;
} byte_writer_t;

typedef struct {
    const uint8_t* buf;
    size_t         len;
    size_t         pos;
} byte_reader_t;

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t  data[64];
    size_t   datalen;
} corm_sha256_ctx_t;

static const uint32_t k_sha256[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
    0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
    0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
    0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
    0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
    0xc67178f2u};

static const char k_hex_digits[] = "0123456789abcdef";

/* ── Binary Result Set Codec Helpers ── */

static bool
bw_reserve(byte_writer_t* bw, size_t add)
{
    if (add > SIZE_MAX - bw->len) {
        return false;
    }
    size_t need = bw->len + add;
    if (need <= bw->cap) {
        return true;
    }
    size_t ncap = bw->cap ? bw->cap : 256;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2) {
            return false;
        }
        ncap *= 2;
    }
    uint8_t* next = (uint8_t*)corm_realloc(bw->buf, ncap);
    if (!next) {
        return false;
    }
    bw->buf = next;
    bw->cap = ncap;
    return true;
}

static bool
bw_u8(byte_writer_t* bw, uint8_t v)
{
    if (!bw_reserve(bw, 1)) {
        return false;
    }
    bw->buf[bw->len++] = v;
    return true;
}

static bool
bw_u32(byte_writer_t* bw, uint32_t v)
{
    if (!bw_reserve(bw, 4)) {
        return false;
    }
    bw->buf[bw->len++] = (uint8_t)(v & 0xFF);
    bw->buf[bw->len++] = (uint8_t)((v >> 8) & 0xFF);
    bw->buf[bw->len++] = (uint8_t)((v >> 16) & 0xFF);
    bw->buf[bw->len++] = (uint8_t)((v >> 24) & 0xFF);
    return true;
}

static bool
bw_u64(byte_writer_t* bw, uint64_t v)
{
    if (!bw_reserve(bw, 8)) {
        return false;
    }
    for (int i = 0; i < 8; i++) {
        bw->buf[bw->len++] = (uint8_t)((v >> (i * 8)) & 0xFF);
    }
    return true;
}

static bool
bw_bytes(byte_writer_t* bw, const void* src, size_t n)
{
    if (!bw_reserve(bw, n)) {
        return false;
    }
    if (n > 0) {
        memcpy(bw->buf + bw->len, src, n);
        bw->len += n;
    }
    return true;
}

static bool
br_u8(byte_reader_t* br, uint8_t* out)
{
    if (1 > br->len - br->pos) {
        return false;
    }
    *out = br->buf[br->pos++];
    return true;
}

static bool
br_u32(byte_reader_t* br, uint32_t* out)
{
    if (4 > br->len - br->pos) {
        return false;
    }
    const uint8_t* p = br->buf + br->pos;
    *out = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    br->pos += 4;
    return true;
}

static bool
br_u64(byte_reader_t* br, uint64_t* out)
{
    if (8 > br->len - br->pos) {
        return false;
    }
    const uint8_t* p = br->buf + br->pos;
    uint64_t       v = 0;
    for (int i = 0; i < 8; i++) {
        v |= ((uint64_t)p[i]) << (i * 8);
    }
    *out = v;
    br->pos += 8;
    return true;
}

/* Guard decoded cell field type enum against out-of-range wire tags. */
static bool
is_valid_field_type(uint32_t t)
{
    return t <= (uint32_t)CORM_JSONB;
}

static corm_err_t
result_decode_cell(byte_reader_t* br, corm_value_t* v)
{
    uint32_t vt = 0;
    if (!br_u32(br, &vt) || !is_valid_field_type(vt)) {
        return CORM_ERR_BOUNDS;
    }
    v->type = (corm_field_type_t)vt;
    switch (v->type) {
    case CORM_INT:
    case CORM_INT64:
    case CORM_DATETIME: {
        uint64_t raw = 0;
        if (!br_u64(br, &raw)) {
            return CORM_ERR_BOUNDS;
        }
        v->v.i = (int64_t)raw;
        return CORM_OK;
    }
    case CORM_FLOAT:
    case CORM_DOUBLE: {
        uint64_t raw = 0;
        if (!br_u64(br, &raw)) {
            return CORM_ERR_BOUNDS;
        }
        memcpy(&v->v.f, &raw, sizeof(raw));
        return CORM_OK;
    }
    case CORM_BOOL: {
        uint8_t b = 0;
        if (!br_u8(br, &b)) {
            return CORM_ERR_BOUNDS;
        }
        v->v.b = b != 0;
        return CORM_OK;
    }
    case CORM_BLOB: {
        uint32_t blen = 0;
        if (!br_u32(br, &blen) || (size_t)blen > br->len - br->pos) {
            return CORM_ERR_BOUNDS;
        }
        if (blen > 0) {
            v->v.blob.data = (uint8_t*)corm_malloc(blen);
            if (!v->v.blob.data) {
                return CORM_ERR_NOMEM;
            }
            memcpy(v->v.blob.data, br->buf + br->pos, blen);
            v->v.blob.len = blen;
            br->pos += blen;
        }
        return CORM_OK;
    }
    case CORM_STRING:
    case CORM_TEXT:
    case CORM_JSON:
    case CORM_JSONB: {
        uint32_t slen = 0;
        if (!br_u32(br, &slen) || (size_t)slen > br->len - br->pos) {
            return CORM_ERR_BOUNDS;
        }
        v->v.s = (char*)corm_malloc((size_t)slen + 1);
        if (!v->v.s) {
            return CORM_ERR_NOMEM;
        }
        if (slen > 0) {
            memcpy(v->v.s, br->buf + br->pos, slen);
        }
        v->v.s[slen] = '\0';
        br->pos += slen;
        return CORM_OK;
    }
    default:
        return CORM_ERR_BOUNDS;
    }
}

/* ── Canonical Query Hashing (SHA-256) Helpers ── */

static void
sha256_transform(corm_sha256_ctx_t* ctx, const uint8_t data[64])
{
    uint32_t m[64];
    for (int i = 0, j = 0; i < 16; i++, j += 4) {
        m[i] = ((uint32_t)data[j] << 24) | ((uint32_t)data[j + 1] << 16) |
               ((uint32_t)data[j + 2] << 8) | (uint32_t)data[j + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = SHA256_ROTR(m[i - 15], 7) ^ SHA256_ROTR(m[i - 15], 18) ^ (m[i - 15] >> 3);
        uint32_t s1 = SHA256_ROTR(m[i - 2], 17) ^ SHA256_ROTR(m[i - 2], 19) ^ (m[i - 2] >> 10);
        m[i] = m[i - 16] + s0 + m[i - 7] + s1;
    }

    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = SHA256_ROTR(e, 6) ^ SHA256_ROTR(e, 11) ^ SHA256_ROTR(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + S1 + ch + k_sha256[i] + m[i];
        uint32_t S0 = SHA256_ROTR(a, 2) ^ SHA256_ROTR(a, 13) ^ SHA256_ROTR(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = S0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }
    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

static void
sha256_init(corm_sha256_ctx_t* ctx)
{
    ctx->datalen = 0;
    ctx->bitlen = 0;
    ctx->state[0] = 0x6a09e667u;
    ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u;
    ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu;
    ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu;
    ctx->state[7] = 0x5be0cd19u;
}

static void
sha256_update(corm_sha256_ctx_t* ctx, const void* data, size_t len)
{
    const uint8_t* p = (const uint8_t*)data;
    for (size_t i = 0; i < len; i++) {
        ctx->data[ctx->datalen++] = p[i];
        if (ctx->datalen == 64) {
            sha256_transform(ctx, ctx->data);
            ctx->bitlen += 512;
            ctx->datalen = 0;
        }
    }
}

static void
sha256_final(corm_sha256_ctx_t* ctx, uint8_t hash[32])
{
    size_t i = ctx->datalen;
    if (ctx->datalen < 56) {
        ctx->data[i++] = 0x80;
        while (i < 56) {
            ctx->data[i++] = 0x00;
        }
    } else {
        ctx->data[i++] = 0x80;
        while (i < 64) {
            ctx->data[i++] = 0x00;
        }
        sha256_transform(ctx, ctx->data);
        memset(ctx->data, 0, 56);
    }
    ctx->bitlen += (uint64_t)ctx->datalen * 8;
    for (int j = 0; j < 8; j++) {
        ctx->data[63 - j] = (uint8_t)((ctx->bitlen >> (j * 8)) & 0xFF);
    }
    sha256_transform(ctx, ctx->data);
    for (int j = 0; j < 8; j++) {
        hash[j * 4 + 0] = (uint8_t)((ctx->state[j] >> 24) & 0xFF);
        hash[j * 4 + 1] = (uint8_t)((ctx->state[j] >> 16) & 0xFF);
        hash[j * 4 + 2] = (uint8_t)((ctx->state[j] >> 8) & 0xFF);
        hash[j * 4 + 3] = (uint8_t)(ctx->state[j] & 0xFF);
    }
}

static void
sha256_str(corm_sha256_ctx_t* ctx, const char* s)
{
    if (!s) {
        uint8_t tag = 0xFF;
        sha256_update(ctx, &tag, 1);
        return;
    }
    uint8_t  tag = 0x01;
    uint64_t len = (uint64_t)strlen(s);
    sha256_update(ctx, &tag, 1);
    sha256_update(ctx, &len, sizeof(len));
    sha256_update(ctx, s, (size_t)len);
}

static void
sha256_value(corm_sha256_ctx_t* ctx, const corm_value_t* v)
{
    if (!v) {
        uint8_t tag = 0xFE;
        sha256_update(ctx, &tag, 1);
        return;
    }
    uint8_t  is_null = v->is_null ? 1 : 0;
    uint32_t t = (uint32_t)v->type;
    sha256_update(ctx, &is_null, 1);
    sha256_update(ctx, &t, sizeof(t));
    if (is_null) {
        return;
    }
    switch (v->type) {
    case CORM_INT:
    case CORM_INT64:
    case CORM_DATETIME:
        sha256_update(ctx, &v->v.i, sizeof(v->v.i));
        break;
    case CORM_FLOAT:
    case CORM_DOUBLE:
        sha256_update(ctx, &v->v.f, sizeof(v->v.f));
        break;
    case CORM_BOOL: {
        uint8_t b = v->v.b ? 1 : 0;
        sha256_update(ctx, &b, 1);
        break;
    }
    case CORM_BLOB: {
        uint64_t blen = (uint64_t)v->v.blob.len;
        sha256_update(ctx, &blen, sizeof(blen));
        if (v->v.blob.data && v->v.blob.len > 0) {
            sha256_update(ctx, v->v.blob.data, v->v.blob.len);
        }
        break;
    }
    default:
        sha256_str(ctx, v->v.s);
        break;
    }
}

static bool
sha256_expr(corm_sha256_ctx_t* ctx, const corm_expr_t* e, int depth)
{
    if (depth > CORM_EXPR_MAX_DEPTH) {
        return false;
    }
    if (!e) {
        uint8_t tag = 0xFD;
        sha256_update(ctx, &tag, 1);
        return true;
    }
    uint32_t et = (uint32_t)e->type;
    sha256_update(ctx, &et, sizeof(et));
    switch (e->type) {
    case CORM_EXPR_COLUMN:
        sha256_str(ctx, e->data.col.name);
        break;
    case CORM_EXPR_LITERAL:
        sha256_value(ctx, &e->data.lit.value);
        break;
    case CORM_EXPR_BINOP: {
        uint32_t op = (uint32_t)e->data.bin.op;
        sha256_update(ctx, &op, sizeof(op));
        if (!sha256_expr(ctx, e->data.bin.left, depth + 1) ||
            !sha256_expr(ctx, e->data.bin.right, depth + 1)) {
            return false;
        }
        break;
    }
    case CORM_EXPR_UNOP:
    case CORM_EXPR_NOT: {
        uint32_t op = (uint32_t)e->data.unop.op;
        sha256_update(ctx, &op, sizeof(op));
        if (!sha256_expr(ctx, e->data.unop.operand, depth + 1)) {
            return false;
        }
        break;
    }
    case CORM_EXPR_LIST:
        sha256_update(ctx, &e->data.list.count, sizeof(e->data.list.count));
        for (int i = 0; i < e->data.list.count; i++) {
            sha256_value(ctx, &e->data.list.items[i]);
        }
        break;
    case CORM_EXPR_SUBQUERY:
    case CORM_EXPR_EXISTS:
        sha256_str(ctx, e->data.subq.sql);
        sha256_update(ctx, &e->data.subq.param_count, sizeof(e->data.subq.param_count));
        for (int i = 0; i < e->data.subq.param_count; i++) {
            sha256_value(ctx, &e->data.subq.params[i]);
        }
        break;
    }
    return true;
}

/* ── Intra-Cache Codec & Hashing API ── */

/* Serialize a `corm_result_t` into versioned binary wire format ("CRMC" v1) with size bounds. */
bool
corm_cache_result_encode(const corm_result_t* res, uint8_t** out_buf, size_t* out_len)
{
    if (!res || !out_buf || !out_len || res->column_count < 0 || res->column_count > 4096 ||
        res->row_count < 0 || res->row_count > 1000000) {
        return false;
    }
    if (res->column_count == 0 && res->row_count > 0) {
        return false;
    }
    if (res->column_count > 0 && (!res->column_names || !res->column_types)) {
        return false;
    }
    if (res->row_count > 0 && !res->rows) {
        return false;
    }
    byte_writer_t bw = {0};
    if (!bw_bytes(&bw, "CRMC", 4) || !bw_u32(&bw, 1) || !bw_u32(&bw, (uint32_t)res->column_count) ||
        !bw_u32(&bw, (uint32_t)res->row_count)) {
        corm_free(bw.buf);
        return false;
    }

    for (int c = 0; c < res->column_count; c++) {
        const char* cname = res->column_names[c] ? res->column_names[c] : "";
        size_t      clen_sz = strlen(cname);
        if (clen_sz > UINT32_MAX) {
            corm_free(bw.buf);
            return false;
        }
        uint32_t clen = (uint32_t)clen_sz;
        if (!bw_u32(&bw, clen) || !bw_bytes(&bw, cname, clen) ||
            !bw_u32(&bw, (uint32_t)res->column_types[c])) {
            corm_free(bw.buf);
            return false;
        }
    }

    for (int r = 0; r < res->row_count; r++) {
        if (!res->rows[r]) {
            corm_free(bw.buf);
            return false;
        }
        for (int c = 0; c < res->column_count; c++) {
            const corm_value_t* v = &res->rows[r][c];
            if (!bw_u8(&bw, v->is_null ? 1 : 0)) {
                corm_free(bw.buf);
                return false;
            }
            if (v->is_null) {
                continue;
            }
            if (!bw_u32(&bw, (uint32_t)v->type)) {
                corm_free(bw.buf);
                return false;
            }
            switch (v->type) {
            case CORM_INT:
            case CORM_INT64:
            case CORM_DATETIME:
                if (!bw_u64(&bw, (uint64_t)v->v.i)) {
                    corm_free(bw.buf);
                    return false;
                }
                break;
            case CORM_FLOAT:
            case CORM_DOUBLE: {
                uint64_t raw = 0;
                memcpy(&raw, &v->v.f, sizeof(raw));
                if (!bw_u64(&bw, raw)) {
                    corm_free(bw.buf);
                    return false;
                }
                break;
            }
            case CORM_BOOL:
                if (!bw_u8(&bw, v->v.b ? 1 : 0)) {
                    corm_free(bw.buf);
                    return false;
                }
                break;
            case CORM_BLOB: {
                if (v->v.blob.data && v->v.blob.len > UINT32_MAX) {
                    corm_free(bw.buf);
                    return false;
                }
                uint32_t blen = v->v.blob.data ? (uint32_t)v->v.blob.len : 0;
                if (!bw_u32(&bw, blen) || !bw_bytes(&bw, v->v.blob.data, blen)) {
                    corm_free(bw.buf);
                    return false;
                }
                break;
            }
            default: {
                const char* s = v->v.s ? v->v.s : "";
                size_t      slen_sz = strlen(s);
                if (slen_sz > UINT32_MAX) {
                    corm_free(bw.buf);
                    return false;
                }
                uint32_t slen = (uint32_t)slen_sz;
                if (!bw_u32(&bw, slen) || !bw_bytes(&bw, s, slen)) {
                    corm_free(bw.buf);
                    return false;
                }
                break;
            }
            }
        }
    }

    *out_buf = bw.buf;
    *out_len = bw.len;
    return true;
}

/* Deserialize and bounds-validate a binary cached result payload into a new `corm_result_t`. */
corm_err_t
corm_cache_result_decode(const uint8_t* data, size_t len, corm_result_t** out)
{
    if (!out || !data || len < 16 || memcmp(data, "CRMC", 4) != 0) {
        return CORM_ERR_BOUNDS;
    }
    byte_reader_t br = {.buf = data, .len = len, .pos = 4};
    uint32_t      ver = 0;
    uint32_t      cols = 0;
    uint32_t      rows = 0;
    if (!br_u32(&br, &ver) || ver != 1 || !br_u32(&br, &cols) || !br_u32(&br, &rows) ||
        cols > 4096 || rows > 1000000 || (cols == 0 && rows > 0)) {
        return CORM_ERR_BOUNDS;
    }

    size_t   avail = br.len - br.pos;
    uint64_t min_col_hdr = (uint64_t)cols * 8ULL;
    if (min_col_hdr > avail) {
        return CORM_ERR_BOUNDS;
    }
    size_t   cell_avail = avail - (size_t)min_col_hdr;
    uint64_t cells = (uint64_t)cols * (uint64_t)rows;
    if (cells > 1048576ULL || cells > (uint64_t)cell_avail) {
        return CORM_ERR_BOUNDS;
    }

    corm_result_t* res = corm_result_new((int)cols, (int)rows);
    if (!res) {
        return CORM_ERR_NOMEM;
    }

    for (uint32_t c = 0; c < cols; c++) {
        uint32_t clen = 0;
        uint32_t ctype = 0;
        if (!br_u32(&br, &clen) || clen > 1024 || (size_t)clen > br.len - br.pos) {
            corm_result_release(res);
            return CORM_ERR_BOUNDS;
        }
        res->column_names[c] = (char*)corm_malloc((size_t)clen + 1);
        if (!res->column_names[c]) {
            corm_result_release(res);
            return CORM_ERR_NOMEM;
        }
        memcpy(res->column_names[c], br.buf + br.pos, clen);
        res->column_names[c][clen] = '\0';
        br.pos += clen;
        if (!br_u32(&br, &ctype) || !is_valid_field_type(ctype)) {
            corm_result_release(res);
            return CORM_ERR_BOUNDS;
        }
        res->column_types[c] = (corm_field_type_t)ctype;
    }

    for (uint32_t r = 0; r < rows; r++) {
        for (uint32_t c = 0; c < cols; c++) {
            uint8_t is_null = 0;
            if (!br_u8(&br, &is_null)) {
                corm_result_release(res);
                return CORM_ERR_BOUNDS;
            }
            corm_value_t* v = &res->rows[r][c];
            v->type = res->column_types[c];
            if (is_null) {
                v->is_null = true;
                continue;
            }
            corm_err_t cerr = result_decode_cell(&br, v);
            if (cerr != CORM_OK) {
                corm_result_release(res);
                return cerr;
            }
        }
    }

    *out = res;
    return CORM_OK;
}

void
corm_sha256_bytes(const void* data, size_t len, uint8_t out[32])
{
    corm_sha256_ctx_t ctx;
    sha256_init(&ctx);
    if (data && len > 0) {
        sha256_update(&ctx, data, len);
    }
    sha256_final(&ctx, out);
}

bool
corm_cache_hash_query_sha256(const corm_t* db, const corm_query_t* q, char out_hex[65])
{
    corm_sha256_ctx_t ctx;
    sha256_init(&ctx);
    if (db) {
        sha256_update(&ctx, db->dsn_hash, sizeof(db->dsn_hash));
    }
    uint32_t bt = (db && db->backend) ? (uint32_t)db->backend->type : 0xFFFFFFFFu;
    sha256_update(&ctx, &bt, sizeof(bt));
    sha256_str(&ctx, corm_query_effective_table(q));
    uint32_t op = (uint32_t)q->op;
    sha256_update(&ctx, &op, sizeof(op));
    uint8_t flags = (uint8_t)((q->distinct ? 1 : 0) | (q->unscoped ? 2 : 0));
    sha256_update(&ctx, &flags, 1);
    sha256_update(&ctx, &q->limit, sizeof(q->limit));
    sha256_update(&ctx, &q->offset, sizeof(q->offset));
    sha256_str(&ctx, q->select_cols.len > 0 ? q->select_cols.buf : "");
    sha256_str(&ctx, q->where.len > 0 ? q->where.buf : "");
    sha256_str(&ctx, q->order.len > 0 ? q->order.buf : "");
    sha256_str(&ctx, q->group.len > 0 ? q->group.buf : "");
    sha256_str(&ctx, q->having.len > 0 ? q->having.buf : "");
    sha256_str(&ctx, q->joins.len > 0 ? q->joins.buf : "");
    sha256_update(&ctx, &q->select_field_count, sizeof(q->select_field_count));
    for (int i = 0; i < q->select_field_count; i++) {
        sha256_str(&ctx, q->select_fields[i]);
    }
    sha256_update(&ctx, &q->order_count, sizeof(q->order_count));
    for (int i = 0; i < q->order_count; i++) {
        uint8_t desc = q->order_items[i].desc ? 1 : 0;
        sha256_str(&ctx, q->order_items[i].field);
        sha256_update(&ctx, &desc, 1);
    }
    if (!sha256_expr(&ctx, q->expr_where, 0)) {
        return false;
    }
    sha256_update(&ctx, &q->param_count, sizeof(q->param_count));
    for (int i = 0; i < q->param_count; i++) {
        sha256_value(&ctx, &q->params[i]);
    }
    /* CTEs are part of the cache key (they change the query semantics) */
    sha256_update(&ctx, &q->cte_count, sizeof(q->cte_count));
    for (int i = 0; i < q->cte_count; i++) {
        sha256_str(&ctx, q->ctes[i].name);
        sha256_str(&ctx, q->ctes[i].sql);
        uint8_t rec = q->ctes[i].recursive ? 1 : 0;
        sha256_update(&ctx, &rec, 1);
        sha256_update(&ctx, &q->ctes[i].param_count, sizeof(q->ctes[i].param_count));
        for (int j = 0; j < q->ctes[i].param_count; j++) {
            sha256_value(&ctx, &q->ctes[i].params[j]);
        }
    }
    /* Lock mode must be part of the key (locked reads must never share cache) */
    uint32_t lm = (uint32_t)q->lock_mode;
    sha256_update(&ctx, &lm, sizeof(lm));
    /* Table override must be part of the key */
    sha256_str(&ctx, q->table_override[0] ? q->table_override : "");

    uint8_t digest[32];
    sha256_final(&ctx, digest);
    for (int i = 0; i < 32; i++) {
        out_hex[i * 2] = k_hex_digits[(digest[i] >> 4) & 0xF];
        out_hex[i * 2 + 1] = k_hex_digits[digest[i] & 0xF];
    }
    out_hex[64] = '\0';
    return true;
}

/* SHA-256 of a (possibly unbounded) table name, as 64 lowercase hex chars.
 * NULL and empty names both hash the empty string; the function cannot fail. */
void
corm_cache_hash_table_sha256(const char* table, char out_hex[65])
{
    uint8_t digest[32];
    corm_sha256_bytes(table ? table : "", table ? strlen(table) : 0, digest);
    for (int i = 0; i < 32; i++) {
        out_hex[i * 2] = k_hex_digits[(digest[i] >> 4) & 0xF];
        out_hex[i * 2 + 1] = k_hex_digits[digest[i] & 0xF];
    }
    out_hex[64] = '\0';
}
