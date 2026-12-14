#include "../src/cache/cache_internal.h"
#include "../src/internal/corm_internal.h"
#include "corm/corm.h"
#include "corm/expr.h"
#include "corm/future.h"
#include <assert.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
test_sec03_mysql_escape_ident(void)
{
    printf("  TEST: [SEC-03] MySQL backtick identifier escape ... ");
    char out[32];
    assert(corm_mysql_escape_ident("users", out, sizeof(out)) == CORM_OK);
    assert(strcmp(out, "users") == 0);

    assert(corm_mysql_escape_ident("a`b``c", out, sizeof(out)) == CORM_OK);
    assert(strcmp(out, "a``b````c") == 0);

    char small[4];
    assert(corm_mysql_escape_ident("a`b", small, sizeof(small)) == CORM_ERR_BOUNDS);
    assert(corm_mysql_escape_ident("", out, sizeof(out)) == CORM_ERR_BOUNDS);
    assert(corm_mysql_escape_ident(NULL, out, sizeof(out)) == CORM_ERR_NULL);
    printf("PASS\n");
}

static void
test_sec04_redis_tls_flag(void)
{
    printf("  TEST: [SEC-04] Redis rediss:// TLS scheme detection ... ");
    corm_redis_dsn_t d = {0};
    assert(corm_redis_parse_dsn("redis://127.0.0.1:6379/1", &d) == CORM_OK);
    assert(!d.use_tls);
    assert(strcmp(d.host, "127.0.0.1") == 0);
    assert(d.port == 6379);
    assert(d.db_index == 1);

    memset(&d, 0, sizeof(d));
    assert(corm_redis_parse_dsn("rediss://user:secret@cache.internal:6380/2", &d) == CORM_OK);
    assert(d.use_tls);
    assert(strcmp(d.user, "user") == 0);
    assert(strcmp(d.pass, "secret") == 0);
    assert(strcmp(d.host, "cache.internal") == 0);
    assert(d.port == 6380);
    assert(d.db_index == 2);

    /* Without hiredis or without TLS support, rediss:// must never downgrade
   * silently */
    corm_cache_t* c = NULL;
    corm_err_t    rerr = corm_cache_redis_open("rediss://127.0.0.1:6379", &c);
    assert(rerr == CORM_ERR_UNSUPPORTED || rerr == CORM_ERR_NOBACKEND);
    assert(c == NULL);
    printf("PASS\n");
}

static void
test_sec05_pg_dsn_sslmode(void)
{
    printf("  TEST: [SEC-05] PostgreSQL DSN query params & sslmode parsing ... ");
    char conninfo[1024];
    char err_buf[256];
    assert(corm_pg_build_conninfo("u:p'\\1@pg.local:5433/mydb?sslmode=require&connect_timeout=5",
                                  conninfo,
                                  sizeof(conninfo),
                                  err_buf,
                                  sizeof(err_buf)) == CORM_OK);
    assert(strstr(conninfo, "dbname='mydb'") != NULL);
    assert(strstr(conninfo, "sslmode='require'") != NULL);
    assert(strstr(conninfo, "connect_timeout='5'") != NULL);
    assert(strstr(conninfo, "password='p\\'\\\\1'") != NULL);
    assert(strstr(conninfo, "dbname='mydb?") == NULL);

    /* Unallowlisted or malformed query params must fail closed */
    assert(
        corm_pg_build_conninfo(
            "u:p@pg.local/db?evil_opt=1", conninfo, sizeof(conninfo), err_buf, sizeof(err_buf)) ==
        CORM_ERR_TYPE);
    assert(corm_pg_build_conninfo(
               "u:p@pg.local/db?sslmode=", conninfo, sizeof(conninfo), err_buf, sizeof(err_buf)) ==
           CORM_ERR_TYPE);
    printf("PASS\n");
}

typedef struct {
    const uint8_t* payload;
    size_t         len;
} mock_payload_cache_t;

static corm_err_t
mock_cache_get_payload(void* impl, const char* key, void** out_data, size_t* out_len)
{
    if (strstr(key, ":ver:") != NULL) {
        char* v = corm_strdup("1");
        *out_data = v;
        *out_len = 1;
        return CORM_OK;
    }
    mock_payload_cache_t* m = (mock_payload_cache_t*)impl;
    void*                 cp = corm_malloc(m->len > 0 ? m->len : 1);
    memcpy(cp, m->payload, m->len);
    *out_data = cp;
    *out_len = m->len;
    return CORM_OK;
}

static corm_err_t
mock_cache_set_noop(void* impl, const char* key, const void* data, size_t len, int64_t ttl_ms)
{
    (void)impl;
    (void)key;
    (void)data;
    (void)len;
    (void)ttl_ms;
    return CORM_OK;
}

static const corm_cache_ops_t g_mock_payload_ops = {
    .struct_size = sizeof(corm_cache_ops_t),
    .abi_version = CORM_ABI_VERSION,
    .get = mock_cache_get_payload,
    .set = mock_cache_set_noop,
};

static void
test_sec06_cache_decode_oom_dos(void)
{
    printf("  TEST: [SEC-06] cache result_decode OOM DoS rejection ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    static corm_field_t f[] = {
        {.name = "id",
         .type = CORM_INT,
         .offset = 0,
         .size = sizeof(int),
         .flags = CORM_FLAG_PRIMARY},
    };
    static corm_model_t m = {
        .table_name = "sec06_tbl",
        .struct_size = sizeof(int),
        .fields = f,
        .field_count = 1,
        .primary_key = &f[0],
    };

    /* 16-byte crafted header: magic="CRMC", ver=1, cols=4096, rows=1000000 */
    const uint8_t dos_hdr[16] = {
        'C', 'R', 'M', 'C', 1, 0, 0, 0, 0x00, 0x10, 0x00, 0x00, 0x40, 0x42, 0x0F, 0x00};
    mock_payload_cache_t impl = {.payload = dos_hdr, .len = sizeof(dos_hdr)};
    corm_cache_t         mc = {.name = "mock", .ops = &g_mock_payload_ops, .impl = &impl};
    corm_cache_config_t  cfg = {.struct_size = sizeof(corm_cache_config_t),
                                .default_ttl_ms = 60000,
                                .key_prefix = "sec06",
                                .fail_open = false};
    assert(corm_attach_cache(db, &mc, &cfg) == CORM_OK);

    corm_query_t*  q = corm_query_new(db, &m);
    corm_result_t* res = NULL;
    assert(corm_find(q, &res) == CORM_ERR_BOUNDS);
    assert(res == NULL);

    /* Crafted header claiming cols=1, rows=100 with only 16 bytes */
    const uint8_t small_trunc[16] = {
        'C', 'R', 'M', 'C', 1, 0, 0, 0, 0x01, 0x00, 0x00, 0x00, 0x64, 0x00, 0x00, 0x00};
    impl.payload = small_trunc;
    impl.len = sizeof(small_trunc);
    assert(corm_find(q, &res) == CORM_ERR_BOUNDS);
    assert(res == NULL);

    corm_query_free(q);
    corm_detach_cache(db);
    corm_close(db);
    printf("PASS\n");
}

static void
test_sec07_type_confusion_guards(void)
{
    printf("  TEST: [SEC-07] result & model type confusion guards ... ");
    /* 1. Crafted cache blob with invalid column_type enum (0x99) must be rejected
   */
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    static corm_field_t f[] = {
        {.name = "id",
         .type = CORM_INT,
         .offset = 0,
         .size = sizeof(int),
         .flags = CORM_FLAG_PRIMARY},
    };
    static corm_model_t m = {
        .table_name = "sec07_tbl",
        .struct_size = sizeof(int),
        .fields = f,
        .field_count = 1,
        .primary_key = &f[0],
    };
    const uint8_t bad_type_payload[27] = {
        'C',  'R', 'M', 'C', /* magic */
        1,    0,   0,   0,   /* ver */
        1,    0,   0,   0,   /* cols = 1 */
        1,    0,   0,   0,   /* rows = 1 */
        2,    0,   0,   0,   /* clen = 2 */
        'i',  'd',           /* col name */
        0x99, 0,   0,   0,   /* invalid ctype */
        1                    /* is_null = 1 */
    };
    mock_payload_cache_t impl = {.payload = bad_type_payload, .len = sizeof(bad_type_payload)};
    corm_cache_t         mc = {.name = "mock", .ops = &g_mock_payload_ops, .impl = &impl};
    corm_cache_config_t  cfg = {.struct_size = sizeof(corm_cache_config_t),
                                .default_ttl_ms = 60000,
                                .key_prefix = "sec07",
                                .fail_open = false};
    assert(corm_attach_cache(db, &mc, &cfg) == CORM_OK);

    corm_query_t*  q = corm_query_new(db, &m);
    corm_result_t* r = NULL;
    assert(corm_find(q, &r) == CORM_ERR_BOUNDS);
    assert(r == NULL);
    corm_query_free(q);
    corm_detach_cache(db);
    corm_close(db);

    /* 2. Reading numeric cell as string and assigning numeric value to
   * STRING/TEXT field must never dereference an integer as char* */
    corm_result_t* res = corm_result_new(1, 1);
    res->rows[0][0].type = CORM_INT64;
    res->rows[0][0].is_null = false;
    res->rows[0][0].v.i = 0x123456789LL;
    assert(corm_result_string(res, 0, 0) == NULL);

    typedef struct {
        char  buf[16];
        char* text;
    } sec07_rec_t;
    sec07_rec_t  rec = {.buf = "orig", .text = NULL};
    corm_field_t sf = {
        .name = "buf", .type = CORM_STRING, .offset = offsetof(sec07_rec_t, buf), .size = 16};
    corm_field_t tf = {.name = "text",
                       .type = CORM_TEXT,
                       .offset = offsetof(sec07_rec_t, text),
                       .size = sizeof(char*)};
    corm_field_set_value(&rec, &sf, &res->rows[0][0]);
    corm_field_set_value(&rec, &tf, &res->rows[0][0]);
    assert(rec.buf[0] == '\0');
    assert(rec.text == NULL);
    corm_result_release(res);
    printf("PASS\n");
}

static void
test_sec10_strbuf_overflow(void)
{
    printf("  TEST: [SEC-10] corm_strbuf_grow overflow & NULL guard ... ");
    corm_strbuf_t sb;
    corm_strbuf_init(&sb);
    assert(corm_strbuf_append(&sb, "hi") == CORM_OK);
    assert(corm_strbuf_append(&sb, NULL) == CORM_ERR_NULL);
    assert(corm_strbuf_grow(&sb, SIZE_MAX) == CORM_ERR_NOMEM);
    assert(corm_strbuf_grow(&sb, SIZE_MAX - 1) == CORM_ERR_NOMEM);
    assert(corm_strbuf_grow(&sb, SIZE_MAX - 2) == CORM_ERR_NOMEM);
    corm_strbuf_free(&sb);
    printf("PASS\n");
}

static void
test_sec11_quoted_ident_escaping(void)
{
    printf("  TEST: [SEC-11] SQL identifier quote doubling ... ");
    corm_strbuf_t sb;
    corm_strbuf_init(&sb);

    corm_append_quoted_ident(&sb, CORM_BACKEND_SQLITE, "a\"b");
    assert(strcmp(corm_strbuf_cstr(&sb), "\"a\"\"b\"") == 0);

    corm_strbuf_clear(&sb);
    corm_append_quoted_ident(&sb, CORM_BACKEND_POSTGRES, "x\"\"y");
    assert(strcmp(corm_strbuf_cstr(&sb), "\"x\"\"\"\"y\"") == 0);

    corm_strbuf_clear(&sb);
    corm_append_quoted_ident(&sb, CORM_BACKEND_MYSQL, "col`1");
    assert(strcmp(corm_strbuf_cstr(&sb), "`col``1`") == 0);

    corm_strbuf_free(&sb);
    printf("PASS\n");
}

static void
test_sec12_identifier_validation(void)
{
    printf("  TEST: [SEC-12] strict identifier validation ... ");
    assert(corm_is_simple_identifier("users"));
    assert(corm_is_simple_identifier("_col1"));
    assert(!corm_is_simple_identifier("users.id"));
    assert(!corm_is_simple_identifier("1*1"));
    assert(!corm_is_simple_identifier("*"));
    assert(!corm_is_simple_identifier("$ne"));
    assert(!corm_is_simple_identifier("123col"));
    assert(!corm_is_simple_identifier("a..b"));

    assert(corm_is_valid_identifier("users"));
    assert(corm_is_valid_identifier("users.id"));
    assert(!corm_is_valid_identifier("*"));
    assert(!corm_is_valid_identifier("1*1"));
    assert(!corm_is_valid_identifier("a..b"));
    assert(!corm_is_valid_identifier(".a"));
    assert(!corm_is_valid_identifier("a."));
    assert(!corm_is_valid_identifier("a.b.c"));
    assert(!corm_is_valid_identifier("a.1b"));
    assert(!corm_is_valid_identifier("$where"));
    assert(corm_expr_column("1*1") == NULL);
    assert(corm_expr_column("$ne") == NULL);
    printf("PASS\n");
}

static void
test_sec13_sqlite_pragma_table_info(void)
{
    printf("  TEST: [SEC-13] SQLite PRAGMA table_info quoted %%w ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_exec(db, "CREATE TABLE \"weird\"\"tbl\" (id INTEGER PRIMARY KEY, val TEXT)") ==
           CORM_OK);

    corm_column_info_t* cols = NULL;
    int                 cnt = 0;
    assert(db->backend->describe_table(db, "weird\"tbl", &cols, &cnt) == CORM_OK);
    assert(cnt == 2);
    corm_column_info_free(cols, cnt);

    cols = NULL;
    cnt = 0;
    assert(db->backend->describe_table(db, "foo); DROP TABLE \"weird\"\"tbl\";--", &cols, &cnt) ==
           CORM_OK);
    assert(cnt == 0);
    corm_column_info_free(cols, cnt);

    corm_close(db);
    printf("PASS\n");
}

static void
test_sec14_mongo_like_redos(void)
{
    printf("  TEST: [SEC-14] MongoDB LIKE regex wildcard collapsing & bounds ... ");
    corm_strbuf_t re;
    corm_strbuf_init(&re);
    assert(corm_mongo_like_to_regex("a%%%b.c_d", &re) == CORM_OK);
    assert(strcmp(corm_strbuf_cstr(&re), "^a.*b\\.c.d$") == 0);
    corm_strbuf_free(&re);

    corm_strbuf_init(&re);
    assert(corm_mongo_like_to_regex("a%b%c%d%e%f%g%h%i%j%k%l%m%n%o%p%q%r", &re) == CORM_ERR_BOUNDS);
    corm_strbuf_free(&re);

    char long_pat[600];
    memset(long_pat, 'x', sizeof(long_pat) - 1);
    long_pat[sizeof(long_pat) - 1] = '\0';
    corm_strbuf_init(&re);
    assert(corm_mongo_like_to_regex(long_pat, &re) == CORM_ERR_BOUNDS);
    corm_strbuf_free(&re);
    printf("PASS\n");
}

typedef struct {
    char last_key[320];
} mock_keycap_cache_t;

static corm_err_t
mock_keycap_get(void* impl, const char* key, void** out_data, size_t* out_len)
{
    (void)impl;
    (void)key;
    *out_data = NULL;
    *out_len = 0;
    return CORM_ERR_NOTFOUND;
}

static corm_err_t
mock_keycap_set(void* impl, const char* key, const void* data, size_t len, int64_t ttl_ms)
{
    (void)data;
    (void)len;
    (void)ttl_ms;
    mock_keycap_cache_t* m = (mock_keycap_cache_t*)impl;
    snprintf(m->last_key, sizeof(m->last_key), "%s", key);
    return CORM_OK;
}

static corm_err_t
mock_keycap_incr(void* impl, const char* key, int64_t* out_val)
{
    (void)impl;
    (void)key;
    if (out_val) {
        *out_val = 1;
    }
    return CORM_OK;
}

static const corm_cache_ops_t g_mock_keycap_ops = {
    .struct_size = sizeof(corm_cache_ops_t),
    .abi_version = CORM_ABI_VERSION,
    .get = mock_keycap_get,
    .set = mock_keycap_set,
    .incr = mock_keycap_incr,
};

static void
test_sec15_sha256_cache_key_and_bounds(void)
{
    printf("  TEST: [SEC-15] SHA-256 cache key (64 hex) & truncation rejection "
           "... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_exec(db, "CREATE TABLE sec15_tbl (id INTEGER PRIMARY KEY)") == CORM_OK);

    static corm_field_t f[] = {
        {.name = "id",
         .type = CORM_INT,
         .offset = 0,
         .size = sizeof(int),
         .flags = CORM_FLAG_PRIMARY},
    };
    static corm_model_t m = {
        .table_name = "sec15_tbl",
        .struct_size = sizeof(int),
        .fields = f,
        .field_count = 1,
        .primary_key = &f[0],
    };

    mock_keycap_cache_t cap = {0};
    corm_cache_t        mc = {.name = "keycap", .ops = &g_mock_keycap_ops, .impl = &cap};
    corm_cache_config_t cfg = {.struct_size = sizeof(corm_cache_config_t),
                               .default_ttl_ms = 60000,
                               .key_prefix = "sec15",
                               .fail_open = false};
    assert(corm_attach_cache(db, &mc, &cfg) == CORM_OK);

    corm_query_t*  q = corm_query_new(db, &m);
    corm_result_t* r = NULL;
    assert(corm_find(q, &r) == CORM_OK);
    corm_result_release(r);
    corm_query_free(q);

    /* Expected format: sec15:q:<64-hex table sha256>:v0:<64-char query sha256> */
    const char* last_colon = strrchr(cap.last_key, ':');
    assert(last_colon != NULL);
    assert(strlen(last_colon + 1) == 64);

    /* Overlong table names now invalidate fine: cache keys carry the SHA-256
     * of the table name, so the key stays fixed-length regardless of name length */
    char long_tbl[300];
    memset(long_tbl, 't', sizeof(long_tbl) - 1);
    long_tbl[sizeof(long_tbl) - 1] = '\0';
    assert(corm_cache_invalidate_table(db, long_tbl) == CORM_OK);

    corm_detach_cache(db);
    corm_close(db);
    printf("PASS\n");
}

static bool g_fail_next_malloc = false;

static void*
sec19_malloc(size_t sz)
{
    if (g_fail_next_malloc) {
        g_fail_next_malloc = false;
        return NULL;
    }
    return malloc(sz);
}

static void
test_sec19_blob_oom_no_invalid_free(void)
{
    printf("  TEST: [SEC-19] BLOB deep_copy OOM clears caller pointer ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    corm_query_t* q = corm_query_new(db, NULL);
    /* Pre-grow params array before inducing OOM on the BLOB payload copy */
    assert(corm_query_bind(q, (corm_value_t){.type = CORM_INT, .v.i = 1}) != NULL);

    uint8_t stack_buf[16] = {1, 2, 3, 4};
    corm_set_allocator(sec19_malloc, NULL, NULL, NULL);
    g_fail_next_malloc = true;
    corm_query_bind(q,
                    (corm_value_t){
                        .type = CORM_BLOB, .v.blob = {stack_buf, sizeof(stack_buf)}
    });
    corm_set_allocator(NULL, NULL, NULL, NULL);

    assert(q->param_count == 1);
    assert(q->build_err == CORM_ERR_NOMEM);

    corm_result_t* r = NULL;
    assert(corm_find(q, &r) == CORM_ERR_NOMEM);
    assert(r == NULL);

    corm_query_free(q);
    corm_close(db);
    printf("PASS\n");
}

#define SEC21_MAGIC 0x5EC21A110CULL
static int g_sec21_live = 0;
static int g_sec21_bad_free = 0;

typedef struct {
    uint64_t magic;
    size_t   pad;
} sec21_hdr_t;

static void*
sec21_malloc(size_t sz)
{
    sec21_hdr_t* h = (sec21_hdr_t*)malloc(sizeof(sec21_hdr_t) + (sz ? sz : 1));
    if (!h) {
        return NULL;
    }
    h->magic = SEC21_MAGIC;
    h->pad = sz;
    g_sec21_live++;
    return (void*)(h + 1);
}

static char*
sec21_strdup(const char* s)
{
    if (!s) {
        return NULL;
    }
    size_t len = strlen(s);
    char*  p = (char*)sec21_malloc(len + 1);
    if (p) {
        memcpy(p, s, len + 1);
    }
    return p;
}

static void*
sec21_realloc(void* ptr, size_t sz)
{
    if (!ptr) {
        return sec21_malloc(sz);
    }
    sec21_hdr_t* h = ((sec21_hdr_t*)ptr) - 1;
    if (h->magic != SEC21_MAGIC) {
        g_sec21_bad_free++;
        return NULL;
    }
    sec21_hdr_t* nh = (sec21_hdr_t*)realloc(h, sizeof(sec21_hdr_t) + (sz ? sz : 1));
    if (!nh) {
        return NULL;
    }
    nh->pad = sz;
    return (void*)(nh + 1);
}

static void
sec21_free(void* ptr)
{
    if (!ptr) {
        return;
    }
    sec21_hdr_t* h = ((sec21_hdr_t*)ptr) - 1;
    if (h->magic != SEC21_MAGIC) {
        g_sec21_bad_free++;
        return;
    }
    h->magic = 0;
    g_sec21_live--;
    free(h);
}

static void
test_sec21_describe_allocator_consistency(void)
{
    printf("  TEST: [SEC-21] describe_table/indexes allocator consistency ... ");
    g_sec21_live = 0;
    g_sec21_bad_free = 0;
    corm_set_allocator(sec21_malloc, sec21_realloc, sec21_free, sec21_strdup);

    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_exec(db, "CREATE TABLE t21 (id INTEGER PRIMARY KEY, name TEXT DEFAULT 'x')") ==
           CORM_OK);
    assert(corm_exec(db, "CREATE INDEX idx_t21_name ON t21(name)") == CORM_OK);

    corm_column_info_t* cols = NULL;
    int                 col_count = 0;
    assert(db->backend->describe_table(db, "t21", &cols, &col_count) == CORM_OK);
    assert(col_count == 2);
    corm_column_info_free(cols, col_count);

    corm_index_info_t* idxs = NULL;
    int                idx_count = 0;
    assert(db->backend->describe_indexes(db, "t21", &idxs, &idx_count) == CORM_OK);
    assert(idx_count == 1);
    corm_index_info_free(idxs, idx_count);

    corm_close(db);
    corm_set_allocator(NULL, NULL, NULL, NULL);
    assert(g_sec21_bad_free == 0);
    assert(g_sec21_live == 0);
    printf("PASS\n");
}

static void
test_sec22_dsn_at_password_and_scrub(void)
{
    printf("  TEST: [SEC-22] DSN @-in-password and credential scrubbing ... ");
    corm_redis_dsn_t rdsn;
    assert(corm_redis_parse_dsn("redis://user:p@ss@w0rd@127.0.0.1:6380/2", &rdsn) == CORM_OK);
    assert(strcmp(rdsn.user, "user") == 0);
    assert(strcmp(rdsn.pass, "p@ss@w0rd") == 0);
    assert(strcmp(rdsn.host, "127.0.0.1") == 0);
    assert(rdsn.port == 6380);
    assert(rdsn.db_index == 2);

    assert(corm_redis_parse_dsn("redis://:only@pass@redis.local:6379/1", &rdsn) == CORM_OK);
    assert(rdsn.user[0] == '\0');
    assert(strcmp(rdsn.pass, "only@pass") == 0);
    assert(strcmp(rdsn.host, "redis.local") == 0);

    char conninfo[1024];
    char err_buf[256];
    assert(corm_pg_build_conninfo("u:p@ss@w0rd@db.host:5433/appdb?sslmode=require",
                                  conninfo,
                                  sizeof(conninfo),
                                  err_buf,
                                  sizeof(err_buf)) == CORM_OK);
    assert(strstr(conninfo, "host='db.host'") != NULL);
    assert(strstr(conninfo, "user='u'") != NULL);
    assert(strstr(conninfo, "password='p@ss@w0rd'") != NULL);
    assert(strstr(conninfo, "dbname='appdb'") != NULL);

    /* Ensure '@' in dbname after '/' is not treated as userinfo */
    assert(corm_pg_build_conninfo(
               "db.host:5432/app@db", conninfo, sizeof(conninfo), err_buf, sizeof(err_buf)) ==
           CORM_OK);
    assert(strstr(conninfo, "host='db.host'") != NULL);
    assert(strstr(conninfo, "dbname='app@db'") != NULL);

    char secret[32] = "super_secret_password";
    corm_secure_zero(secret, sizeof(secret));
    for (size_t i = 0; i < sizeof(secret); i++) {
        assert(secret[i] == 0);
    }
    printf("PASS\n");
}

static void
test_sec24_expr_max_depth(void)
{
    printf("  TEST: [SEC-24] AST recursion depth limit and iterative free ... ");
    corm_expr_t* e = corm_expr_eq(corm_expr_column("id"), corm_expr_int(1));
    for (int i = 0; i < 80; i++) {
        e = corm_expr_not(e);
    }
    assert(corm_expr_clone(e) == NULL);

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    int pi = 0;
    assert(corm_expr_render(e, &sql, CORM_BACKEND_SQLITE, &pi) == CORM_ERR_BOUNDS);
    corm_strbuf_free(&sql);

    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_exec(db, "CREATE TABLE t24 (id INTEGER PRIMARY KEY)") == CORM_OK);
    corm_cache_t* cache = NULL;
    assert(corm_cache_memory_open(&cache) == CORM_OK);
    corm_cache_config_t cfg = CORM_CACHE_DEFAULT_CONFIG;
    cfg.fail_open = false;
    assert(corm_attach_cache(db, cache, &cfg) == CORM_OK);

    static corm_field_t f24[] = {
        {.name = "id",
         .type = CORM_INT,
         .offset = 0,
         .size = sizeof(int),
         .flags = CORM_FLAG_PRIMARY}
    };
    static corm_model_t m24 = {
        .table_name = "t24", .struct_size = sizeof(int), .fields = f24, .field_count = 1};
    corm_query_t* q = corm_query_new(db, &m24);
    corm_query_op(q, CORM_OP_SELECT);
    corm_query_where_expr(q, e);

    corm_result_t* r = NULL;
    assert(corm_find(q, &r) == CORM_ERR_BOUNDS);
    assert(r == NULL);

    /* corm_query_free iteratively frees the 81-deep expression */
    corm_query_free(q);
    corm_detach_cache(db);
    corm_cache_close(cache);
    corm_close(db);

    /* Verify iterative free works even for a 500-deep chain */
    corm_expr_t* deep500 = corm_expr_eq(corm_expr_column("id"), corm_expr_int(2));
    for (int i = 0; i < 500; i++) {
        deep500 = corm_expr_not(deep500);
    }
    corm_expr_free(deep500);
    printf("PASS\n");
}

static void
test_sec27_sqlite_bind_checks(void)
{
    printf("  TEST: [SEC-27] SQLite bind error checking and BLOB size_t overflow "
           "... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_exec(db, "CREATE TABLE t27 (id INTEGER PRIMARY KEY, b BLOB)") == CORM_OK);

    uint8_t      dummy = 0xAB;
    corm_value_t oversized_blob = {
        .type = CORM_BLOB, .v.blob = {&dummy, (size_t)INT_MAX + 1u}
    };
    assert(corm_exec_params(db, "INSERT INTO t27 (b) VALUES (?)", &oversized_blob, 1) ==
           CORM_ERR_BOUNDS);

    corm_result_t* res = NULL;
    assert(corm_raw_params(db, "SELECT * FROM t27 WHERE id = ?", &oversized_blob, 1, &res) ==
           CORM_ERR_BOUNDS);
    assert(res == NULL);

    /* Extra parameter is caught by the param-count check before binding, with
   * the same CORM_ERR_BOUNDS semantics as every other backend (was
   * SQLITE_RANGE -> CORM_ERR_BACKEND from the raw bind) */
    corm_value_t extra_params[2] = {
        {.type = CORM_INT, .v.i = 1},
        {.type = CORM_INT, .v.i = 2},
    };
    assert(corm_exec_params(db, "INSERT INTO t27 (id) VALUES (?)", extra_params, 2) ==
           CORM_ERR_BOUNDS);

    corm_close(db);
    printf("PASS\n");
}

static void
test_sec28_nonfinite_float_rejection(void)
{
    printf("  TEST: [SEC-28] reject non-finite NaN/Inf floats in SQL expr "
           "rendering ... ");
    double bad_vals[3] = {(double)NAN, (double)INFINITY, -(double)INFINITY};
    for (int i = 0; i < 3; i++) {
        corm_expr_t*  e = corm_expr_eq(corm_expr_column("score"), corm_expr_double(bad_vals[i]));
        corm_strbuf_t sql;
        corm_strbuf_init(&sql);
        int pi = 0;
        assert(corm_expr_render(e, &sql, CORM_BACKEND_SQLITE, &pi) == CORM_ERR_TYPE);
        corm_strbuf_free(&sql);
        corm_expr_free(e);
    }

    corm_value_t list_vals[2] = {
        {.type = CORM_DOUBLE, .v.f = 1.5        },
        {.type = CORM_FLOAT,  .v.f = (double)NAN},
    };
    corm_expr_t*  list_expr = corm_expr_in(corm_expr_column("score"), list_vals, 2);
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    int pi = 0;
    assert(corm_expr_render(list_expr, &sql, CORM_BACKEND_POSTGRES, &pi) == CORM_ERR_TYPE);
    corm_strbuf_free(&sql);
    corm_expr_free(list_expr);

    corm_expr_t* ok_expr = corm_expr_gt(corm_expr_column("score"), corm_expr_double(3.5));
    corm_strbuf_init(&sql);
    pi = 0;
    assert(corm_expr_render(ok_expr, &sql, CORM_BACKEND_SQLITE, &pi) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "3.5") != NULL);
    corm_strbuf_free(&sql);
    corm_expr_free(ok_expr);
    printf("PASS\n");
}

static void
test_sec29_placeholder_scanner(void)
{
    printf("  TEST: [SEC-29] placeholder scanner backslash escapes & SQL "
           "comments ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    static corm_field_t f29[] = {
        {.name = "id",
         .type = CORM_INT,
         .offset = 0,
         .size = sizeof(int),
         .flags = CORM_FLAG_PRIMARY},
        {.name = "name", .type = CORM_STRING, .offset = sizeof(int), .size = 32},
    };
    typedef struct {
        int  id;
        char name[32];
    } rec29_t;
    static corm_model_t m29 = {
        .table_name = "t29", .struct_size = sizeof(rec29_t), .fields = f29, .field_count = 2};

    /* 1. Line & block comments plus SQL '' quotes skip '?' safely on Postgres
   * ($1/$2) */
    corm_query_t* q = corm_query_new(db, &m29);
    corm_query_op(q, CORM_OP_SELECT);
    corm_query_where(q,
                     "-- ? ignored line comment\n/* ? ignored block ? */ name "
                     "= 'it''s ?' AND id = ?");
    corm_query_bind(q, (corm_value_t){.type = CORM_INT, .v.i = 7});

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_POSTGRES) == CORM_OK);
    const char* s = corm_strbuf_cstr(&sql);
    assert(strstr(s, "AND \"id\" = $1") != NULL || strstr(s, "AND id = $1") != NULL);
    assert(strstr(s, "-- ? ignored line comment") != NULL);
    assert(strstr(s, "/* ? ignored block ? */") != NULL);
    assert(strstr(s, "'it''s ?'") != NULL);
    corm_strbuf_free(&sql);
    corm_query_free(q);

    /* 2. Backslash inside single quotes: Postgres/SQLite closes on '\'', MySQL
   * escapes '\'' */
    q = corm_query_new(db, &m29);
    corm_query_op(q, CORM_OP_SELECT);
    corm_query_where(q, "name = 'a\\' AND id = ?");
    corm_strbuf_init(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_POSTGRES) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "AND id = $1") != NULL);
    corm_strbuf_free(&sql);
    corm_query_free(q);

    q = corm_query_new(db, &m29);
    corm_query_op(q, CORM_OP_UPDATE);
    corm_query_set_raw(q, "name = 'it\\'s ?' /* ? */");
    corm_query_where(q, "id = ?");
    corm_strbuf_init(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_MYSQL) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "'it\\'s ?'") != NULL);
    corm_strbuf_free(&sql);
    corm_query_free(q);

    /* 3. Unterminated comments with trailing '?' must not trigger OOB read or
   * match '?' */
    q = corm_query_new(db, &m29);
    corm_query_op(q, CORM_OP_SELECT);
    corm_query_where(q, "id = 1 -- unterminated ?");
    corm_strbuf_init(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_POSTGRES) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "$1") == NULL);
    corm_strbuf_free(&sql);

    corm_query_where(q, "id = 1 /* unterminated ?");
    corm_strbuf_init(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_POSTGRES) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "$1") == NULL);
    corm_strbuf_free(&sql);
    corm_query_free(q);

    corm_close(db);
    printf("PASS\n");
}

static void
test_sec30_result_decode_zero_cols(void)
{
    printf("  TEST: [SEC-30] cache result_decode cols=0 rows>0 multi-free & DoS "
           "rejection ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    static corm_field_t f30[] = {
        {.name = "id",
         .type = CORM_INT,
         .offset = 0,
         .size = sizeof(int),
         .flags = CORM_FLAG_PRIMARY},
    };
    static corm_model_t m30 = {
        .table_name = "sec30_tbl",
        .struct_size = sizeof(int),
        .fields = f30,
        .field_count = 1,
        .primary_key = &f30[0],
    };

    /* 1. Crafted 16B payload: magic="CRMC", ver=1, cols=0, rows=2 (previously
   * multi-free P) */
    const uint8_t        zc2[16] = {'C', 'R', 'M', 'C', 1, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0};
    mock_payload_cache_t impl = {.payload = zc2, .len = sizeof(zc2)};
    corm_cache_t         mc = {.name = "mock30", .ops = &g_mock_payload_ops, .impl = &impl};
    corm_cache_config_t  cfg = {.struct_size = sizeof(corm_cache_config_t),
                                .default_ttl_ms = 60000,
                                .key_prefix = "sec30",
                                .fail_open = false};
    assert(corm_attach_cache(db, &mc, &cfg) == CORM_OK);

    corm_query_t*  q = corm_query_new(db, &m30);
    corm_result_t* res = NULL;
    assert(corm_find(q, &res) == CORM_ERR_BOUNDS);
    assert(res == NULL);

    /* 2. Crafted 16B payload: magic="CRMC", ver=1, cols=0, rows=1000000
   * (amplification DoS) */
    const uint8_t zcbig[16] = {'C', 'R', 'M', 'C', 1, 0, 0, 0, 0, 0, 0, 0, 0x40, 0x42, 0x0F, 0};
    impl.payload = zcbig;
    impl.len = sizeof(zcbig);
    assert(corm_find(q, &res) == CORM_ERR_BOUNDS);
    assert(res == NULL);

    corm_query_free(q);
    corm_detach_cache(db);
    corm_close(db);

    /* 3. Direct corm_result_new(0, 5) + release under ASan */
    corm_result_t* r0 = corm_result_new(0, 5);
    assert(r0 != NULL);
    corm_result_release(r0);
    printf("PASS\n");
}

static void
test_sec31_preload_union_type_confusion(void)
{
    printf("  TEST: [SEC-31] preload union type confusion guard ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_exec(db, "CREATE TABLE sec31_parents (id INTEGER PRIMARY KEY)") == CORM_OK);
    assert(corm_exec(db, "CREATE TABLE sec31_children (id INTEGER PRIMARY KEY, pid TEXT)") ==
           CORM_OK);
    /* Parent id = 0x41414141 (invalid pointer if confused with TEXT) */
    assert(corm_exec(db, "INSERT INTO sec31_parents (id) VALUES (1094795585)") == CORM_OK);

    typedef struct {
        int64_t id;
    } p31_t;
    typedef struct {
        int   id;
        char* pid;
    } c31_t;

    static corm_field_t pf31[] = {
        {.name = "id",
         .type = CORM_INT64,
         .offset = 0,
         .size = sizeof(int64_t),
         .flags = CORM_FLAG_PRIMARY},
    };
    static corm_relation_t pr31[] = {
        {.name = "children",
         .type = CORM_REL_HAS_MANY,
         .target_table = "sec31_children",
         .foreign_key = "pid"},
    };
    static corm_model_t pm31 = {
        .table_name = "sec31_parents",
        .struct_size = sizeof(p31_t),
        .fields = pf31,
        .field_count = 1,
        .primary_key = &pf31[0],
        .relations = pr31,
        .relation_count = 1,
    };

    static corm_field_t cf31[] = {
        {.name = "id",
         .type = CORM_INT,
         .offset = 0,
         .size = sizeof(int),
         .flags = CORM_FLAG_PRIMARY                                                             },
        {.name = "pid", .type = CORM_TEXT, .offset = offsetof(c31_t, pid), .size = sizeof(char*)},
    };
    static corm_model_t cm31 = {
        .table_name = "sec31_children",
        .struct_size = sizeof(c31_t),
        .fields = cf31,
        .field_count = 2,
        .primary_key = &cf31[0],
    };
    assert(corm_register_model(db, &pm31) == CORM_OK);
    assert(corm_register_model(db, &cm31) == CORM_OK);

    corm_query_t* q = corm_query_new(db, &pm31);
    corm_query_preload(q, "children");
    corm_result_t* res = NULL;
    assert(corm_find(q, &res) == CORM_ERR_TYPE);
    assert(res == NULL);
    corm_query_free(q);

    /* Reverse: TEXT parent key into INT64 target column must fail with
   * CORM_ERR_TYPE */
    assert(corm_exec(db, "CREATE TABLE sec31_str_parents (id TEXT PRIMARY KEY)") == CORM_OK);
    assert(corm_exec(db,
                     "CREATE TABLE sec31_int_children (id INTEGER PRIMARY "
                     "KEY, pid INTEGER)") == CORM_OK);
    assert(corm_exec(db, "INSERT INTO sec31_str_parents (id) VALUES ('not_an_int')") == CORM_OK);

    typedef struct {
        char* id;
    } sp31_t;
    typedef struct {
        int     id;
        int64_t pid;
    } ic31_t;
    static corm_field_t spf31[] = {
        {.name = "id",
         .type = CORM_TEXT,
         .offset = 0,
         .size = sizeof(char*),
         .flags = CORM_FLAG_PRIMARY},
    };
    static corm_relation_t spr31[] = {
        {.name = "int_children",
         .type = CORM_REL_HAS_MANY,
         .target_table = "sec31_int_children",
         .foreign_key = "pid"},
    };
    static corm_model_t spm31 = {
        .table_name = "sec31_str_parents",
        .struct_size = sizeof(sp31_t),
        .fields = spf31,
        .field_count = 1,
        .primary_key = &spf31[0],
        .relations = spr31,
        .relation_count = 1,
    };
    static corm_field_t icf31[] = {
        {.name = "id",
         .type = CORM_INT,
         .offset = 0,
         .size = sizeof(int),
         .flags = CORM_FLAG_PRIMARY},
        {.name = "pid",
         .type = CORM_INT64,
         .offset = offsetof(ic31_t, pid),
         .size = sizeof(int64_t)   },
    };
    static corm_model_t icm31 = {
        .table_name = "sec31_int_children",
        .struct_size = sizeof(ic31_t),
        .fields = icf31,
        .field_count = 2,
        .primary_key = &icf31[0],
    };
    assert(corm_register_model(db, &spm31) == CORM_OK);
    assert(corm_register_model(db, &icm31) == CORM_OK);

    q = corm_query_new(db, &spm31);
    corm_query_preload(q, "int_children");
    assert(corm_find(q, &res) == CORM_ERR_TYPE);
    assert(res == NULL);
    corm_query_free(q);

    corm_close(db);
    printf("PASS\n");
}

static void
test_sec33_find_all_bounds(void)
{
    printf("  TEST: [SEC-33] corm_find_all mandatory buffer capacity bound ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_exec(db, "CREATE TABLE sec33_items (id INTEGER PRIMARY KEY, val INTEGER)") ==
           CORM_OK);
    for (int i = 1; i <= 6; i++) {
        char sql[64];
        snprintf(sql, sizeof(sql), "INSERT INTO sec33_items (id, val) VALUES (%d, %d)", i, i * 10);
        assert(corm_exec(db, sql) == CORM_OK);
    }

    typedef struct {
        int id;
        int val;
    } item33_t;
    static corm_field_t f33[] = {
        {.name = "id",
         .type = CORM_INT,
         .offset = 0,
         .size = sizeof(int),
         .flags = CORM_FLAG_PRIMARY                                                             },
        {.name = "val", .type = CORM_INT, .offset = offsetof(item33_t, val), .size = sizeof(int)},
    };
    static corm_model_t m33 = {
        .table_name = "sec33_items",
        .struct_size = sizeof(item33_t),
        .fields = f33,
        .field_count = 2,
        .primary_key = &f33[0],
    };

    item33_t buf[2];
    memset(buf, 0xAA, sizeof(buf));
    int zero = 0;
    int neg = -3;

    /* NULL count or <= 0 capacity with non-NULL records must fail closed */
    assert(corm_find_all(db, &m33, NULL, buf, NULL) == CORM_ERR_BOUNDS);
    assert(corm_find_all(db, &m33, NULL, buf, &zero) == CORM_ERR_BOUNDS);
    assert(corm_find_all(db, &m33, NULL, buf, &neg) == CORM_ERR_BOUNDS);
    assert((unsigned char)buf[0].id == 0xAA);

    /* Count-only mode (records == NULL) still returns total count */
    int total = 0;
    assert(corm_find_all(db, &m33, NULL, NULL, &total) == CORM_OK);
    assert(total == 6);

    /* Valid bounded copy writes at most cap items */
    int cap = 2;
    assert(corm_find_all(db, &m33, NULL, buf, &cap) == CORM_OK);
    assert(cap == 2);
    assert(buf[0].val == 10 && buf[1].val == 20);

    corm_close(db);
    printf("PASS\n");
}

static void
test_sec34_mysql_param_count_mismatch(void)
{
    printf("  TEST: [SEC-34] MySQL prepared stmt param count mismatch check ... ");
    assert(corm_mysql_check_param_count(2, 2) == CORM_OK);
    assert(corm_mysql_check_param_count(0, 0) == CORM_OK);
    assert(corm_mysql_check_param_count(2, 1) == CORM_ERR_BOUNDS);
    assert(corm_mysql_check_param_count(2, 3) == CORM_ERR_BOUNDS);
    assert(corm_mysql_check_param_count(1, 0) == CORM_ERR_BOUNDS);
    assert(corm_mysql_check_param_count(1, -1) == CORM_ERR_BOUNDS);
    printf("PASS\n");
}

static void
test_sec35_datetime_to_iso_bounds(void)
{
    printf("  TEST: [SEC-35] corm_datetime_to_iso & backend bind bounds checks "
           "... ");
    char buf24[24];
    memset(buf24, 0x5A, sizeof(buf24));

    /* INT64_MAX / INT64_MIN overflow gmtime_r -> must return NULL & NUL-terminate
   * buf */
    assert(corm_datetime_to_iso(INT64_MAX, buf24, sizeof(buf24)) == NULL);
    assert(buf24[0] == '\0');
    memset(buf24, 0x5A, sizeof(buf24));
    assert(corm_datetime_to_iso(INT64_MIN, buf24, sizeof(buf24)) == NULL);
    assert(buf24[0] == '\0');

    /* Year requiring >=25 bytes overflows 24-byte buffer -> strftime returns 0 ->
   * NULL */
    memset(buf24, 0x5A, sizeof(buf24));
    assert(corm_datetime_to_iso(-3200000000000000LL, buf24, sizeof(buf24)) == NULL);
    assert(buf24[0] == '\0');

    /* Valid timestamp still succeeds */
    assert(corm_datetime_to_iso(0, buf24, sizeof(buf24)) == buf24);
    assert(strcmp(buf24, "1970-01-01T00:00:00Z") == 0);

    /* SQLite bind with INT64_MAX CORM_DATETIME must return CORM_ERR_BOUNDS */
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_exec(db, "CREATE TABLE sec35_dt (ts TEXT)") == CORM_OK);
    corm_value_t dt = {.type = CORM_DATETIME, .is_null = false, .v.i = INT64_MAX};
    assert(corm_exec_params(db, "INSERT INTO sec35_dt (ts) VALUES (?)", &dt, 1) == CORM_ERR_BOUNDS);
    corm_close(db);
    printf("PASS\n");
}

static void
test_sec36_is_null_param_safety(void)
{
    printf("  TEST: [SEC-36] is_null=true params/results never free unowned "
           "pointers ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_exec(db, "CREATE TABLE sec36_tbl (id INTEGER PRIMARY KEY, name TEXT)") == CORM_OK);

    static char    lit_str[] = "non_heap_literal";
    static uint8_t lit_blob[4] = {0xDE, 0xAD, 0xBE, 0xEF};

    /* 1. corm_query_bind + corm_query_free + corm_query_async */
    static corm_field_t f36[] = {
        {.name = "id",
         .type = CORM_INT,
         .offset = 0,
         .size = sizeof(int),
         .flags = CORM_FLAG_PRIMARY},
        {.name = "name", .type = CORM_TEXT, .offset = sizeof(int), .size = sizeof(char*)},
    };
    typedef struct {
        int   id;
        char* name;
    } rec36_t;
    static corm_model_t m36 = {
        .table_name = "sec36_tbl", .struct_size = sizeof(rec36_t), .fields = f36, .field_count = 2};

    corm_query_t* q = corm_query_new(db, &m36);
    corm_query_where(q, "name IS ? AND name IS ?");
    corm_query_bind(q, (corm_value_t){.type = CORM_TEXT, .is_null = true, .v.s = lit_str});
    corm_query_bind(
        q,
        (corm_value_t){
            .type = CORM_BLOB, .is_null = true, .v.blob = {lit_blob, sizeof(lit_blob)}
    });

    corm_future_t* fut = NULL;
    assert(corm_query_async(q, &fut) == CORM_OK);
    assert(fut != NULL);
    corm_future_wait(fut);
    assert(corm_future_get_error(fut) == CORM_OK);
    corm_future_free(fut);
    corm_query_free(q);

    /* 2. clone_params via corm_query_async with uncopied is_null=true literal
   * pointers */
    q = corm_query_new(db, &m36);
    corm_query_where(q, "name IS ? AND name IS ?");
    corm_query_bind(q, (corm_value_t){.type = CORM_INT, .is_null = true});
    corm_query_bind(q, (corm_value_t){.type = CORM_INT, .is_null = true});
    q->params[0] = (corm_value_t){.type = CORM_TEXT, .is_null = true, .v.s = lit_str};
    q->params[1] = (corm_value_t){
        .type = CORM_BLOB, .is_null = true, .v.blob = {lit_blob, sizeof(lit_blob)}
    };
    fut = NULL;
    assert(corm_query_async(q, &fut) == CORM_OK);
    corm_future_wait(fut);
    assert(corm_future_get_error(fut) == CORM_OK);
    corm_future_free(fut);
    corm_query_free(q);

    /* 3. corm_result_release with is_null=true and non-NULL unowned pointers */
    corm_result_t* res = corm_result_new(2, 1);
    assert(res != NULL);
    res->rows[0][0] = (corm_value_t){.type = CORM_TEXT, .is_null = true, .v.s = lit_str};
    res->rows[0][1] = (corm_value_t){
        .type = CORM_BLOB, .is_null = true, .v.blob = {lit_blob, sizeof(lit_blob)}
    };
    corm_result_release(res);

    /* 4. Direct corm_param_free with is_null=true */
    corm_value_t direct = {.type = CORM_TEXT, .is_null = true, .v.s = lit_str};
    corm_param_free(&direct);

    corm_close(db);
    printf("PASS\n");
}

static void
test_sec37_result_release_pointer_ub(void)
{
    printf("  TEST: [SEC-37] corm_result_release mixed/contiguous row release "
           "without UAF ... ");
    /* 1. Contiguous _data_block rows */
    corm_result_t* r1 = corm_result_new(2, 3);
    assert(r1 != NULL);
    r1->rows[0][0] = (corm_value_t){.type = CORM_INT, .v.i = 1};
    corm_result_release(r1);

    /* 2. Replace one row pointer with individually heap-allocated row */
    corm_result_t* r2 = corm_result_new(2, 2);
    assert(r2 != NULL);
    r2->rows[1] = (corm_value_t*)corm_calloc(2, sizeof(corm_value_t));
    assert(r2->rows[1] != NULL);
    r2->rows[1][0] = (corm_value_t){.type = CORM_INT, .v.i = 99};
    corm_result_release(r2);
    printf("PASS\n");
}

static void
sec42_noop_logger(corm_log_level_t level, const char* sql, uint64_t elapsed_us, void* user_data)
{
    (void)level;
    (void)sql;
    (void)elapsed_us;
    int* tag = (int*)user_data;
    assert(*tag == 42 || *tag == 43);
}

typedef struct {
    corm_t*       db;
    corm_model_t* models;
    int           model_count;
    int           tid;
} sec42_ctx_t;

static void*
sec42_worker(void* arg)
{
    sec42_ctx_t* ctx = (sec42_ctx_t*)arg;
    static int   ud1 = 42, ud2 = 43;
    for (int i = 0; i < 40; i++) {
        (void)corm_ping(ctx->db);
        (void)corm_exec(ctx->db, (i % 3 == 0) ? "INVALID SQL ?" : "SELECT 1");
        corm_set_logger(ctx->db, (i & 1) ? sec42_noop_logger : NULL, (i & 1) ? &ud1 : &ud2);
        (void)corm_get_error(ctx->db);
        int idx = (ctx->tid * 40 + i) % ctx->model_count;
        (void)corm_register_model(ctx->db, &ctx->models[idx]);
        (void)corm_find_model(ctx->db, ctx->models[idx].table_name);
    }
    return NULL;
}

static void
test_sec42_shared_handle_concurrency(void)
{
    printf("  TEST: [SEC-42] shared corm_t concurrency under backend_lock ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    /* Guard NULL ping fn ptr cleanly */
    corm_backend_t  no_ping = *db->backend;
    corm_backend_t* orig_bt = db->backend;
    no_ping.ping = NULL;
    db->backend = &no_ping;
    assert(corm_ping(db) == CORM_ERR_UNSUPPORTED);
    db->backend = orig_bt;

    /* Prepare enough models to trigger hash table rehash concurrently with
   * lookups */
    enum { NMODELS = 48 };
    static corm_field_t f42 = {.name = "id",
                               .type = CORM_INT,
                               .offset = 0,
                               .size = sizeof(int),
                               .flags = CORM_FLAG_PRIMARY};
    char                names[NMODELS][24];
    corm_model_t        models[NMODELS];
    for (int i = 0; i < NMODELS; i++) {
        snprintf(names[i], sizeof(names[i]), "sec42_m_%d", i);
        models[i] = (corm_model_t){
            .table_name = names[i],
            .struct_size = sizeof(int),
            .fields = &f42,
            .field_count = 1,
            .primary_key = &f42,
        };
    }

    pthread_t   threads[4];
    sec42_ctx_t ctxs[4];
    for (int t = 0; t < 4; t++) {
        ctxs[t] = (sec42_ctx_t){.db = db, .models = models, .model_count = NMODELS, .tid = t};
        assert(pthread_create(&threads[t], NULL, sec42_worker, &ctxs[t]) == 0);
    }
    for (int t = 0; t < 4; t++) {
        pthread_join(threads[t], NULL);
    }

    corm_set_logger(db, NULL, NULL);
    corm_close(db);
    printf("PASS\n");
}

static void
test_sec44_backend_blob_bounds(void)
{
    printf("  TEST: [SEC-44] backend blob/string narrowing & NULL data bounds ... ");
    static const uint8_t dummy = 0x42;

    corm_value_t null_data_blob = {
        .type = CORM_BLOB, .is_null = false, .v.blob = {.data = NULL, .len = 16}
    };
    assert(corm_validate_param_bounds(CORM_BACKEND_POSTGRES, &null_data_blob) == CORM_ERR_NULL);
    assert(corm_validate_param_bounds(CORM_BACKEND_MONGODB, &null_data_blob) == CORM_ERR_NULL);
    assert(corm_validate_param_bounds(CORM_BACKEND_MYSQL, &null_data_blob) == CORM_ERR_NULL);
    assert(corm_validate_param_bounds(CORM_BACKEND_SQLITE, &null_data_blob) == CORM_ERR_NULL);

    corm_value_t huge_blob = {
        .type = CORM_BLOB,
        .is_null = false,
        .v.blob = {.data = (uint8_t*)(uintptr_t)&dummy, .len = (size_t)INT_MAX + 1ULL},
    };
    assert(corm_validate_param_bounds(CORM_BACKEND_POSTGRES, &huge_blob) == CORM_ERR_BOUNDS);
    assert(corm_validate_param_bounds(CORM_BACKEND_SQLITE, &huge_blob) == CORM_ERR_BOUNDS);
#if SIZE_MAX > UINT32_MAX
    corm_value_t huge4g_blob = {
        .type = CORM_BLOB,
        .is_null = false,
        .v.blob = {.data = (uint8_t*)(uintptr_t)&dummy, .len = (size_t)UINT32_MAX + 1ULL},
    };
    assert(corm_validate_param_bounds(CORM_BACKEND_MONGODB, &huge4g_blob) == CORM_ERR_BOUNDS);
#endif
    corm_value_t empty_null_blob = {
        .type = CORM_BLOB, .is_null = false, .v.blob = {.data = NULL, .len = 0}
    };
    assert(corm_validate_param_bounds(CORM_BACKEND_POSTGRES, &empty_null_blob) == CORM_OK);
    assert(corm_validate_param_bounds(CORM_BACKEND_MYSQL, &empty_null_blob) == CORM_OK);
    assert(corm_validate_param_bounds(CORM_BACKEND_MONGODB, &empty_null_blob) == CORM_OK);
    printf("PASS\n");
}

static int g_sec45_oom_countdown = -1;

static void*
sec45_malloc(size_t sz)
{
    if (g_sec45_oom_countdown == 0) {
        return NULL;
    }
    if (g_sec45_oom_countdown > 0) {
        g_sec45_oom_countdown--;
    }
    return malloc(sz);
}

static void*
sec45_realloc(void* p, size_t sz)
{
    if (g_sec45_oom_countdown == 0) {
        return NULL;
    }
    if (g_sec45_oom_countdown > 0) {
        g_sec45_oom_countdown--;
    }
    return realloc(p, sz);
}

/* Allocator callbacks (passed by address to corm_set_allocator) — keep. */
static void
sec45_free(void* p)
{
    free(p);
}

/* Allocator callbacks (passed by address to corm_set_allocator) — keep. */
static char*
sec45_strdup(const char* s)
{
    return s ? strdup(s) : NULL;
}

static void
test_sec45_fail_closed_where_builder(void)
{
    printf("  TEST: [SEC-45] fail-closed WHERE predicates (no silent drop on "
           "0-in/invalid/OOM) ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_exec(db, "CREATE TABLE sec45_users (id INTEGER PRIMARY KEY, tenant INT)") ==
           CORM_OK);
    assert(corm_exec(db, "INSERT INTO sec45_users (id, tenant) VALUES (1, 10), (2, 20)") ==
           CORM_OK);

    typedef struct {
        int id;
        int tenant;
    } u45_t;
    static corm_field_t f45[] = {
        {.name = "id",
         .type = CORM_INT,
         .offset = 0,
         .size = sizeof(int),
         .flags = CORM_FLAG_PRIMARY},
        {.name = "tenant",
         .type = CORM_INT,
         .offset = offsetof(u45_t, tenant),
         .size = sizeof(int)       },
    };
    static corm_model_t m45 = {
        .table_name = "sec45_users",
        .struct_size = sizeof(u45_t),
        .fields = f45,
        .field_count = 2,
        .primary_key = &f45[0],
    };

    /* 1. Empty IN list (count=0) must return 0 rows and delete 0 rows */
    corm_query_t* q = corm_query_new(db, &m45);
    corm_value_t  dummy_v = {.type = CORM_INT, .v.i = 1};
    corm_query_where_in(q, "tenant", &dummy_v, 0);
    corm_result_t* res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(res != NULL && res->row_count == 0);
    corm_result_release(res);
    int aff = 99;
    assert(corm_delete(q, &aff) == CORM_OK);
    assert(aff == 0);
    corm_query_free(q);

    /* 2. Negative IN count, invalid field name, or NULL expr must fail closed */
    q = corm_query_new(db, &m45);
    corm_query_where_in(q, "tenant", &dummy_v, -1);
    assert(corm_find(q, &res) == CORM_ERR_BOUNDS);
    assert(corm_delete(q, &aff) == CORM_ERR_BOUNDS);
    corm_query_free(q);

    q = corm_query_new(db, &m45);
    corm_query_where_null(q, "bad;field");
    assert(corm_delete(q, &aff) == CORM_ERR_TYPE);
    corm_query_free(q);

    q = corm_query_new(db, &m45);
    corm_query_where_expr(q, NULL);
    assert(corm_find(q, &res) == CORM_ERR_NULL);
    corm_query_free(q);

    /* 3. OOM during corm_strbuf_append in corm_build_sql fails closed (never
   * emits DELETE without WHERE) */
    q = corm_query_new(db, &m45);
    corm_query_op(q, CORM_OP_DELETE);
    corm_query_where(q,
                     "tenant = 10 AND tenant = 10 AND tenant = 10 AND tenant "
                     "= 10 AND tenant = 10");
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_set_allocator(sec45_malloc, sec45_realloc, sec45_free, sec45_strdup);
    g_sec45_oom_countdown = 1; /* allow initial "DELETE FROM sec45_users" alloc, fail on grow */
    corm_err_t oom_rc = corm_build_sql(q, &sql, CORM_BACKEND_SQLITE);
    g_sec45_oom_countdown = -1;
    corm_set_allocator(NULL, NULL, NULL, NULL);
    assert(oom_rc == CORM_ERR_NOMEM);
    corm_strbuf_free(&sql);
    corm_query_free(q);

    /* Verify rows remain intact */
    assert(corm_raw(db, "SELECT COUNT(*) FROM sec45_users", &res) == CORM_OK);
    assert(corm_result_int(res, 0, 0) == 2);
    corm_result_release(res);

    corm_close(db);
    printf("PASS\n");
}

static void
test_sec46_mongo_fail_closed_filter(void)
{
    printf("  TEST: [SEC-46] MongoDB fail-closed filter validation ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    /* Query with build_err must fail closed even without raw SQL WHERE */
    corm_query_t* q_err = corm_query_new(db, NULL);
    corm_query_where_null(q_err, "bad id");
    assert(q_err->build_err == CORM_ERR_TYPE);
    assert(corm_mongo_validate_filter_query(db, q_err) == CORM_ERR_TYPE);
    corm_query_free(q_err);

    /* Query with BOTH expr_where and raw SQL where must NOT silently drop raw
   * WHERE */
    corm_query_t* q_mix = corm_query_new(db, NULL);
    corm_expr_t*  eq = corm_expr_eq(corm_expr_column("age"), corm_expr_int(42));
    assert(eq != NULL);
    corm_query_where_expr(q_mix, eq);
    corm_query_where(q_mix, "role = ?");
    assert(corm_mongo_validate_filter_query(db, q_mix) == CORM_ERR_UNSUPPORTED);
    corm_query_free(q_mix);

    /* Valid expr_where-only query succeeds */
    corm_query_t* q_ok = corm_query_new(db, NULL);
    corm_expr_t*  eq2 = corm_expr_eq(corm_expr_column("age"), corm_expr_int(42));
    assert(eq2 != NULL);
    corm_query_where_expr(q_ok, eq2);
    assert(corm_mongo_validate_filter_query(db, q_ok) == CORM_OK);
    corm_query_free(q_ok);

    assert(corm_mongo_validate_filter_query(NULL, NULL) == CORM_OK);
    corm_close(db);
    printf("PASS\n");
}

static void
test_sec47_clause_validation(void)
{
    printf("  TEST: [SEC-47] RETURNING/ON CONFLICT/ORDER BY injection guards ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_exec(db,
                     "CREATE TABLE sec47_items (id INTEGER PRIMARY KEY, name TEXT, score "
                     "INTEGER)") == CORM_OK);

    corm_field_t fields[] = {
        {.name = "id", .type = CORM_INT64, .flags = CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC},
        {.name = "name", .type = CORM_STRING, .flags = CORM_FLAG_UNIQUE},
        {.name = "score", .type = CORM_INT},
    };
    corm_model_t model = {
        .table_name = "sec47_items",
        .fields = fields,
        .field_count = 3,
        .struct_size = 64,
    };

    /* Malicious RETURNING rejected */
    corm_query_t* q1 = corm_query_new(db, &model);
    corm_query_returning(q1, "id; DROP TABLE sec47_items; --");
    assert(q1->build_err == CORM_ERR_TYPE);
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    q1->op = CORM_OP_INSERT;
    assert(corm_build_sql(q1, &sql, CORM_BACKEND_SQLITE) == CORM_ERR_TYPE);
    corm_strbuf_free(&sql);
    corm_query_free(q1);

    /* Malicious ON CONFLICT cols and action rejected */
    corm_query_t* q2 = corm_query_new(db, &model);
    corm_query_on_conflict(q2, "name) DO NOTHING; DROP TABLE sec47_items; --", "DO NOTHING");
    assert(q2->build_err == CORM_ERR_TYPE);
    corm_query_free(q2);

    corm_query_t* q3 = corm_query_new(db, &model);
    corm_query_on_conflict(q3, "name", "DO NOTHING; DROP TABLE sec47_items");
    assert(q3->build_err == CORM_ERR_TYPE);
    corm_query_free(q3);

    corm_query_t* q4 = corm_query_new(db, &model);
    corm_query_on_conflict(q4, "name", "DO UPDATE SET score=(SELECT 1)");
    assert(q4->build_err == CORM_ERR_TYPE);
    corm_query_free(q4);

    /* Malicious ORDER BY rejected */
    corm_query_t* q5 = corm_query_new(db, &model);
    corm_query_order(q5, "score DESC; DROP TABLE sec47_items");
    assert(q5->build_err == CORM_ERR_TYPE);
    corm_result_t* res = NULL;
    assert(corm_find(q5, &res) == CORM_ERR_TYPE);
    assert(res == NULL);
    corm_query_free(q5);

    /* Direct struct population bypassed builder must still fail in corm_build_sql
   */
    corm_query_t* q6 = corm_query_new(db, &model);
    corm_strbuf_append(&q6->order, "id DESC /*evil*/");
    corm_strbuf_init(&sql);
    assert(corm_build_sql(q6, &sql, CORM_BACKEND_SQLITE) == CORM_ERR_TYPE);
    corm_strbuf_free(&sql);
    corm_query_free(q6);

    /* Valid RETURNING, ON CONFLICT, ORDER BY succeed */
    corm_query_t* q_ok = corm_query_new(db, &model);
    corm_query_order(q_ok, "sec47_items.score DESC NULLS LAST, name ASC");
    corm_query_returning(q_ok, "id, name");
    corm_query_on_conflict(q_ok, "name", "DO UPDATE SET score=excluded.score, name='anon'");
    assert(q_ok->build_err == CORM_OK);
    corm_query_free(q_ok);

    assert(corm_is_valid_conflict_action("age=VALUES(age), score=VALUES(score)"));
    assert(corm_is_valid_returning_clause(" * "));
    assert(!corm_is_valid_order_clause("score ASC, "));
    assert(!corm_is_valid_conflict_cols("a, "));

    corm_close(db);
    printf("PASS\n");
}

static void
test_sec48_ddl_default_and_fk_validation(void)
{
    printf("  TEST: [SEC-48] DDL default_value and fk_ref validation ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    /* Malicious default_value rejected by model validation and auto_migrate */
    corm_field_t bad_def_fields[] = {
        {.name = "id",  .type = CORM_INT64, .flags = CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC},
        {.name = "val", .type = CORM_INT,   .default_value = "0; DROP TABLE sec48_pwn; --"},
    };
    corm_model_t bad_def_model = {
        .table_name = "sec48_bad_def",
        .fields = bad_def_fields,
        .field_count = 2,
        .struct_size = 32,
    };
    assert(corm_validate_model(&bad_def_model) == CORM_ERR_TYPE);
    corm_model_t* arr1[] = {&bad_def_model};
    assert(corm_auto_migrate(db, arr1, 1) == CORM_ERR_TYPE);

    /* Malicious fk_ref rejected by model validation and auto_migrate */
    corm_field_t bad_fk_fields[] = {
        {.name = "id",  .type = CORM_INT64, .flags = CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC},
        {.name = "pid", .type = CORM_INT64, .fk_ref = "t(id); DROP TABLE sec48_pwn; --"   },
    };
    corm_model_t bad_fk_model = {
        .table_name = "sec48_bad_fk",
        .fields = bad_fk_fields,
        .field_count = 2,
        .struct_size = 32,
    };
    assert(corm_validate_model(&bad_fk_model) == CORM_ERR_TYPE);
    corm_model_t* arr2[] = {&bad_fk_model};
    assert(corm_auto_migrate(db, arr2, 1) == CORM_ERR_TYPE);

    /* Valid default literals and fk_ref accepted */
    assert(corm_is_valid_default_value("'pending'"));
    assert(corm_is_valid_default_value("'it''s ok'"));
    assert(corm_is_valid_default_value("-42.5"));
    assert(corm_is_valid_default_value("CURRENT_TIMESTAMP"));
    assert(!corm_is_valid_default_value("1) UNION SELECT 1"));
    assert(!corm_is_valid_default_value("'unclosed"));
    assert(corm_is_valid_fk_ref("users.id"));
    assert(corm_is_valid_fk_ref("users"));
    assert(!corm_is_valid_fk_ref("users.id; DROP"));
    assert(!corm_is_valid_fk_ref("a.b.c"));

    corm_close(db);
    printf("PASS\n");
}

static void
test_sec49_mongo_identifier_validation(void)
{
    printf("  TEST: [SEC-49] MongoDB simple identifier enforcement ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    assert(!corm_is_simple_identifier("$gt"));
    assert(!corm_is_simple_identifier("a.b"));
    assert(!corm_is_simple_identifier("a$b"));
    assert(!corm_is_simple_identifier(""));

    /* Bad table name ($ or .) rejected by Mongo model/filter validators and
   * corm_validate_model */
    corm_field_t ok_fields[] = {
        {.name = "id",         .type = CORM_INT64, .flags = CORM_FLAG_PRIMARY    },
        {.name = "deleted_at", .type = CORM_INT64, .flags = CORM_FLAG_SOFT_DELETE},
    };
    corm_model_t bad_tbl = {
        .table_name = "users.$cmd",
        .fields = ok_fields,
        .field_count = 2,
        .struct_size = 32,
    };
    assert(corm_validate_model(&bad_tbl) == CORM_ERR_TYPE);
    assert(corm_mongo_validate_model(&bad_tbl) == CORM_ERR_TYPE);

    /* Bad field name ($ operator / dotted path) rejected */
    corm_field_t bad_fields[] = {
        {.name = "id",  .type = CORM_INT64,  .flags = CORM_FLAG_PRIMARY    },
        {.name = "$ne", .type = CORM_STRING, .flags = CORM_FLAG_SOFT_DELETE},
    };
    corm_model_t bad_col = {
        .table_name = "sec49_users",
        .fields = bad_fields,
        .field_count = 2,
        .struct_size = 32,
    };
    assert(corm_validate_model(&bad_col) == CORM_ERR_TYPE);
    assert(corm_mongo_validate_model(&bad_col) == CORM_ERR_TYPE);

    corm_query_t* q = corm_query_new(db, &bad_col);
    assert(corm_mongo_validate_filter_query(db, q) == CORM_ERR_TYPE);
    corm_query_free(q);

    /* Nested dotted field name rejected */
    corm_field_t dot_fields[] = {
        {.name = "profile.role", .type = CORM_STRING},
    };
    corm_model_t dot_col = {
        .table_name = "sec49_users",
        .fields = dot_fields,
        .field_count = 1,
        .struct_size = 32,
    };
    assert(corm_mongo_validate_model(&dot_col) == CORM_ERR_TYPE);

    corm_close(db);
    printf("PASS\n");
}

static void
test_sec50_dsn_authority_and_zeroing(void)
{
    printf("  TEST: [SEC-50] DSN authority '@' boundary & error zeroing ... ");

    /* '@' in query must NOT become userinfo in Redis or MySQL */
    corm_redis_dsn_t rdsn;
    assert(corm_redis_parse_dsn("redis://cache.local:6379?tag=evil@hijack", &rdsn) == CORM_OK);
    assert(strcmp(rdsn.host, "cache.local") == 0);
    assert(rdsn.user[0] == '\0' && rdsn.pass[0] == '\0');
    assert(rdsn.port == 6379);

    assert(corm_redis_parse_dsn("redis://user:p@ss@w0rd@cache.local:6380/3?k=a@b", &rdsn) ==
           CORM_OK);
    assert(strcmp(rdsn.user, "user") == 0);
    assert(strcmp(rdsn.pass, "p@ss@w0rd") == 0);
    assert(strcmp(rdsn.host, "cache.local") == 0);
    assert(rdsn.port == 6380 && rdsn.db_index == 3);

    corm_mysql_dsn_t mdsn;
    char             err[128];
    assert(corm_mysql_parse_dsn(
               "mysql.local:3307/appdb?ssl-ca=/tmp/evil@hijack.pem", &mdsn, err, sizeof(err)) ==
           CORM_OK);
    assert(strcmp(mdsn.host, "mysql.local") == 0);
    assert(mdsn.port == 3307);
    assert(strcmp(mdsn.dbname, "appdb") == 0);
    assert(strcmp(mdsn.user, "root") == 0 && mdsn.pass[0] == '\0');

    assert(corm_mysql_parse_dsn(
               "u:p@ss@mysql.local:3306/appdb?ssl-ca=/tmp/a@b.pem", &mdsn, err, sizeof(err)) ==
           CORM_OK);
    assert(strcmp(mdsn.user, "u") == 0);
    assert(strcmp(mdsn.pass, "p@ss") == 0);
    assert(strcmp(mdsn.host, "mysql.local") == 0);
    assert(strcmp(mdsn.dbname, "appdb") == 0);

    /* PostgreSQL conninfo must be scrubbed clean on error */
    char conninfo[512];
    memset(conninfo, 'A', sizeof(conninfo));
    assert(corm_pg_build_conninfo("u:supersecret@pg.local:5432/mydb?badparam=1",
                                  conninfo,
                                  sizeof(conninfo),
                                  err,
                                  sizeof(err)) == CORM_ERR_TYPE);
    for (size_t i = 0; i < sizeof(conninfo); i++) {
        assert(conninfo[i] == '\0');
    }

    /* Redis output struct scrubbed on error (oversized password) */
    char huge_dsn[1200];
    snprintf(huge_dsn, sizeof(huge_dsn), "redis://u:");
    memset(huge_dsn + 10, 'x', 200);
    snprintf(huge_dsn + 210, sizeof(huge_dsn) - 210, "@redis.local:6379/0");
    assert(corm_redis_parse_dsn(huge_dsn, &rdsn) == CORM_ERR_BOUNDS);
    assert(rdsn.user[0] == '\0' && rdsn.host[0] == '\0');

    printf("PASS\n");
}

static void
test_sec51_mysql_tls_dsn(void)
{
    printf("  TEST: [SEC-51] MySQL TLS DSN parameter parsing & validation ... ");
    corm_mysql_dsn_t d;
    char             err[128];

    assert(corm_mysql_parse_dsn("u:pw@db.internal:3306/prod?ssl-mode=VERIFY_IDENTITY&ssl-ca=/etc/"
                                "ssl/ca.pem"
                                "&ssl-cert=/etc/ssl/c.pem&ssl-key=/etc/ssl/k.pem",
                                &d,
                                err,
                                sizeof(err)) == CORM_OK);
    assert(d.ssl_mode == CORM_MYSQL_SSL_VERIFY_IDENTITY);
    assert(strcmp(d.ssl_ca, "/etc/ssl/ca.pem") == 0);
    assert(strcmp(d.ssl_cert, "/etc/ssl/c.pem") == 0);
    assert(strcmp(d.ssl_key, "/etc/ssl/k.pem") == 0);

    assert(corm_mysql_parse_dsn("db.internal/prod?ssl-mode=required", &d, err, sizeof(err)) ==
           CORM_OK);
    assert(d.ssl_mode == CORM_MYSQL_SSL_REQUIRED);

    /* Invalid ssl-mode, unknown param, malformed param rejected and scrubbed */
    assert(corm_mysql_parse_dsn("u:secret@db.internal/prod?ssl-mode=bogus", &d, err, sizeof(err)) ==
           CORM_ERR_TYPE);
    assert(d.pass[0] == '\0' && d.ssl_mode == CORM_MYSQL_SSL_UNSET);

    assert(corm_mysql_parse_dsn("db.internal/prod?unknown=1", &d, err, sizeof(err)) ==
           CORM_ERR_TYPE);
    assert(corm_mysql_parse_dsn("db.internal/prod?ssl-mode=", &d, err, sizeof(err)) ==
           CORM_ERR_TYPE);
    assert(corm_mysql_parse_dsn("db.internal/prod?flagonly", &d, err, sizeof(err)) ==
           CORM_ERR_TYPE);

    char long_ca[700];
    snprintf(long_ca, sizeof(long_ca), "db.internal/prod?ssl-ca=");
    memset(long_ca + strlen(long_ca), 'a', 600);
    long_ca[strlen("db.internal/prod?ssl-ca=") + 600] = '\0';
    assert(corm_mysql_parse_dsn(long_ca, &d, err, sizeof(err)) == CORM_ERR_BOUNDS);

    printf("PASS\n");
}

static void
test_sec53_redis_keyspace_separation(void)
{
    printf("  TEST: [SEC-53] Redis kv:/lock: keyspace separation ... ");
    char kv_key[64];
    char lock_key[64];

    assert(corm_redis_format_key("kv", "job1", kv_key, sizeof(kv_key)) == CORM_OK);
    assert(corm_redis_format_key("lock", "job1", lock_key, sizeof(lock_key)) == CORM_OK);
    assert(strcmp(kv_key, "kv:job1") == 0);
    assert(strcmp(lock_key, "lock:job1") == 0);
    assert(strcmp(kv_key, lock_key) != 0);

    char tiny[8];
    assert(corm_redis_format_key("lock", "toolongkey", tiny, sizeof(tiny)) == CORM_ERR_BOUNDS);
    assert(tiny[0] == '\0');
    assert(corm_redis_format_key(NULL, "k", tiny, sizeof(tiny)) == CORM_ERR_NULL);
    assert(corm_redis_format_key("kv", "", tiny, sizeof(tiny)) == CORM_ERR_BOUNDS);

    printf("PASS\n");
}

static void
test_sec56_negative_limit_offset(void)
{
    printf("  TEST: [SEC-56] Reject negative LIMIT and OFFSET ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    corm_field_t f = {.name = "id", .type = CORM_INT64, .flags = CORM_FLAG_PRIMARY};
    corm_model_t m = {.table_name = "sec56_t", .fields = &f, .field_count = 1, .struct_size = 16};

    corm_query_t* q = corm_query_new(db, &m);
    corm_query_limit(q, -5);
    assert(q->build_err == CORM_ERR_BOUNDS);
    assert(q->limit == 0);
    corm_result_t* res = NULL;
    assert(corm_find(q, &res) == CORM_ERR_BOUNDS);
    assert(res == NULL);
    corm_query_free(q);

    corm_query_t* q2 = corm_query_new(db, &m);
    corm_query_offset(q2, -1);
    assert(q2->build_err == CORM_ERR_BOUNDS);
    assert(q2->offset == 0);
    corm_query_free(q2);

    /* Direct struct mutation caught in corm_build_sql */
    corm_query_t* q3 = corm_query_new(db, &m);
    q3->limit = -10;
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    assert(corm_build_sql(q3, &sql, CORM_BACKEND_SQLITE) == CORM_ERR_BOUNDS);
    corm_strbuf_free(&sql);
    q3->limit = 5;
    q3->offset = -2;
    corm_strbuf_init(&sql);
    assert(corm_build_sql(q3, &sql, CORM_BACKEND_SQLITE) == CORM_ERR_BOUNDS);
    corm_strbuf_free(&sql);
    corm_query_free(q3);

    corm_close(db);
    printf("PASS\n");
}

static void
test_sec57_expr_bound_count(void)
{
    printf("  TEST: [SEC-57] Track expr_bound_count across rebuild & reuse ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    corm_field_t fields[] = {
        {.name = "id", .type = CORM_INT64, .flags = CORM_FLAG_PRIMARY},
        {.name = "name", .type = CORM_STRING},
        {.name = "role", .type = CORM_STRING},
    };
    corm_model_t model = {
        .table_name = "sec57_users",
        .fields = fields,
        .field_count = 3,
        .struct_size = 64,
    };

    /* UPDATE: SET param + expr_where must preserve SET param across repeated
   * builds */
    corm_query_t* q = corm_query_new(db, &model);
    q->op = CORM_OP_UPDATE;
    corm_query_set(q, "name", (corm_value_t){.type = CORM_STRING, .v.s = "alice"});
    corm_query_where_expr(q, corm_expr_eq(corm_expr_column("role"), corm_expr_text("admin")));
    assert(q->param_count == 1 && q->expr_bound_count == 0);

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_SQLITE) == CORM_OK);
    corm_strbuf_free(&sql);
    assert(q->param_count == 2 && q->expr_bound_count == 1);
    assert(strcmp(q->params[0].v.s, "alice") == 0);
    assert(strcmp(q->params[1].v.s, "admin") == 0);

    /* Second build must not duplicate or eat SET param */
    corm_strbuf_init(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_SQLITE) == CORM_OK);
    corm_strbuf_free(&sql);
    assert(q->param_count == 2 && q->expr_bound_count == 1);
    assert(strcmp(q->params[0].v.s, "alice") == 0);
    assert(strcmp(q->params[1].v.s, "admin") == 0);

    /* Replacing where_expr drops only the previous expr_where tail param */
    corm_query_where_expr(q, corm_expr_eq(corm_expr_column("role"), corm_expr_text("user")));
    assert(q->param_count == 1 && q->expr_bound_count == 0);
    corm_strbuf_init(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_SQLITE) == CORM_OK);
    corm_strbuf_free(&sql);
    assert(q->param_count == 2 && q->expr_bound_count == 1);
    assert(strcmp(q->params[0].v.s, "alice") == 0);
    assert(strcmp(q->params[1].v.s, "user") == 0);

    corm_query_free(q);

    /* SELECT with manual preceding bind + expr_where must not drop manual param
   * on first build */
    corm_query_t* qs = corm_query_new(db, &model);
    corm_query_bind(qs, (corm_value_t){.type = CORM_STRING, .v.s = "manual_tag"});
    corm_query_where_expr(qs, corm_expr_eq(corm_expr_column("role"), corm_expr_text("guest")));
    corm_strbuf_init(&sql);
    assert(corm_build_sql(qs, &sql, CORM_BACKEND_SQLITE) == CORM_OK);
    corm_strbuf_free(&sql);
    assert(qs->param_count == 2 && qs->expr_bound_count == 1);
    assert(strcmp(qs->params[0].v.s, "manual_tag") == 0);
    assert(strcmp(qs->params[1].v.s, "guest") == 0);
    corm_query_free(qs);

    corm_close(db);
    printf("PASS\n");
}

static void
test_sec58_having_and_dialect_scanner(void)
{
    printf("  TEST: [SEC-58] HAVING placeholders & dialect-aware scanner ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    corm_field_t fields[] = {
        {.name = "id", .type = CORM_INT64, .flags = CORM_FLAG_PRIMARY},
        {.name = "role", .type = CORM_STRING},
    };
    corm_model_t model = {
        .table_name = "sec58_users",
        .fields = fields,
        .field_count = 2,
        .struct_size = 32,
    };

    /* PG: E'...', $$...$$, $tag$...$tag$, nested block comments, and HAVING
   * rewrite */
    corm_query_t* qp = corm_query_new(db, &model);
    corm_query_where(qp,
                     "a = E'it\\'s ?' AND b = $$raw ?$$ AND c = $t$q ?$t$ /* "
                     "out /* ? */ ? */ AND d = ?");
    corm_query_group(qp, "role");
    corm_query_having(qp, "COUNT(*) > ? AND MAX(id) < ?");
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    assert(corm_build_sql(qp, &sql, CORM_BACKEND_POSTGRES) == CORM_OK);
    const char* pgot = corm_strbuf_cstr(&sql);
    assert(strstr(pgot, "AND d = $1") != NULL);
    assert(strstr(pgot, "HAVING COUNT(*) > $2 AND MAX(id) < $3") != NULL);
    corm_strbuf_free(&sql);
    corm_query_free(qp);

    /* MySQL: `col?`, \"?\", and # comment? */
    corm_query_t* qm = corm_query_new(db, &model);
    corm_query_where(qm, "`col?` = \"a\\\"?b\" # skip ?\nAND x = ?");
    corm_query_having(qm, "COUNT(*) > ?");
    corm_strbuf_init(&sql);
    assert(corm_build_sql(qm, &sql, CORM_BACKEND_MYSQL) == CORM_OK);
    const char* mgot = corm_strbuf_cstr(&sql);
    assert(strstr(mgot, "AND x = ?") != NULL);
    assert(strstr(mgot, "HAVING COUNT(*) > ?") != NULL);
    corm_strbuf_free(&sql);
    corm_query_free(qm);

    /* SQLite: [col?] and `col?` */
    corm_query_t* qs = corm_query_new(db, &model);
    corm_query_where(qs, "[col?] = ? AND `k?` = ?");
    corm_strbuf_init(&sql);
    assert(corm_build_sql(qs, &sql, CORM_BACKEND_SQLITE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "WHERE [col?] = ? AND `k?` = ?") != NULL);
    corm_strbuf_free(&sql);
    corm_query_free(qs);

    corm_close(db);
    printf("PASS\n");
}

static void
test_sec59_savepoint_validation(void)
{
    printf("  TEST: [SEC-59] Strict savepoint identifier validation ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_begin(db) == CORM_OK);

    assert(corm_savepoint(db, "bad-name") == CORM_ERR_TYPE);
    assert(corm_rollback_to(db, "1leading_digit") == CORM_ERR_TYPE);
    assert(corm_release_savepoint(db, "a; DROP TABLE t") == CORM_ERR_TYPE);

    char long_sp[200];
    memset(long_sp, 's', sizeof(long_sp) - 1);
    long_sp[sizeof(long_sp) - 1] = '\0';
    assert(corm_savepoint(db, long_sp) == CORM_ERR_TYPE);

    assert(corm_savepoint(db, "sp_valid_1") == CORM_OK);
    assert(corm_rollback_to(db, "sp_valid_1") == CORM_OK);
    assert(corm_release_savepoint(db, "sp_valid_1") == CORM_OK);
    assert(corm_rollback(db) == CORM_OK);

    corm_close(db);
    printf("PASS\n");
}

static void
test_sec60_backend_escape_safety(void)
{
    printf("  TEST: [SEC-60] Backend escape NULL/size-query/bounds guards ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(db->backend && db->backend->escape_string);

    /* Size query mode (dst == NULL) must return real escaped length */
    size_t req = db->backend->escape_string(db, NULL, "a'b'c", 5);
    assert(req == 7);

    char out[32];
    memset(out, 'Z', sizeof(out));
    size_t written = db->backend->escape_string(db, out, "a'b'c", 5);
    assert(written == 7);
    assert(strcmp(out, "a''b''c") == 0);

    /* Respect len truncation */
    written = db->backend->escape_string(db, out, "a'b'c", 2);
    assert(written == 3);
    assert(strcmp(out, "a''") == 0);

    /* NULL src clears dst and returns 0 */
    out[0] = 'X';
    assert(db->backend->escape_string(db, out, NULL, 10) == 0);
    assert(out[0] == '\0');
    assert(db->backend->escape_string(db, NULL, NULL, 10) == 0);

    corm_close(db);
    printf("PASS\n");
}

static void
test_sec61_mysql_timeout_rounding(void)
{
    printf("  TEST: [SEC-61] MySQL sub-second timeout ceiling rounding ... ");
    assert(corm_mysql_timeout_sec(0) == 30);
    assert(corm_mysql_timeout_sec(-50) == 30);
    assert(corm_mysql_timeout_sec(1) == 1);
    assert(corm_mysql_timeout_sec(500) == 1);
    assert(corm_mysql_timeout_sec(1000) == 1);
    assert(corm_mysql_timeout_sec(1001) == 2);
    assert(corm_mysql_timeout_sec(INT_MAX) ==
           (unsigned int)(((uint64_t)INT_MAX + 999ULL) / 1000ULL));
    printf("PASS\n");
}

static size_t g_sec62_fail_malloc_sz = 0;
static bool   g_sec62_fail_strdup = false;

static void*
sec62_malloc(size_t sz)
{
    if (g_sec62_fail_malloc_sz != 0 && sz == g_sec62_fail_malloc_sz) {
        g_sec62_fail_malloc_sz = 0;
        return NULL;
    }
    return malloc(sz);
}

static char*
sec62_strdup(const char* s)
{
    if (g_sec62_fail_strdup && s && strcmp(s, "sec62_payload_text") == 0) {
        g_sec62_fail_strdup = false;
        return NULL;
    }
    size_t n = strlen(s) + 1;
    char*  p = (char*)malloc(n);
    if (p) {
        memcpy(p, s, n);
    }
    return p;
}

static void
test_sec62_sqlite_row_oom(void)
{
    printf("  TEST: [SEC-62] SQLite fail-closed on BLOB/TEXT row OOM ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_exec(db, "CREATE TABLE sec62_t (id INTEGER PRIMARY KEY, t TEXT, b BLOB)") ==
           CORM_OK);
    assert(corm_exec(db,
                     "INSERT INTO sec62_t (id, t, b) VALUES (1, 'sec62_payload_text', "
                     "X'00112233445566778899AABBCCDDEEFF01')") == CORM_OK);

    /* Induce OOM when copying the 17-byte BLOB cell */
    corm_set_allocator(sec62_malloc, NULL, NULL, sec62_strdup);
    g_sec62_fail_malloc_sz = 17;
    corm_result_t* res = NULL;
    assert(corm_raw(db, "SELECT t, b FROM sec62_t", &res) == CORM_ERR_NOMEM);
    assert(res == NULL);

    /* Induce OOM when duplicating TEXT cell */
    g_sec62_fail_strdup = true;
    assert(corm_raw(db, "SELECT t, b FROM sec62_t", &res) == CORM_ERR_NOMEM);
    assert(res == NULL);
    corm_set_allocator(NULL, NULL, NULL, NULL);

    /* Normal execution succeeds afterwards */
    assert(corm_raw(db, "SELECT t, b FROM sec62_t", &res) == CORM_OK);
    assert(res != NULL && res->row_count == 1);
    corm_result_release(res);

    corm_close(db);
    printf("PASS\n");
}

static corm_err_t
sec63_ok_begin(corm_t* db)
{
    (void)db;
    return CORM_OK;
}

static corm_err_t
sec63_fail_tx(corm_t* db)
{
    (void)db;
    return CORM_ERR_TX;
}

static void
test_sec63_tx_error_no_wedge(void)
{
    printf("  TEST: [SEC-63] Failed commit/rollback does not wedge tx_depth ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    corm_backend_t saved = *db->backend;
    db->backend->type = CORM_BACKEND_MONGODB;
    db->backend->begin = sec63_ok_begin;
    db->backend->commit = sec63_fail_tx;
    db->backend->rollback = sec63_fail_tx;

    /* Failed Mongo commit must clear tx_depth instead of leaving db wedged in tx
   */
    assert(corm_begin(db) == CORM_OK);
    assert(db->tx_depth > 0);
    assert(corm_commit(db) == CORM_ERR_TX);
    assert(db->tx_depth == 0);

    /* Failed rollback must also clear tx_depth */
    assert(corm_begin(db) == CORM_OK);
    assert(db->tx_depth > 0);
    assert(corm_rollback(db) == CORM_ERR_TX);
    assert(db->tx_depth == 0);

    *db->backend = saved;
    corm_close(db);
    printf("PASS\n");
}

static void
test_sec64_dialect_and_datetime(void)
{
    printf("  TEST: [SEC-64] Dialect default branch & strict ISO-8601 datetime "
           "... ");

    /* Invalid field type enum must hit default: TEXT cleanly without
   * uninitialized buffer */
    char buf[32];
    memset(buf, 'X', sizeof(buf));
    corm_dialect_type_name_str(CORM_BACKEND_SQLITE, (corm_field_type_t)999, 0, buf, sizeof(buf));
    assert(strcmp(buf, "TEXT") == 0);
    corm_dialect_type_name_str(CORM_BACKEND_MYSQL, (corm_field_type_t)999, 0, buf, sizeof(buf));
    assert(strcmp(buf, "TEXT") == 0);
    corm_dialect_type_name_str(CORM_BACKEND_POSTGRES, (corm_field_type_t)999, 0, buf, sizeof(buf));
    assert(strcmp(buf, "TEXT") == 0);

    /* 1969-12-31T23:59:59Z (time_t == -1) must succeed instead of failing */
    corm_err_t err = CORM_ERR_GENERIC;
    assert(corm_datetime_from_iso("1969-12-31T23:59:59Z", &err) == -1);
    assert(err == CORM_OK);

    /* Valid fractional seconds & timezone offset */
    assert(corm_datetime_from_iso("2024-02-29T12:00:00.123456+02:00", &err) ==
           corm_datetime_from_iso("2024-02-29T10:00:00Z", NULL));
    assert(err == CORM_OK);

    /* Reject bad separator, non-leap Feb 29, Feb 30, trailing garbage, bad
   * fractional */
    assert(corm_datetime_from_iso("2024-01-01X00:00:00Z", &err) == 0 && err == CORM_ERR_TYPE);
    assert(corm_datetime_from_iso("2023-02-29T00:00:00Z", &err) == 0 && err == CORM_ERR_TYPE);
    assert(corm_datetime_from_iso("2024-02-30T00:00:00Z", &err) == 0 && err == CORM_ERR_TYPE);
    assert(corm_datetime_from_iso("2024-01-01T00:00:00Zgarbage", &err) == 0 &&
           err == CORM_ERR_TYPE);
    assert(corm_datetime_from_iso("2024-01-01T00:00:00.abc", &err) == 0 && err == CORM_ERR_TYPE);
    assert(corm_datetime_from_iso("2024-01-01T00:00:00+25:00", &err) == 0 && err == CORM_ERR_TYPE);

    printf("PASS\n");
}

static void
test_sec68_hash_guards(void)
{
    printf("  TEST: [SEC-68] Hash NULL/rehash-zero/load-factor bounds guards ... ");
    assert(corm_hash_init(NULL, 16) == CORM_ERR_NULL);
    assert(corm_hash_rehash(NULL, 16) == CORM_ERR_NULL);
    corm_hash_free(NULL);

    corm_hash_t ht = CORM_HASH_INIT;
    assert(corm_hash_init(&ht, SIZE_MAX / sizeof(corm_hash_entry_t*) + 1) == CORM_ERR_BOUNDS);
    assert(corm_hash_init(&ht, 4) == CORM_OK);
    assert(corm_hash_rehash(&ht, 0) == CORM_ERR_BOUNDS);
    assert(corm_hash_rehash(&ht, SIZE_MAX) == CORM_ERR_BOUNDS);

    for (int i = 0; i < 64; i++) {
        char k[32];
        snprintf(k, sizeof(k), "k_%d", i);
        assert(corm_hash_insert(&ht, k, (void*)(intptr_t)(i + 1)) == CORM_OK);
    }
    assert(corm_hash_find(&ht, "k_42") == (void*)(intptr_t)43);
    corm_hash_free(&ht);

    /* Stale size with NULL buckets must not crash in corm_hash_free */
    ht.size = 10;
    ht.buckets = NULL;
    corm_hash_free(&ht);
    assert(ht.size == 0);

    printf("PASS\n");
}

static void
test_sec70_null_guards(void)
{
    printf("Testing SEC-70: NULL pointer guards... ");

    assert(corm_register_backend(CORM_BACKEND_SQLITE, NULL) == CORM_ERR_NULL);

    /* Result NULL guards */
    assert(corm_result_row_count(NULL) == 0);
    assert(corm_result_col_count(NULL) == 0);
    assert(corm_result_col_name(NULL, 0) == NULL);
    assert(corm_result_col_type(NULL, 0) == CORM_TEXT);
    assert(corm_result_value(NULL, 0, 0) == NULL);
    assert(!corm_result_next(NULL));
    corm_result_reset(NULL);

    /* Query builder NULL guards */
    assert(corm_query_op(NULL, CORM_OP_SELECT) == NULL);
    assert(corm_query_distinct(NULL) == NULL);
    assert(corm_query_unscoped(NULL) == NULL);
    assert(corm_query_join(NULL, "JOIN t") == NULL);
    assert(corm_query_group(NULL, "id") == NULL);
    assert(corm_query_having(NULL, "COUNT(*) > 1") == NULL);
    assert(corm_query_set_expr(NULL, "a", "a + 1") == NULL);
    assert(corm_query_preload(NULL, "items") == NULL);

    /* Query & batch execution NULL guards */
    int          dummy = 0;
    int64_t      i64 = 0;
    double       d = 0.0;
    corm_model_t m = {0};
    assert(corm_first(NULL, &dummy) == CORM_ERR_NULL);
    assert(corm_create_one(NULL, &m, &dummy, NULL) == CORM_ERR_NULL);
    assert(corm_find_one(NULL, &m, NULL, &dummy) == CORM_ERR_NULL);
    assert(corm_count(NULL, &m, NULL, &dummy) == CORM_ERR_NULL);
    assert(corm_query_sum(NULL, "score", &d) == CORM_ERR_NULL);
    assert(corm_query_avg(NULL, "score", &d) == CORM_ERR_NULL);
    assert(corm_query_min(NULL, "score", &i64) == CORM_ERR_NULL);
    assert(corm_query_max(NULL, "score", &i64) == CORM_ERR_NULL);
    assert(corm_create_batch(NULL, &m, &dummy, 1, 10, NULL) == CORM_ERR_NULL);
    assert(corm_update_batch(NULL, &m, &dummy, 1, NULL) == CORM_ERR_NULL);
    assert(corm_delete_batch(NULL, &m, &dummy, 1, NULL) == CORM_ERR_NULL);

    corm_t* db = NULL;
    assert(corm_open(":memory:", &db) == CORM_OK);
    assert(corm_get_error(NULL) == NULL);
    assert(corm_create_one(db, NULL, &dummy, NULL) == CORM_ERR_NULL);
    assert(corm_find_one(db, NULL, NULL, &dummy) == CORM_ERR_NULL);
    assert(corm_count(db, NULL, NULL, &dummy) == CORM_ERR_NULL);

    corm_query_t* q = corm_query_new(db, NULL);
    assert(q != NULL);
    corm_query_select(q, NULL);
    assert(q->build_err == CORM_ERR_NULL);
    corm_query_t* q2 = corm_query_new(db, NULL);
    assert(corm_query_join(q2, NULL) == q2 && q2->build_err == CORM_ERR_NULL);
    corm_query_t* q3 = corm_query_new(db, NULL);
    assert(corm_query_group(q3, NULL) == q3 && q3->build_err == CORM_ERR_NULL);
    corm_query_t* q4 = corm_query_new(db, NULL);
    assert(corm_query_having(q4, NULL) == q4 && q4->build_err == CORM_ERR_NULL);
    corm_query_t* q5 = corm_query_new(db, NULL);
    assert(corm_query_set_expr(q5, "a", NULL) == q5 && q5->build_err == CORM_ERR_NULL);
    corm_query_free(q);
    corm_query_free(q2);
    corm_query_free(q3);
    corm_query_free(q4);
    corm_query_free(q5);
    corm_close(db);

    printf("PASS\n");
}

static void
sec74_logger_cb(corm_log_level_t level, const char* sql, uint64_t elapsed_us, void* ud)
{
    (void)level;
    (void)sql;
    uint64_t* max_seen = (uint64_t*)ud;
    if (elapsed_us > *max_seen) {
        *max_seen = elapsed_us;
    }
}

typedef struct {
    corm_tx_t* tx;
    int        ok_count;
    int        tx_err_count;
} sec74_race_t;

static void*
sec74_commit_worker(void* arg)
{
    sec74_race_t* r = (sec74_race_t*)arg;
    corm_err_t    e = corm_tx_commit(r->tx);
    if (e == CORM_OK) {
        __atomic_add_fetch(&r->ok_count, 1, __ATOMIC_RELAXED);
    } else if (e == CORM_ERR_TX) {
        __atomic_add_fetch(&r->tx_err_count, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}

static void
test_sec74_tx_lifecycle_and_elapsed(void)
{
    printf("Testing SEC-74: tx locked finished/depth guards & elapsed_us... ");
    corm_t* db = NULL;
    assert(corm_open(":memory:", &db) == CORM_OK);

    uint64_t max_elapsed = 0;
    corm_set_logger(db, sec74_logger_cb, &max_elapsed);
    assert(corm_exec(db, "CREATE TABLE sec74_t (id INTEGER PRIMARY KEY, v INT)") == CORM_OK);
    /* Unsigned nsec wrap would produce ~1.8e16 us; expect < 10 seconds */
    assert(max_elapsed < 10000000ULL);
    corm_set_logger(db, NULL, NULL);

    /* Out-of-order commit/rollback on outer tx while inner is open must fail
   * CORM_ERR_TX */
    corm_tx_t* outer = NULL;
    corm_tx_t* inner = NULL;
    assert(corm_tx_begin(db, &outer) == CORM_OK);
    assert(corm_tx_begin(db, &inner) == CORM_OK);
    assert(db->tx_depth == 2);
    assert(corm_tx_commit(outer) == CORM_ERR_TX);
    assert(corm_tx_rollback(outer) == CORM_ERR_TX);
    assert(db->tx_depth == 2);

    /* Proper LIFO unwind succeeds; double commit fails CORM_ERR_TX */
    assert(corm_tx_rollback(inner) == CORM_OK);
    assert(db->tx_depth == 1);
    assert(corm_tx_rollback(inner) == CORM_ERR_TX);
    assert(corm_tx_savepoint(inner, "sp1") == CORM_ERR_TX);
    assert(corm_tx_commit(outer) == CORM_OK);
    assert(db->tx_depth == 0);
    assert(corm_tx_commit(outer) == CORM_ERR_TX);
    corm_tx_free(inner);
    corm_tx_free(outer);

    /* Concurrent commit race: exactly one succeeds, the other gets CORM_ERR_TX
   * cleanly */
    corm_tx_t* raced = NULL;
    assert(corm_tx_begin(db, &raced) == CORM_OK);
    sec74_race_t r = {.tx = raced, .ok_count = 0, .tx_err_count = 0};
    pthread_t    t1, t2;
    assert(pthread_create(&t1, NULL, sec74_commit_worker, &r) == 0);
    assert(pthread_create(&t2, NULL, sec74_commit_worker, &r) == 0);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    assert(r.ok_count == 1 && r.tx_err_count == 1);
    assert(db->tx_depth == 0);
    corm_tx_free(raced);

    corm_close(db);
    printf("PASS\n");
}

static void
test_sec75_core_edge_cases(void)
{
    printf("Testing SEC-75: empty BLOB memcmp, float-to-int UB, dialect/result "
           "edge cases... ");

    /* Empty BLOB comparison in preload/in-memory value handling & NULL buf/bounds
   * in dialect */
    corm_dialect_placeholder_str(CORM_BACKEND_POSTGRES, 0, NULL, 8);
    char ph[4] = "abc";
    corm_dialect_placeholder_str(CORM_BACKEND_POSTGRES, 0, ph, 0);
    assert(strcmp(ph, "abc") == 0);
    corm_dialect_placeholder_str(CORM_BACKEND_POSTGRES, -1, ph, sizeof(ph));
    assert(ph[0] == '\0');
    corm_dialect_placeholder_str(CORM_BACKEND_POSTGRES, INT_MAX, ph, sizeof(ph));
    assert(ph[0] == '\0');
    corm_dialect_placeholder_str(
        CORM_BACKEND_POSTGRES, 12345, ph, sizeof(ph)); /* truncates "$12346" */
    assert(ph[0] == '\0');
    corm_dialect_placeholder_str(CORM_BACKEND_POSTGRES, 0, ph, sizeof(ph));
    assert(strcmp(ph, "$1") == 0);

    char small_ph[1] = {'x'};
    corm_dialect_placeholder_str(CORM_BACKEND_SQLITE, 0, small_ph, sizeof(small_ph));
    assert(small_ph[0] == '\0');

    /* Float/double non-finite & out-of-range to int64 must not trigger UBSan */
    corm_result_t* r = corm_result_new(1, 3);
    assert(r != NULL);
    r->column_names[0] = corm_strdup("v");
    r->column_types[0] = CORM_DOUBLE;
    r->rows[0][0] = (corm_value_t){.type = CORM_DOUBLE, .is_null = false, .v.f = 1e30};
    r->rows[1][0] = (corm_value_t){.type = CORM_DOUBLE, .is_null = false, .v.f = -1e30};
    r->rows[2][0] = (corm_value_t){.type = CORM_DOUBLE, .is_null = false, .v.f = NAN};
    assert(corm_result_int(r, 0, 0) == 0);
    assert(corm_result_int(r, 1, 0) == 0);
    assert(corm_result_int(r, 2, 0) == 0);
    corm_result_release(r);

    /* SQLite empty BLOB preload join must not call memcmp(NULL, NULL, 0) */
    corm_t* db = NULL;
    assert(corm_open(":memory:", &db) == CORM_OK);
    /* Two parent rows with empty BLOB X'' force corm_value_equal on empty BLOBs
   * during preload */
    assert(corm_exec(db, "CREATE TABLE p75 (id INTEGER PRIMARY KEY, bk BLOB)") == CORM_OK);
    assert(corm_exec(db, "CREATE TABLE c75 (id INTEGER PRIMARY KEY, bk BLOB)") == CORM_OK);
    assert(corm_exec(db, "INSERT INTO p75 VALUES (1, X'')") == CORM_OK);
    assert(corm_exec(db, "INSERT INTO p75 VALUES (2, X'')") == CORM_OK);
    assert(corm_exec(db, "INSERT INTO c75 VALUES (1, X'')") == CORM_OK);
    typedef struct {
        void*  data;
        size_t len;
    } sec75_blob_t;
    typedef struct {
        int          id;
        sec75_blob_t bk;
    } rec75_t;
    static corm_field_t pf75[] = {
        {.name = "bk",
         .type = CORM_BLOB,
         .offset = offsetof(rec75_t, bk),
         .size = sizeof(sec75_blob_t),
         .flags = CORM_FLAG_PRIMARY},
        {.name = "id", .type = CORM_INT, .offset = 0, .size = sizeof(int)},
    };
    static corm_field_t cf75[] = {
        {.name = "id",
         .type = CORM_INT,
         .offset = 0,
         .size = sizeof(int),
         .flags = CORM_FLAG_PRIMARY  },
        {.name = "bk",
         .type = CORM_BLOB,
         .offset = offsetof(rec75_t, bk),
         .size = sizeof(sec75_blob_t)},
    };
    static corm_relation_t rel75[] = {
        {.name = "children", .type = CORM_REL_HAS_MANY, .target_table = "c75", .foreign_key = "bk"},
    };
    static corm_model_t cm75 = {.table_name = "c75",
                                .struct_size = sizeof(rec75_t),
                                .fields = cf75,
                                .field_count = 2,
                                .primary_key = &cf75[0]};
    static corm_model_t pm75 = {.table_name = "p75",
                                .struct_size = sizeof(rec75_t),
                                .fields = pf75,
                                .field_count = 2,
                                .primary_key = &pf75[0],
                                .relations = rel75,
                                .relation_count = 1};
    assert(corm_register_model(db, &pm75) == CORM_OK);
    assert(corm_register_model(db, &cm75) == CORM_OK);
    corm_query_t* q = corm_query_new(db, &pm75);
    corm_query_preload(q, "children");
    corm_result_t* pres = NULL;
    assert(corm_find(q, &pres) == CORM_OK);
    assert(pres && pres->row_count == 2);
    corm_result_release(pres);
    corm_query_free(q);
    corm_close(db);

    printf("PASS\n");
}

/* Allocator callbacks (passed by address to corm_set_allocator) — keep. */
static void*
sec76_fail_malloc(size_t sz)
{
    (void)sz;
    return NULL;
}

/* Allocator callbacks (passed by address to corm_set_allocator) — keep. */
static void*
sec76_fail_realloc(void* p, size_t sz)
{
    (void)p;
    (void)sz;
    return NULL;
}

static void
test_sec76_dsn_ipv6_port_and_mongo_regex(void)
{
    printf("Testing SEC-76: strict IPv6/port DSN parsing & Mongo regex "
           "bounds/OOM... ");
    char             err[128];
    corm_mysql_dsn_t md = {0};

    /* MySQL bracketed IPv6 + port */
    assert(corm_mysql_parse_dsn("u:pw@[::1]:3307/appdb", &md, err, sizeof(err)) == CORM_OK);
    assert(strcmp(md.host, "::1") == 0 && md.port == 3307 && strcmp(md.dbname, "appdb") == 0);
    assert(corm_mysql_parse_dsn("[2001:db8::1]/appdb", &md, err, sizeof(err)) == CORM_OK);
    assert(strcmp(md.host, "2001:db8::1") == 0 && md.port == 3306);
    /* Invalid MySQL ports & malformed IPv6 brackets */
    assert(corm_mysql_parse_dsn("127.0.0.1:0/db", &md, err, sizeof(err)) != CORM_OK);
    assert(corm_mysql_parse_dsn("127.0.0.1:65536/db", &md, err, sizeof(err)) != CORM_OK);
    assert(corm_mysql_parse_dsn("127.0.0.1:3306abc/db", &md, err, sizeof(err)) != CORM_OK);
    assert(corm_mysql_parse_dsn("127.0.0.1:-1/db", &md, err, sizeof(err)) != CORM_OK);
    assert(corm_mysql_parse_dsn("[::1/db", &md, err, sizeof(err)) != CORM_OK);
    assert(corm_mysql_parse_dsn("[::1]junk/db", &md, err, sizeof(err)) != CORM_OK);
    assert(corm_mysql_parse_dsn("::1/db", &md, err, sizeof(err)) != CORM_OK);

    /* PostgreSQL bracketed IPv6 + strict port */
    char conninfo[512];
    assert(corm_pg_build_conninfo(
               "u:pw@[::1]:5433/pgdb", conninfo, sizeof(conninfo), err, sizeof(err)) == CORM_OK);
    assert(strstr(conninfo, "host='::1'") != NULL && strstr(conninfo, "port=5433") != NULL);
    assert(corm_pg_build_conninfo(
               "127.0.0.1:0/pgdb", conninfo, sizeof(conninfo), err, sizeof(err)) != CORM_OK);
    assert(corm_pg_build_conninfo(
               "127.0.0.1:5432xyz/pgdb", conninfo, sizeof(conninfo), err, sizeof(err)) != CORM_OK);
    assert(corm_pg_build_conninfo("[::1/pgdb", conninfo, sizeof(conninfo), err, sizeof(err)) !=
           CORM_OK);

    /* Redis bracketed IPv6 + strict port & db_index */
    corm_redis_dsn_t rd = {0};
    assert(corm_redis_parse_dsn("redis://[::1]:6380/2", &rd) == CORM_OK);
    assert(strcmp(rd.host, "::1") == 0 && rd.port == 6380 && rd.db_index == 2);
    assert(corm_redis_parse_dsn("redis://127.0.0.1:70000/0", &rd) != CORM_OK);
    assert(corm_redis_parse_dsn("redis://127.0.0.1:6379abc/0", &rd) != CORM_OK);
    assert(corm_redis_parse_dsn("redis://127.0.0.1:6379/2abc", &rd) != CORM_OK);
    assert(corm_redis_parse_dsn("redis://127.0.0.1:6379/-1", &rd) != CORM_OK);

    /* Mongo LIKE regex: 8 wildcards pass, 9 wildcards fail CORM_ERR_BOUNDS */
    corm_strbuf_t re = CORM_STRBUF_INIT;
    assert(corm_mongo_like_to_regex("a%b%c%d%e%f%g%h%i", &re) == CORM_OK);
    corm_strbuf_free(&re);
    re = (corm_strbuf_t)CORM_STRBUF_INIT;
    assert(corm_mongo_like_to_regex("a%b%c%d%e%f%g%h%i%j", &re) == CORM_ERR_BOUNDS);
    corm_strbuf_free(&re);

    /* Mongo LIKE regex OOM propagates CORM_ERR_NOMEM cleanly */
    corm_set_allocator(sec76_fail_malloc, sec76_fail_realloc, NULL, NULL);
    re = (corm_strbuf_t)CORM_STRBUF_INIT;
    assert(corm_mongo_like_to_regex("abc%", &re) == CORM_ERR_NOMEM);
    corm_set_allocator(NULL, NULL, NULL, NULL);
    corm_strbuf_free(&re);

    printf("PASS\n");
}

static void
test_prod06_mysql_wire_types(void)
{
    printf("  TEST: [PROD-06] MySQL TEXT/BLOB charset distinction & NEWDECIMAL "
           "... ");
    /* UTF-8 charsetnr (e.g. 45 = utf8mb4, 33 = utf8mb3) -> CORM_TEXT */
    assert(corm_mysql_wire_type_to_corm(249, 45) == CORM_TEXT);
    assert(corm_mysql_wire_type_to_corm(250, 45) == CORM_TEXT);
    assert(corm_mysql_wire_type_to_corm(251, 45) == CORM_TEXT);
    assert(corm_mysql_wire_type_to_corm(252, 45) == CORM_TEXT);
    /* Binary charsetnr (63) -> CORM_BLOB */
    assert(corm_mysql_wire_type_to_corm(249, 63) == CORM_BLOB);
    assert(corm_mysql_wire_type_to_corm(250, 63) == CORM_BLOB);
    assert(corm_mysql_wire_type_to_corm(251, 63) == CORM_BLOB);
    assert(corm_mysql_wire_type_to_corm(252, 63) == CORM_BLOB);
    /* DECIMAL (0) & NEWDECIMAL (246) -> CORM_DOUBLE */
    assert(corm_mysql_wire_type_to_corm(0, 63) == CORM_DOUBLE);
    assert(corm_mysql_wire_type_to_corm(246, 63) == CORM_DOUBLE);
    /* DATETIME parts decomposition */
    unsigned int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    assert(corm_datetime_to_parts(1700000000LL, &y, &mo, &d, &h, &mi, &s));
    assert(y == 2023 && mo == 11 && d == 14 && h == 22 && mi == 13 && s == 20);
    assert(!corm_datetime_to_parts(INT64_MAX, &y, &mo, &d, &h, &mi, &s));
    printf("PASS\n");
}

static void
test_prod08_pg_oid_types(void)
{
    printf("  TEST: [PROD-08] PostgreSQL OID mapping includes NUMERIC(1700) & "
           "TIMESTAMPTZ ... ");
    assert(corm_pg_oid_to_corm_type(20) == CORM_INT64);
    assert(corm_pg_oid_to_corm_type(23) == CORM_INT64);
    assert(corm_pg_oid_to_corm_type(701) == CORM_DOUBLE);
    assert(corm_pg_oid_to_corm_type(1700) == CORM_DOUBLE);
    assert(corm_pg_oid_to_corm_type(16) == CORM_BOOL);
    assert(corm_pg_oid_to_corm_type(17) == CORM_BLOB);
    assert(corm_pg_oid_to_corm_type(1114) == CORM_DATETIME);
    assert(corm_pg_oid_to_corm_type(1184) == CORM_DATETIME);
    assert(corm_pg_oid_to_corm_type(114) == CORM_JSON);
    assert(corm_pg_oid_to_corm_type(3802) == CORM_JSON);
    assert(corm_pg_oid_to_corm_type(25) == CORM_TEXT);
    printf("PASS\n");
}

static void
test_prod09_pg_conninfo_and_locale_floats(void)
{
    printf("  TEST: [PROD-09] PG conninfo timeout/keepalives/UTF8 & float "
           "formatting ... ");
    char conninfo[1024];
    char err_buf[256];
    assert(
        corm_pg_build_conninfo_ex("u:pw@pg.local:5432/app?keepalives_idle=15&client_encoding=UTF8",
                                  4500,
                                  conninfo,
                                  sizeof(conninfo),
                                  err_buf,
                                  sizeof(err_buf)) == CORM_OK);
    assert(strstr(conninfo, "connect_timeout='5'") != NULL);
    assert(strstr(conninfo, "tcp_user_timeout='4500'") != NULL);
    assert(strstr(conninfo, "keepalives='1'") != NULL);
    assert(strstr(conninfo, "keepalives_idle='15'") != NULL);
    assert(strstr(conninfo, "client_encoding='UTF8'") != NULL);

    /* Ensure defaults apply when omitted */
    assert(corm_pg_build_conninfo_ex(
               "pg.local/db", 0, conninfo, sizeof(conninfo), err_buf, sizeof(err_buf)) == CORM_OK);
    assert(strstr(conninfo, "client_encoding='UTF8'") != NULL);
    assert(strstr(conninfo, "connect_timeout='30'") != NULL);

    /* Still reject unsafe parameters */
    assert(corm_pg_build_conninfo_ex("pg.local/db?options=-c+log_statement=all",
                                     0,
                                     conninfo,
                                     sizeof(conninfo),
                                     err_buf,
                                     sizeof(err_buf)) == CORM_ERR_TYPE);

    /* IEEE-754 round-trip precision + comma-locale safety */
    char fbuf[64];
    assert(corm_format_double_c(1.1234567890123456, fbuf, sizeof(fbuf)));
    assert(strcmp(fbuf, "1.1234567890123457") == 0 || strcmp(fbuf, "1.1234567890123456") == 0);
    bool   ok = false;
    double dv = corm_parse_double_c("123.45", &ok);
    assert(ok && dv > 123.449 && dv < 123.451);

    const char* old_loc = setlocale(LC_NUMERIC, NULL);
    char*       saved_loc = old_loc ? corm_strdup(old_loc) : NULL;
    if (setlocale(LC_NUMERIC, "de_DE.UTF-8") != NULL ||
        setlocale(LC_NUMERIC, "fr_FR.UTF-8") != NULL) {
        assert(corm_format_double_c(1.5, fbuf, sizeof(fbuf)));
        assert(strcmp(fbuf, "1.5") == 0);
        ok = false;
        dv = corm_parse_double_c("2.75", &ok);
        assert(ok && dv > 2.749 && dv < 2.751);
    }
    if (saved_loc) {
        setlocale(LC_NUMERIC, saved_loc);
        corm_free(saved_loc);
    }
    printf("PASS\n");
}

static char g_prod11_sql_log[4][128];
static int  g_prod11_sql_count = 0;

static corm_err_t
prod11_mock_open(corm_t* db, const char* dsn)
{
    (void)dsn;
    db->conn = &g_prod11_sql_count;
    return CORM_OK;
}

static corm_err_t
prod11_mock_close(corm_t* db)
{
    db->conn = NULL;
    return CORM_OK;
}

static corm_err_t
prod11_mock_begin(corm_t* db)
{
    (void)db;
    if (g_prod11_sql_count < 4) {
        snprintf(g_prod11_sql_log[g_prod11_sql_count++], 128, "BEGIN");
    }
    return CORM_OK;
}

static corm_err_t
prod11_mock_exec(corm_t* db, const char* sql, corm_value_t* params, int param_count)
{
    (void)db;
    (void)params;
    (void)param_count;
    if (g_prod11_sql_count < 4) {
        snprintf(g_prod11_sql_log[g_prod11_sql_count++], 128, "%s", sql ? sql : "");
    }
    return CORM_OK;
}

static corm_err_t
prod11_mock_tx_end(corm_t* db)
{
    (void)db;
    return CORM_OK;
}

static void
test_prod11_err_mapping_and_isolation(void)
{
    printf("  TEST: [PROD-11] Driver error mapping & cross-DB corm_set_isolation "
           "... ");
    /* SQLite mappings */
    assert(corm_map_sqlite_err(7) == CORM_ERR_NOMEM);
    assert(corm_map_sqlite_err(5) == CORM_ERR_BUSY);
    assert(corm_map_sqlite_err(6) == CORM_ERR_BUSY);
    assert(corm_map_sqlite_err(9) == CORM_ERR_TIMEOUT);
    assert(corm_map_sqlite_err(19 | (8 << 8)) == CORM_ERR_DUP);
    assert(corm_map_sqlite_err(19 | (6 << 8)) == CORM_ERR_DUP);
    assert(corm_map_sqlite_err(19 | (5 << 8)) == CORM_ERR_NOTNULL);
    assert(corm_map_sqlite_err(19 | (3 << 8)) == CORM_ERR_CONSTRAINT);

    /* MySQL mappings */
    assert(corm_map_mysql_err(1062) == CORM_ERR_DUP);
    assert(corm_map_mysql_err(1048) == CORM_ERR_NOTNULL);
    assert(corm_map_mysql_err(1452) == CORM_ERR_CONSTRAINT);
    assert(corm_map_mysql_err(1213) == CORM_ERR_BUSY);
    assert(corm_map_mysql_err(2006) == CORM_ERR_RESET);
    assert(corm_map_mysql_err(2013) == CORM_ERR_RESET);
    assert(corm_map_mysql_err(1045) == CORM_ERR_AUTH);
    assert(corm_map_mysql_err(3024) == CORM_ERR_TIMEOUT);

    /* PostgreSQL SQLSTATE mappings */
    assert(corm_map_pg_sqlstate("23505") == CORM_ERR_DUP);
    assert(corm_map_pg_sqlstate("23502") == CORM_ERR_NOTNULL);
    assert(corm_map_pg_sqlstate("23503") == CORM_ERR_CONSTRAINT);
    assert(corm_map_pg_sqlstate("40P01") == CORM_ERR_BUSY);
    assert(corm_map_pg_sqlstate("57014") == CORM_ERR_TIMEOUT);
    assert(corm_map_pg_sqlstate("08006") == CORM_ERR_RESET);
    assert(corm_map_pg_sqlstate("28P01") == CORM_ERR_AUTH);

    /* Cross-DB isolation consistency: PG defers until right after BEGIN; MySQL
   * rejects in-tx */
    corm_backend_t* orig_pg = corm_get_backend(CORM_BACKEND_POSTGRES);
    corm_backend_t  mock_pg = {
        CORM_BACKEND_HEADER,
         .name = "mock_pg",
         .type = CORM_BACKEND_POSTGRES,
         .open = prod11_mock_open,
         .close = prod11_mock_close,
         .begin = prod11_mock_begin,
         .commit = prod11_mock_tx_end,
         .rollback = prod11_mock_tx_end,
         .exec = prod11_mock_exec,
    };
    assert(corm_register_backend(CORM_BACKEND_POSTGRES, &mock_pg) == CORM_OK);
    g_prod11_sql_count = 0;
    corm_t* pgdb = NULL;
    assert(corm_open("postgres://u@127.0.0.1:5432/db", &pgdb) == CORM_OK);
    assert(corm_set_isolation(pgdb, CORM_ISOLATION_SERIALIZABLE) == CORM_OK);
    assert(g_prod11_sql_count == 0); /* Deferred until BEGIN so PG does not emit WARNING */
    assert(corm_begin(pgdb) == CORM_OK);
    assert(g_prod11_sql_count == 2);
    assert(strcmp(g_prod11_sql_log[0], "BEGIN") == 0);
    assert(strcmp(g_prod11_sql_log[1], "SET TRANSACTION ISOLATION LEVEL SERIALIZABLE") == 0);
    assert(corm_commit(pgdb) == CORM_OK);
    corm_close(pgdb);
    assert(corm_register_backend(CORM_BACKEND_POSTGRES, orig_pg) == CORM_OK);

    printf("PASS\n");
}

static void
test_sanitize_sql_edge_cases(void)
{
    printf("  TEST: corm_sanitize_sql dynamic sizing & dollar-quote edge cases "
           "... ");
    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.sanitize_errors = true;
    corm_t* db = NULL;
    assert(corm_open_with_config("sqlite3://:memory:", &cfg, &db) == CORM_OK);

    /* 1. Redacts single, double, and backtick quotes */
    assert(corm_exec(db,
                     "SELECT * FROM no_such_tbl_sec WHERE a='secret_pw' AND "
                     "b=\"secret_col\" AND c=`secret_id`") != CORM_OK);
    const corm_error_t* err = corm_get_error(db);
    assert(err && err->sql);
    assert(strstr(err->sql, "[REDACTED]") != NULL);
    assert(strstr(err->sql, "secret_pw") == NULL);
    assert(strstr(err->sql, "secret_col") == NULL);
    assert(strstr(err->sql, "secret_id") == NULL);

    /* 2. Many short literals (> 2*len + 16 expansion) still return non-NULL */
    assert(corm_exec(db,
                     "SELECT '','','','','','','','','','','','','','','','','','','','' "
                     "FROM no_such_tbl_sec") != CORM_OK);
    err = corm_get_error(db);
    assert(err && err->sql);
    assert(strstr(err->sql, "[REDACTED]") != NULL);

    /* 3. PostgreSQL $1 / $2 placeholders preserved intact */
    assert(corm_exec(db, "SELECT $1, $2 FROM no_such_tbl_sec WHERE a = $12") != CORM_OK);
    err = corm_get_error(db);
    assert(err && err->sql);
    assert(strstr(err->sql, "$1") != NULL);
    assert(strstr(err->sql, "$2") != NULL);
    assert(strstr(err->sql, "$12") != NULL);

    /* 4. Closed PostgreSQL dollar-quoted literals redacted */
    assert(corm_exec(db, "SELECT $tag$secret_val$tag$, $$topsecret$$ FROM no_such_tbl_sec") !=
           CORM_OK);
    err = corm_get_error(db);
    assert(err && err->sql);
    assert(strstr(err->sql, "secret_val") == NULL);
    assert(strstr(err->sql, "topsecret") == NULL);
    assert(strstr(err->sql, "[REDACTED]") != NULL);

    /* 5. Unterminated dollar-quote after many redacted quotes stays in bounds & redacts tail */
    assert(corm_exec(db,
                     "SELECT * FROM no_such_tbl_sec WHERE x IN "
                     "('','','','','','','','','','','','') AND y = $tag$secret_tail") != CORM_OK);
    err = corm_get_error(db);
    assert(err && err->sql);
    assert(strstr(err->sql, "[REDACTED]") != NULL);
    assert(strstr(err->sql, "secret_tail") == NULL);

    corm_close(db);
    printf("PASS\n");
}

static void
test_cov_err_str_and_sanitize_comments(void)
{
    printf("  TEST: corm_err_str all codes & corm_sanitize_sql comment/escape paths ... ");
    const corm_err_t all_codes[] = {
        CORM_OK,          CORM_ERR_GENERIC,   CORM_ERR_NOMEM,
        CORM_ERR_CONN,    CORM_ERR_AUTH,      CORM_ERR_RESET,
        CORM_ERR_CLOSED,  CORM_ERR_DSN,       CORM_ERR_QUERY,
        CORM_ERR_DUP,     CORM_ERR_NOTNULL,   CORM_ERR_CONSTRAINT,
        CORM_ERR_TIMEOUT, CORM_ERR_NOTFOUND,  CORM_ERR_MISMATCH,
        CORM_ERR_BACKEND, CORM_ERR_NOBACKEND, CORM_ERR_UNSUPPORTED,
        CORM_ERR_TYPE,    CORM_ERR_NULL,      CORM_ERR_BOUNDS,
        CORM_ERR_NESTED,  CORM_ERR_TX,        CORM_ERR_POOL,
        CORM_ERR_LOCK,    CORM_ERR_BUSY,      CORM_ERR_DRIVER,
        CORM_ERR_ABORTED,
    };
    for (size_t i = 0; i < sizeof(all_codes) / sizeof(all_codes[0]); i++) {
        const char* s = corm_err_string(all_codes[i]);
        assert(s != NULL && s[0] != '\0');
        assert(strcmp(s, "Unknown error") != 0);
    }
    assert(strcmp(corm_err_string((corm_err_t)9999), "Unknown error") == 0);

    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.sanitize_errors = true;
    corm_t* db = NULL;
    assert(corm_open_with_config("sqlite3://:memory:", &cfg, &db) == CORM_OK);

    /* Line comment, block comment, MySQL # comment, and backslash-escaped quotes */
    assert(corm_exec(db,
                     "SELECT * FROM no_such_tbl_c -- keep_line_comment\n"
                     "/* keep_block_comment */ # keep_hash_comment\n"
                     "WHERE a = 'sec\\'ret' AND b = \"dq\\\"secret\"") != CORM_OK);
    const corm_error_t* err = corm_get_error(db);
    assert(err && err->sql);
    assert(strstr(err->sql, "-- keep_line_comment") != NULL);
    assert(strstr(err->sql, "/* keep_block_comment */") != NULL);
    assert(strstr(err->sql, "# keep_hash_comment") != NULL);
    assert(strstr(err->sql, "sec\\'ret") == NULL);
    assert(strstr(err->sql, "dq\\\"secret") == NULL);
    assert(strstr(err->sql, "[REDACTED]") != NULL);

    /* Unterminated dollar-quote must redact trailing content rather than leaking it */
    assert(corm_exec(db, "SELECT * FROM no_such_tbl_d WHERE pwd = $$super_secret") != CORM_OK);
    err = corm_get_error(db);
    assert(err && err->sql);
    assert(strstr(err->sql, "super_secret") == NULL);
    assert(strstr(err->sql, "[REDACTED]") != NULL);

    corm_close(db);
    printf("PASS\n");
}

static void
test_cov_query_validate_set_and_clauses(void)
{
    printf("  TEST: query_validate set/where/having/order edge cases ... ");

    /* Valid SET / JOIN / GROUP / HAVING clauses including numeric literals */
    assert(corm_is_valid_set_expr("age = age + ?, name = ?"));
    assert(corm_is_valid_set_expr("views = views + 1, ratio = 0.5"));
    assert(corm_is_valid_set_expr("name = 'o''brien', a = \"x\""));
    assert(corm_is_valid_set_expr("`col_a` = ?, col_b = (col_b + ?) / ?"));

    /* Invalid / injection SET expressions (comments, backslash escapes, keywords) */
    assert(!corm_is_valid_set_expr(NULL));
    assert(!corm_is_valid_set_expr(""));
    assert(!corm_is_valid_set_expr("a = 1; DROP TABLE users"));
    assert(!corm_is_valid_set_expr("a = (SELECT 1 UNION SELECT 2)"));
    assert(!corm_is_valid_set_expr("a = (select 1 union select 2)"));
    assert(!corm_is_valid_set_expr("name = 'o\\'brien'"));
    assert(!corm_is_valid_set_expr("a = 1 -- comment"));
    assert(!corm_is_valid_set_expr("a = 1 /* comment"));
    assert(!corm_is_valid_set_expr("a = 1 # hash"));
    assert(!corm_is_valid_set_expr("a = 'unterminated"));
    assert(!corm_is_valid_set_expr("a = @bad_char"));

    char long_ident[140];
    memset(long_ident, 'a', 135);
    long_ident[135] = '\0';
    assert(!corm_is_valid_set_expr(long_ident));
    assert(!corm_is_valid_join_clause(long_ident));
    assert(!corm_is_valid_group_clause(long_ident));
    assert(!corm_is_valid_having_clause(long_ident));
    assert(!corm_is_valid_order_clause(long_ident));

    /* JOIN / GROUP / HAVING validation + SQL injection rejections */
    assert(corm_is_valid_join_clause(
        "orders o ON o.user_id = u.id AND o.kind = 'a''b' AND o.tier = 1"));
    assert(!corm_is_valid_join_clause("orders o ON o.id = u.id -- comment"));
    assert(!corm_is_valid_join_clause("orders o ON o.id = u.id /* open"));
    assert(!corm_is_valid_join_clause("orders o ON o.id = u.id # hash"));
    assert(!corm_is_valid_join_clause("orders o ON o.kind = 'a\\' or true -- '"));
    assert(!corm_is_valid_join_clause("orders o ON o.id = u.id union select 1"));
    assert(!corm_is_valid_join_clause("orders o ON o.tag = 'unclosed"));
    assert(!corm_is_valid_join_clause("orders o ON o.id = @bad"));

    assert(corm_is_valid_group_clause("u.dept, u.role, 1"));
    assert(!corm_is_valid_group_clause("u.dept /* cmt */, u.role"));
    assert(!corm_is_valid_group_clause("u.dept # hash\n"));
    assert(!corm_is_valid_group_clause("u.dept, 'a\\'b'"));
    assert(!corm_is_valid_group_clause("u.dept, 'unclosed"));
    assert(!corm_is_valid_group_clause("u.dept, @bad"));

    assert(corm_is_valid_having_clause("COUNT(*) > 5 AND SUM(x) >= ? AND MAX(y) = 'a''b'"));
    assert(!corm_is_valid_having_clause("COUNT(id) > ? -- line\n"));
    assert(!corm_is_valid_having_clause("SUM(x) >= ? # hash"));
    assert(!corm_is_valid_having_clause("MAX(y) = 'a\\'b'"));
    assert(!corm_is_valid_having_clause("COUNT(id) > 0 union select 1"));
    assert(!corm_is_valid_having_clause("COUNT(id) > 'unclosed"));
    assert(!corm_is_valid_having_clause("COUNT(id) > @bad"));

    /* MySQL backslash breakout smuggling inside ON CONFLICT action must be rejected */
    assert(!corm_is_valid_conflict_action("a = 'x\\', b = ', is_admin = 1 -- '"));

    printf("PASS\n");
}

static void
test_cov_cache_codec_expr_and_corrupt(void)
{
    printf("  TEST: cache_codec SHA-256 expr AST & corrupt wire decode ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    typedef struct {
        int64_t id;
        char    name[32];
    } cc_item_t;
    corm_field_t fields[] = {
        CORM_FIELD(cc_item_t, id, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
        CORM_FIELD(cc_item_t, name, CORM_STRING, 0, NULL),
    };
    corm_model_t model = {
        .table_name = "cc_items",
        .struct_size = sizeof(cc_item_t),
        .fields = fields,
        .field_count = 2,
        .primary_key = &fields[0],
    };

    const uint8_t blob_bytes[4] = {0xDE, 0xAD, 0xBE, 0xEF};
    corm_value_t  in_vals[2] = {
        {.type = CORM_INT64, .v.i = 10},
        {.type = CORM_INT64, .v.i = 20},
    };
    corm_expr_t* e1 = corm_expr_and(
        corm_expr_and(
            corm_expr_eq(corm_expr_column("id"), corm_expr_int(1)),
            corm_expr_and(corm_expr_gt(corm_expr_column("score"), corm_expr_double(3.5)),
                          corm_expr_eq(corm_expr_column("active"), corm_expr_bool(true)))),
        corm_expr_and(
            corm_expr_and(corm_expr_eq(corm_expr_column("raw"), corm_expr_blob(blob_bytes, 4)),
                          corm_expr_not(corm_expr_is_null(corm_expr_column("name")))),
            corm_expr_and(corm_expr_in(corm_expr_column("id"), in_vals, 2),
                          corm_expr_ne(corm_expr_column("tag"), corm_expr_null()))));

    corm_value_t  pa = {.type = CORM_STRING, .v.s = "a"};
    corm_value_t  pb = {.type = CORM_STRING, .v.s = "b"};
    corm_query_t* q1 = corm_query_new(db, &model);
    corm_query_where_expr(q1, e1);
    corm_query_where(q1, "name = ?");
    corm_query_bind(q1, pa);

    char h1[65] = {0};
    char h2[65] = {0};
    assert(corm_cache_hash_query_sha256(db, q1, h1));
    assert(strlen(h1) == 64);

    /* Changing bound param changes SHA-256 key */
    corm_query_t* q2 = corm_query_new(db, &model);
    corm_query_where_expr(q2, corm_expr_clone(e1));
    corm_query_where(q2, "name = ?");
    corm_query_bind(q2, pb);
    assert(corm_cache_hash_query_sha256(db, q2, h2));
    assert(strcmp(h1, h2) != 0);

    /* Deeply nested expression exceeding CORM_EXPR_MAX_DEPTH fails key hashing cleanly */
    corm_expr_t* deep = corm_expr_eq(corm_expr_column("id"), corm_expr_int(1));
    for (int i = 0; i < CORM_EXPR_MAX_DEPTH + 4; i++) {
        deep = corm_expr_not(deep);
    }
    corm_query_t* q_deep = corm_query_new(db, &model);
    q_deep->expr_where = deep;
    char h_deep[65] = {0};
    assert(!corm_cache_hash_query_sha256(db, q_deep, h_deep));

    /* Wire codec round-trip with all value types + truncated/corrupted inputs */
    corm_result_t* r = corm_result_new(7, 1);
    assert(r != NULL);
    r->column_names[0] = corm_strdup("c_null");
    r->column_names[1] = corm_strdup("c_int");
    r->column_names[2] = corm_strdup("c_dbl");
    r->column_names[3] = corm_strdup("c_bool");
    r->column_names[4] = corm_strdup("c_str");
    r->column_names[5] = corm_strdup("c_blob");
    r->column_names[6] = corm_strdup("c_dt");

    corm_value_t* rv = r->rows[0];
    rv[0].type = CORM_INT;
    rv[0].is_null = true;
    rv[1].type = CORM_INT64;
    rv[1].v.i = 42;
    rv[2].type = CORM_DOUBLE;
    rv[2].v.f = 2.75;
    rv[3].type = CORM_BOOL;
    rv[3].v.b = true;
    rv[4].type = CORM_STRING;
    rv[4].v.s = corm_strdup("hello");
    rv[5].type = CORM_BLOB;
    rv[5].v.blob.data = corm_malloc(4);
    memcpy(rv[5].v.blob.data, blob_bytes, 4);
    rv[5].v.blob.len = 4;
    rv[6].type = CORM_DATETIME;
    rv[6].v.i = 1700000000;

    uint8_t* wire = NULL;
    size_t   wire_len = 0;
    assert(corm_cache_result_encode(r, &wire, &wire_len));
    assert(wire != NULL && wire_len > 16);

    corm_result_t* decoded = NULL;
    assert(corm_cache_result_decode(wire, wire_len, &decoded) == CORM_OK);
    assert(decoded != NULL && decoded->row_count == 1 && decoded->column_count == 7);
    assert(corm_result_is_null(decoded, 0, 0));
    assert(corm_result_int(decoded, 0, 1) == 42);
    assert(corm_result_double(decoded, 0, 2) == 2.75);
    assert(corm_result_bool(decoded, 0, 3) == true);
    assert(strcmp(corm_result_string(decoded, 0, 4), "hello") == 0);
    corm_result_release(decoded);

    /* Every truncated prefix of a valid wire buffer must fail cleanly without crash/leak */
    for (size_t trunc = 0; trunc < wire_len; trunc++) {
        corm_result_t* bad = NULL;
        assert(corm_cache_result_decode(wire, trunc, &bad) != CORM_OK);
        assert(bad == NULL);
    }

    /* Corrupted magic header */
    wire[0] ^= 0xFF;
    corm_result_t* bad_magic = NULL;
    assert(corm_cache_result_decode(wire, wire_len, &bad_magic) != CORM_OK);
    assert(bad_magic == NULL);

    corm_free(wire);
    corm_result_release(r);
    corm_query_free(q_deep);
    corm_query_free(q2);
    corm_query_free(q1);
    corm_close(db);
    printf("PASS\n");
}

static void
test_sec77_sqlite_param_count_mismatch(void)
{
    printf("  TEST: [SEC-77] SQLite under-bind param count fail-closed ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_exec(db, "CREATE TABLE t77 (id INTEGER PRIMARY KEY, v TEXT)") == CORM_OK);

    /* Under-bind: placeholders exist but no params are supplied. Must fail
   * closed instead of silently binding SQL NULL (v is nullable, so the
   * silent-NULL insert would succeed and corrupt data invisibly). */
    assert(corm_exec_params(db, "INSERT INTO t77 (id, v) VALUES (?, ?)", NULL, 0) ==
           CORM_ERR_BOUNDS);
    assert(corm_exec_params(db, "INSERT INTO t77 (v) VALUES (?)", NULL, 0) == CORM_ERR_BOUNDS);

    corm_result_t* res = NULL;
    assert(corm_raw_params(db, "SELECT * FROM t77 WHERE id = ?", NULL, 0, &res) == CORM_ERR_BOUNDS);
    assert(res == NULL);

    /* The rejected calls must not have inserted silent NULL rows */
    assert(corm_raw(db, "SELECT COUNT(*) FROM t77", &res) == CORM_OK);
    assert(res != NULL && res->row_count == 1);
    assert(res->rows[0][0].v.i == 0);
    corm_result_release(res);

    /* Exact param count still executes normally */
    corm_value_t two[2] = {
        {.type = CORM_INT,    .v.i = 5   },
        {.type = CORM_STRING, .v.s = "ok"},
    };
    assert(corm_exec_params(db, "INSERT INTO t77 (id, v) VALUES (?, ?)", two, 2) == CORM_OK);
    assert(corm_raw(db, "SELECT COUNT(*) FROM t77", &res) == CORM_OK);
    assert(res->row_count == 1 && res->rows[0][0].v.i == 1);
    corm_result_release(res);

    /* Zero placeholders with zero params (DDL-style) still accepted */
    assert(corm_exec_params(db, "UPDATE t77 SET v = 'y'", NULL, 0) == CORM_OK);

    corm_close(db);
    printf("PASS\n");
}

static void
test_sec78_cache_codec_encode_bounds(void)
{
    printf("  TEST: [SEC-78] cache codec encode bounds symmetric with decode ... ");

    /* 1. cells = cols * rows over the 1048576 decode-side guard must not encode */
    corm_result_t* big = corm_result_new(1025, 1032);
    assert(big != NULL);
    for (int c = 0; c < big->column_count; c++) {
        big->rows[0][c].type = CORM_INT;
        big->rows[0][c].v.i   = c;
    }
    big->row_count = 1032;
    uint8_t* buf   = NULL;
    size_t   len   = 0;
    assert(!corm_cache_result_encode(big, &buf, &len));
    corm_result_release(big);

    /* 2. A single cell exceeding the 64MB encode byte budget must not encode */
    corm_result_t* huge = corm_result_new(1, 1);
    assert(huge != NULL);
    huge->column_names[0] = corm_strdup("bigcol");
    assert(huge->column_names[0] != NULL);
    size_t bigtext_len = ((size_t)64 << 20) + 4096;
    char*  bigtext     = corm_malloc(bigtext_len);
    assert(bigtext != NULL);
    memset(bigtext, 'x', bigtext_len);
    bigtext[bigtext_len - 1] = '\0';
    huge->rows[0][0].type    = CORM_TEXT;
    /* Ownership stays with this test: NULL the pointer before release so the
     * result destructor does not free the string we allocated. */
    huge->rows[0][0].is_null = 0;
    huge->rows[0][0].v.s     = bigtext;
    assert(!corm_cache_result_encode(huge, &buf, &len));
    huge->rows[0][0].v.s = NULL;
    corm_free(bigtext);
    corm_result_release(huge);

    /* 3. Small result round-trips through encode/decode unchanged */
    corm_result_t* small = corm_result_new(1, 1);
    assert(small != NULL);
    small->column_names[0] = corm_strdup("greeting");
    assert(small->column_names[0] != NULL);
    small->rows[0][0].type = CORM_TEXT;
    small->rows[0][0].v.s   = corm_strdup("hello");
    assert(small->rows[0][0].v.s != NULL);
    uint8_t* sbuf           = NULL;
    size_t   slen           = 0;
    assert(corm_cache_result_encode(small, &sbuf, &slen));
    corm_result_t* back = NULL;
    assert(corm_cache_result_decode(sbuf, slen, &back) == CORM_OK);
    assert(back != NULL && back->row_count == 1 && back->column_count == 1);
    assert(strcmp(back->column_names[0], "greeting") == 0);
    assert(back->rows[0][0].type == CORM_TEXT);
    assert(strcmp(back->rows[0][0].v.s, "hello") == 0);
    corm_result_release(back);
    corm_free(sbuf);
    corm_result_release(small);

    printf("PASS\n");
}

/* ── SEC-79: isolation-level apply failure must poison the handle when the
 * backend exposes no rollback (fail-closed: a half-opened server-side tx
 * must never be handed back to the pool). ─────────────────────────────── */

static corm_err_t
sec79_mock_open(corm_t* db, const char* dsn)
{
    (void)dsn;
    static char sec79_conn;
    db->conn = &sec79_conn;
    return CORM_OK;
}

static corm_err_t
sec79_mock_close(corm_t* db)
{
    db->conn = NULL;
    return CORM_OK;
}

static corm_err_t
sec79_mock_begin(corm_t* db)
{
    (void)db;
    return CORM_OK;
}

static corm_err_t
sec79_mock_commit(corm_t* db)
{
    (void)db;
    return CORM_OK;
}

static corm_err_t
sec79_mock_exec(corm_t* db, const char* sql, corm_value_t* params, int param_count)
{
    (void)db;
    (void)params;
    (void)param_count;
    if (strncmp(sql, "SET TRANSACTION", 15) == 0) {
        return CORM_ERR_BACKEND;
    }
    return CORM_OK;
}

static void
test_sec79_isolation_failure_poisons_without_rollback(void)
{
    printf("  TEST: [SEC-79] isolation apply failure poisons handle without rollback ... ");

    corm_backend_t* orig_pg = corm_get_backend(CORM_BACKEND_POSTGRES);
    assert(orig_pg != NULL);
    corm_backend_t sec79_mock = {
        CORM_BACKEND_HEADER,
        .name = "sec79_pg",
        .type = CORM_BACKEND_POSTGRES,
        .open = sec79_mock_open,
        .close = sec79_mock_close,
        .begin = sec79_mock_begin,
        .commit = sec79_mock_commit,
        .rollback = NULL, /* the gap: nothing can undo the opened server tx */
        .exec = sec79_mock_exec,
    };
    assert(corm_register_backend(CORM_BACKEND_POSTGRES, &sec79_mock) == CORM_OK);

    corm_t* db = NULL;
    assert(corm_open("postgres://u@127.0.0.1:5432/db", &db) == CORM_OK);
    assert(corm_set_isolation(db, CORM_ISOLATION_SERIALIZABLE) == CORM_OK);
    assert(db->has_pending_isolation == 1);

    /* corm_begin: SET TRANSACTION fails, rollback==NULL -> handler must be
     * poisoned so pool release discards it instead of recycling. */
    corm_err_t e1 = corm_begin(db);
    assert(e1 != CORM_OK);
    assert(db->tx_depth == 0);
    assert(db->tx_poisoned == 1);

    /* corm_tx_begin takes the same path. */
    db->tx_poisoned         = 0;
    db->has_pending_isolation = 1;
    db->pending_isolation   = CORM_ISOLATION_SERIALIZABLE;
    corm_tx_t* tx            = NULL;
    corm_err_t  e2           = corm_tx_begin(db, &tx);
    assert(e2 != CORM_OK);
    assert(db->tx_poisoned == 1);
    assert(tx == NULL);

    corm_close(db);
    assert(corm_register_backend(CORM_BACKEND_POSTGRES, orig_pg) == CORM_OK);
    printf("PASS\n");
}

int
main(void)
{
    printf("Running CORM Security Regression Tests:\n");
    corm_init();

    test_sec03_mysql_escape_ident();
    test_sec04_redis_tls_flag();
    test_sec05_pg_dsn_sslmode();
    test_sec06_cache_decode_oom_dos();
    test_sec07_type_confusion_guards();
    test_sec10_strbuf_overflow();
    test_sec11_quoted_ident_escaping();
    test_sec12_identifier_validation();
    test_sec13_sqlite_pragma_table_info();
    test_sec14_mongo_like_redos();
    test_sec15_sha256_cache_key_and_bounds();
    test_sec19_blob_oom_no_invalid_free();
    test_sec21_describe_allocator_consistency();
    test_sec22_dsn_at_password_and_scrub();
    test_sec24_expr_max_depth();
    test_sec27_sqlite_bind_checks();
    test_sec28_nonfinite_float_rejection();
    test_sec29_placeholder_scanner();
    test_sec30_result_decode_zero_cols();
    test_sec31_preload_union_type_confusion();
    test_sec33_find_all_bounds();
    test_sec34_mysql_param_count_mismatch();
    test_sec35_datetime_to_iso_bounds();
    test_sec36_is_null_param_safety();
    test_sec37_result_release_pointer_ub();
    test_sec42_shared_handle_concurrency();
    test_sec44_backend_blob_bounds();
    test_sec45_fail_closed_where_builder();
    test_sec46_mongo_fail_closed_filter();
    test_sec47_clause_validation();
    test_sec48_ddl_default_and_fk_validation();
    test_sec49_mongo_identifier_validation();
    test_sec50_dsn_authority_and_zeroing();
    test_sec51_mysql_tls_dsn();
    test_sec53_redis_keyspace_separation();
    test_sec56_negative_limit_offset();
    test_sec57_expr_bound_count();
    test_sec58_having_and_dialect_scanner();
    test_sec59_savepoint_validation();
    test_sec60_backend_escape_safety();
    test_sec61_mysql_timeout_rounding();
    test_sec62_sqlite_row_oom();
    test_sec63_tx_error_no_wedge();
    test_sec64_dialect_and_datetime();
    test_sec68_hash_guards();
    test_sec70_null_guards();
    test_sec74_tx_lifecycle_and_elapsed();
    test_sec75_core_edge_cases();
    test_sec76_dsn_ipv6_port_and_mongo_regex();
    test_sec77_sqlite_param_count_mismatch();
    test_sec78_cache_codec_encode_bounds();
    test_sec79_isolation_failure_poisons_without_rollback();
    test_prod06_mysql_wire_types();
    test_prod08_pg_oid_types();
    test_prod09_pg_conninfo_and_locale_floats();
    test_prod11_err_mapping_and_isolation();
    test_sanitize_sql_edge_cases();
    test_cov_err_str_and_sanitize_comments();
    test_cov_query_validate_set_and_clauses();
    test_cov_cache_codec_expr_and_corrupt();

    printf("All security tests passed!\n");
    return 0;
}
