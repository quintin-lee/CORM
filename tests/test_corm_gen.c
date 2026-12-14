#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

static char g_gen_path[1024];

/* Locate the corm-gen binary: $CORM_GEN wins, else <exe_dir>/../corm-gen
 * (ctest lays out <build>/tests/test_corm_gen next to <build>/corm-gen). */
static const char*
gen_path(void)
{
    if (g_gen_path[0] != '\0') {
        return g_gen_path;
    }
    const char* env = getenv("CORM_GEN");
    if (env != NULL && env[0] != '\0') {
        snprintf(g_gen_path, sizeof(g_gen_path), "%s", env);
        return g_gen_path;
    }
    bool have_exe = false;
#ifdef __APPLE__
    char     raw_exe[PATH_MAX];
    uint32_t sz = (uint32_t)sizeof(raw_exe);
    if (_NSGetExecutablePath(raw_exe, &sz) == 0) {
        char resolved[PATH_MAX];
        if (realpath(raw_exe, resolved) != NULL) {
            snprintf(g_gen_path, sizeof(g_gen_path) - 16, "%s", resolved);
        } else {
            snprintf(g_gen_path, sizeof(g_gen_path) - 16, "%s", raw_exe);
        }
        have_exe = true;
    }
#else
    ssize_t n = readlink("/proc/self/exe", g_gen_path, sizeof(g_gen_path) - 16);
    if (n > 0) {
        g_gen_path[n] = '\0';
        have_exe = true;
    }
#endif
    if (have_exe) {
        char* slash = strrchr(g_gen_path, '/');
        if (slash != NULL) {
            *slash = '\0';
            slash = strrchr(g_gen_path, '/');
            if (slash != NULL) {
                snprintf(slash, sizeof(g_gen_path) - (size_t)(slash - g_gen_path), "/corm-gen");
                return g_gen_path;
            }
        }
    }
    snprintf(g_gen_path, sizeof(g_gen_path), "corm-gen");
    return g_gen_path;
}

static int failures = 0;

#define ASSERT(cond, msg)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL: %s\n", msg);                                                    \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)
#define TEST(name)                                                                                 \
    printf("  TEST: %-55s", #name);                                                                \
    fflush(stdout);

static int g_sql_seq = 0;

static int
run_gen_file(const char* sql_path, const char* out_dir)
{
    char cmd[2048];
    snprintf(
        cmd, sizeof(cmd), "%s --sql %s --output %s 2>/dev/null", gen_path(), sql_path, out_dir);
    return system(cmd);
}

static int
run_gen(const char* sql, const char* out_dir, const char* prefix)
{
    char path[512];
    snprintf(path, sizeof(path), "/tmp/corm_gen_%ld_%d.sql", (long)getpid(), g_sql_seq++);
    FILE* f = fopen(path, "w");
    if (!f) {
        return -1;
    }
    fprintf(f, "%s", sql);
    fclose(f);
    char cmd[2048];
    if (prefix) {
        snprintf(cmd,
                 sizeof(cmd),
                 "%s --sql %s --output %s --prefix %s 2>/dev/null",
                 gen_path(),
                 path,
                 out_dir,
                 prefix);
    } else {
        snprintf(
            cmd, sizeof(cmd), "%s --sql %s --output %s 2>/dev/null", gen_path(), path, out_dir);
    }
    int rc = system(cmd);
    remove(path);
    return rc;
}

static char*
read_file(const char* path)
{
    FILE* f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    size_t cap = 4096;
    size_t len = 0;
    char*  buf = malloc(cap);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    for (;;) {
        if (len == cap - 1) {
            cap *= 2;
            char* nb = realloc(buf, cap);
            if (!nb) {
                free(buf);
                fclose(f);
                return NULL;
            }
            buf = nb;
        }
        size_t chunk = fread(buf + len, 1, (cap - 1) - len, f);
        len += chunk;
        if (chunk == 0) {
            break;
        }
    }
    buf[len] = '\0';
    fclose(f);
    return buf;
}

static int
file_exists(const char* p)
{
    struct stat s;
    return stat(p, &s) == 0;
}

int
main(void)
{
    printf("=== CORM Gen Tests ===\n\n");

    TEST("SQL: INTEGER PRIMARY KEY AUTOINCREMENT");
    {
        const char* sql =
            "CREATE TABLE items (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL);\n";
        system("rm -rf /tmp/cg_t1");
        ASSERT(run_gen(sql, "/tmp/cg_t1", NULL) == 0, "gen failed");
        char* h = read_file("/tmp/cg_t1/items.h");
        char* c = read_file("/tmp/cg_t1/items.c");
        ASSERT(h != NULL && c != NULL, "items.h/c missing");
        if (h != NULL && c != NULL) {
            ASSERT(strstr(h, "extern corm_field_t Items_fields[];") != NULL,
                   "missing extern Items_fields in header");
            ASSERT(strstr(c, "CORM_FIELD(Items, id, CORM_INT") != NULL, "missing CORM_INT for id");
            ASSERT(strstr(c, "CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC") != NULL,
                   "missing PK|AUTOINC flags");
        }
        free(h);
        free(c);
        printf("PASS\n");
    }

    TEST("SQL: TEXT NOT NULL");
    {
        const char* sql =
            "CREATE TABLE users (id INTEGER PRIMARY KEY AUTOINCREMENT, email TEXT NOT NULL);\n";
        system("rm -rf /tmp/cg_t2");
        ASSERT(run_gen(sql, "/tmp/cg_t2", NULL) == 0, "gen failed");
        char* c = read_file("/tmp/cg_t2/users.c");
        ASSERT(c != NULL, "users.c missing");
        if (c != NULL) {
            ASSERT(strstr(c, "CORM_FIELD(Users, email, CORM_TEXT") != NULL,
                   "missing CORM_TEXT for email");
            ASSERT(strstr(c, "CORM_FLAG_NOT_NULL") != NULL, "missing NOT NULL flag");
        }
        free(c);
        printf("PASS\n");
    }

    TEST("SQL: TEXT DEFAULT 'pending'");
    {
        const char* sql = "CREATE TABLE orders (id INTEGER PRIMARY KEY AUTOINCREMENT, status TEXT "
                          "NOT NULL DEFAULT 'pending');\n";
        system("rm -rf /tmp/cg_t3");
        ASSERT(run_gen(sql, "/tmp/cg_t3", NULL) == 0, "gen failed");
        char* c = read_file("/tmp/cg_t3/orders.c");
        ASSERT(c != NULL, "orders.c missing");
        if (c != NULL) {
            ASSERT(strstr(c, "\"'pending'\"") != NULL, "missing quoted string default");
        }
        free(c);
        printf("PASS\n");
    }

    TEST("SQL: BOOLEAN DEFAULT 1");
    {
        const char* sql = "CREATE TABLE flags (id INTEGER PRIMARY KEY AUTOINCREMENT, active "
                          "BOOLEAN DEFAULT 1);\n";
        system("rm -rf /tmp/cg_t4");
        ASSERT(run_gen(sql, "/tmp/cg_t4", NULL) == 0, "gen failed");
        char* c = read_file("/tmp/cg_t4/flags.c");
        ASSERT(c != NULL, "flags.c missing");
        if (c != NULL) {
            ASSERT(strstr(c, "\"1\"") != NULL, "missing numeric default");
        }
        free(c);
        printf("PASS\n");
    }

    TEST("SQL: DOUBLE type mapping");
    {
        const char* sql =
            "CREATE TABLE prices (id INTEGER PRIMARY KEY AUTOINCREMENT, amount DOUBLE NOT NULL);\n";
        system("rm -rf /tmp/cg_t5");
        ASSERT(run_gen(sql, "/tmp/cg_t5", NULL) == 0, "gen failed");
        char* h = read_file("/tmp/cg_t5/prices.h");
        char* c = read_file("/tmp/cg_t5/prices.c");
        ASSERT(h != NULL && c != NULL, "prices.h/c missing");
        if (h != NULL && c != NULL) {
            ASSERT(strstr(h, "double") != NULL, "missing double type");
            ASSERT(strstr(c, "CORM_DOUBLE") != NULL, "missing CORM_DOUBLE");
        }
        free(h);
        free(c);
        printf("PASS\n");
    }

    TEST("SQL: DATETIME type mapping");
    {
        const char* sql = "CREATE TABLE events (id INTEGER PRIMARY KEY AUTOINCREMENT, created "
                          "DATETIME NOT NULL);\n";
        system("rm -rf /tmp/cg_t6");
        ASSERT(run_gen(sql, "/tmp/cg_t6", NULL) == 0, "gen failed");
        char* h = read_file("/tmp/cg_t6/events.h");
        char* c = read_file("/tmp/cg_t6/events.c");
        ASSERT(h != NULL && c != NULL, "events.h/c missing");
        if (h != NULL && c != NULL) {
            ASSERT(strstr(h, "int64_t") != NULL, "missing int64_t");
            ASSERT(strstr(c, "CORM_DATETIME") != NULL, "missing CORM_DATETIME");
        }
        free(h);
        free(c);
        printf("PASS\n");
    }

    TEST("SQL: multiple tables generate multiple files");
    {
        const char* sql =
            "CREATE TABLE authors (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL);\n"
            "CREATE TABLE books (id INTEGER PRIMARY KEY AUTOINCREMENT, author_id INTEGER NOT NULL, "
            "title TEXT NOT NULL);\n";
        system("rm -rf /tmp/cg_t7");
        ASSERT(run_gen(sql, "/tmp/cg_t7", NULL) == 0, "gen failed");
        ASSERT(file_exists("/tmp/cg_t7/authors.h"), "authors.h missing");
        ASSERT(file_exists("/tmp/cg_t7/authors.c"), "authors.c missing");
        ASSERT(file_exists("/tmp/cg_t7/books.h"), "books.h missing");
        ASSERT(file_exists("/tmp/cg_t7/books.c"), "books.c missing");
        printf("PASS\n");
    }

    TEST("SQL: --prefix option");
    {
        const char* sql =
            "CREATE TABLE products (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL);\n";
        system("rm -rf /tmp/cg_t8");
        ASSERT(run_gen(sql, "/tmp/cg_t8", "p_") == 0, "gen failed");
        ASSERT(file_exists("/tmp/cg_t8/p_products.h"), "p_products.h missing");
        char* h = read_file("/tmp/cg_t8/p_products.h");
        ASSERT(h != NULL, "p_products.h missing");
        if (h != NULL) {
            ASSERT(strstr(h, "P_products") != NULL, "missing P_products struct name");
        }
        free(h);
        printf("PASS\n");
    }

    TEST("SQL: VARCHAR(N) maps to char[N] + CORM_STRING");
    {
        const char* sql = "CREATE TABLE config (key VARCHAR(128) NOT NULL, value TEXT);\n";
        system("rm -rf /tmp/cg_t10");
        ASSERT(run_gen(sql, "/tmp/cg_t10", NULL) == 0, "gen failed");
        char* h = read_file("/tmp/cg_t10/config.h");
        char* c = read_file("/tmp/cg_t10/config.c");
        ASSERT(h != NULL && c != NULL, "config.h/c missing");
        if (h != NULL && c != NULL) {
            ASSERT(strstr(h, "key[128]") != NULL, "missing VARCHAR(128) -> key[128]");
            ASSERT(strstr(c, "CORM_STRING") != NULL, "missing CORM_STRING for VARCHAR");
            ASSERT(strstr(h, "char*") != NULL && strstr(h, "value;") != NULL,
                   "missing TEXT -> char* value");
            ASSERT(strstr(c, "CORM_TEXT") != NULL, "missing CORM_TEXT for value");
        }
        free(h);
        free(c);
        printf("PASS\n");
    }

    TEST("SQL: table-level PRIMARY KEY (composite)");
    {
        const char* sql =
            "CREATE TABLE order_items (order_id INTEGER NOT NULL, product_id INTEGER NOT NULL, "
            "quantity INTEGER NOT NULL DEFAULT 1, PRIMARY KEY (order_id, product_id));\n";
        system("rm -rf /tmp/cg_t11");
        ASSERT(run_gen(sql, "/tmp/cg_t11", NULL) == 0, "gen failed");
        char* h = read_file("/tmp/cg_t11/order_items.h");
        ASSERT(h != NULL, "order_items.h missing");
        if (h != NULL) {
            ASSERT(strstr(h, "order_id") != NULL, "missing order_id field");
            ASSERT(strstr(h, "product_id") != NULL, "missing product_id field");
        }
        free(h);
        printf("PASS\n");
    }

    TEST("SQL: IF NOT EXISTS, BIGINT, BLOB, all flags, bare NULL default, compiles");
    {
        const char* sql = "CREATE TABLE IF NOT EXISTS all_types ("
                          "id INTEGER PRIMARY KEY AUTOINCREMENT NOT NULL UNIQUE, "
                          "big_id BIGINT NOT NULL, "
                          "payload BLOB, "
                          "note TEXT, "
                          "flag BOOLEAN DEFAULT 1"
                          ");\n";
        system("rm -rf /tmp/cg_t12");
        ASSERT(run_gen(sql, "/tmp/cg_t12", NULL) == 0, "gen failed");
        char* h = read_file("/tmp/cg_t12/all_types.h");
        char* c = read_file("/tmp/cg_t12/all_types.c");
        ASSERT(h != NULL && c != NULL, "all_types.h/c missing");
        if (h != NULL && c != NULL) {
            ASSERT(strstr(c, "CORM_INT64") != NULL, "missing CORM_INT64 for BIGINT");
            ASSERT(strstr(c, "CORM_BLOB") != NULL && strstr(h, "payload[256]") != NULL,
                   "missing fixed-size BLOB buffer");
            ASSERT(strstr(c,
                          "CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC | CORM_FLAG_NOT_NULL | "
                          "CORM_FLAG_UNIQUE") != NULL,
                   "missing all 4 flags");
            ASSERT(strstr(c, ", NULL),") != NULL, "missing bare NULL default");
            ASSERT(strstr(c, "\"NULL\"") == NULL, "unexpected quoted NULL default");
        }
        free(h);
        free(c);
#ifdef CORM_SOURCE_DIR
        char ccmd[2048];
        snprintf(ccmd,
                 sizeof(ccmd),
                 "cc -Wall -Wextra -Werror -I%s/include -I/tmp/cg_t12 -c "
                 "/tmp/cg_t12/all_types.c -o /tmp/cg_t12/all_types.o",
                 CORM_SOURCE_DIR);
        ASSERT(system(ccmd) == 0, "generated code failed to compile cleanly");
#endif
        printf("PASS\n");
    }

    TEST("SEC-25: reject unsafe table/column/prefix and escape defaults");
    {
        system("rm -rf /tmp/cg_sec25");
        ASSERT(run_gen("CREATE TABLE \"../evil\" (id INTEGER PRIMARY KEY);\n",
                       "/tmp/cg_sec25",
                       NULL) != 0,
               "table path traversal should fail");
        ASSERT(!file_exists("/tmp/evil.h"), "path traversal wrote /tmp/evil.h");

        ASSERT(run_gen("CREATE TABLE badcol (\"a;b\" INTEGER PRIMARY KEY);\n",
                       "/tmp/cg_sec25",
                       NULL) != 0,
               "unsafe column ident should fail");

        ASSERT(run_gen("CREATE TABLE good (id INTEGER PRIMARY KEY);\n", "/tmp/cg_sec25", "../p_") !=
                   0,
               "unsafe prefix should fail");

        const char* esc_sql = "CREATE TABLE sec25_t ("
                              "id INTEGER PRIMARY KEY AUTOINCREMENT, "
                              "note TEXT NOT NULL DEFAULT '\"); int hacked=1; \"'"
                              ");\n";
        ASSERT(run_gen(esc_sql, "/tmp/cg_sec25", NULL) == 0, "escaped default gen failed");
        char* c = read_file("/tmp/cg_sec25/sec25_t.c");
        ASSERT(c != NULL, "sec25_t.c missing");
        if (c != NULL) {
            ASSERT(strstr(c, "\\\"); int hacked=1; \\\"") != NULL,
                   "quotes inside default_val were not C-escaped");
        }
        free(c);
#ifdef CORM_SOURCE_DIR
        char ccmd[2048];
        snprintf(ccmd,
                 sizeof(ccmd),
                 "cc -Wall -Wextra -Werror -I%s/include -I/tmp/cg_sec25 -c "
                 "/tmp/cg_sec25/sec25_t.c -o /tmp/cg_sec25/sec25_t.o",
                 CORM_SOURCE_DIR);
        ASSERT(system(ccmd) == 0, "generated escaped default failed to compile");
#endif
        printf("PASS\n");
    }

    TEST("[SEC-66] composite UNIQUE(...) constraint & O_NOFOLLOW symlink defense");
    {
        const char* u_sql =
            "CREATE TABLE sec66_t (id INTEGER PRIMARY KEY, a TEXT, b TEXT, UNIQUE (a, b));\n";
        system("rm -rf /tmp/cg_sec66");
        ASSERT(run_gen(u_sql, "/tmp/cg_sec66", NULL) == 0,
               "composite UNIQUE(a, b) generation failed");
        char* uh = read_file("/tmp/cg_sec66/sec66_t.h");
        ASSERT(uh != NULL, "sec66_t.h missing");
        free(uh);

        /* Pre-seeded symlink output path must be refused via O_NOFOLLOW */
        system("rm -rf /tmp/cg_sec66_sym /tmp/cg_sec66_target");
        system("mkdir -p /tmp/cg_sec66_sym");
        FILE* tf = fopen("/tmp/cg_sec66_target", "w");
        if (tf) {
            fputs("DO_NOT_OVERWRITE", tf);
            fclose(tf);
        }
        system("ln -s /tmp/cg_sec66_target /tmp/cg_sec66_sym/sec66_t.h");
        ASSERT(run_gen("CREATE TABLE sec66_t (id INTEGER PRIMARY KEY);\n",
                       "/tmp/cg_sec66_sym",
                       NULL) != 0,
               "symlink output path must fail");
        char* chk = read_file("/tmp/cg_sec66_target");
        ASSERT(chk != NULL && strcmp(chk, "DO_NOT_OVERWRITE") == 0,
               "symlink target was overwritten!");
        free(chk);
        printf("PASS\n");
    }

    TEST("[SEC-76] octal default escape & strict VARCHAR length check");
    {
        /* SQL default containing '\x01' + 'a' must be emitted as '\001a' (octal), not '\x01a' */
        const char* o_sql = "CREATE TABLE sec76_t (id INTEGER PRIMARY KEY, bad_v VARCHAR(16abc), "
                            "ctrl TEXT DEFAULT '\x01"
                            "a');\n";
        system("rm -rf /tmp/cg_sec76");
        ASSERT(run_gen(o_sql, "/tmp/cg_sec76", NULL) == 0, "SEC-76 codegen failed");
        char* h = read_file("/tmp/cg_sec76/sec76_t.h");
        char* c = read_file("/tmp/cg_sec76/sec76_t.c");
        ASSERT(h != NULL && c != NULL, "sec76_t.h/c missing");
        if (h != NULL && c != NULL) {
            /* Invalid VARCHAR(16abc) must degrade safely to char* (TEXT), not fixed array */
            ASSERT(strstr(h, "char*") != NULL && strstr(h, "bad_v;") != NULL,
                   "invalid VARCHAR(16abc) produced fixed array");
            /* Control byte 0x01 followed by 'a' must use 3-digit octal \001 */
            ASSERT(strstr(c, "\\001a") != NULL && strstr(c, "\\x01a") == NULL,
                   "control byte used greedy \\x01 escape before hex digit");
        }
        free(h);
        free(c);
#ifdef CORM_SOURCE_DIR
        char ccmd[2048];
        snprintf(ccmd,
                 sizeof(ccmd),
                 "cc -Wall -Wextra -Werror -I%s/include -I/tmp/cg_sec76 -c "
                 "/tmp/cg_sec76/sec76_t.c -o /tmp/cg_sec76/sec76_t.o",
                 CORM_SOURCE_DIR);
        ASSERT(system(ccmd) == 0, "generated SEC-76 code failed to compile");
#endif
        printf("PASS\n");
    }

    TEST("PROD-26: comments inside strings, backticks, CONSTRAINT PK, '' default, CHECK");
    {
        const char* p26_sql = "CREATE  TABLE IF  NOT  EXISTS `p26_docs` (\n"
                              "  `id` INTEGER PRIMARY KEY AUTOINCREMENT,\n"
                              "  `url` TEXT DEFAULT 'http://x.test/--keep/*comment*/',\n"
                              "  `note` TEXT DEFAULT 'it''s ok',\n"
                              "  `status` TEXT CHECK (status IN ('open', 'closed')) NOT  NULL,\n"
                              "  `key_a` INT NOT NULL,\n"
                              "  `key_b` INT NOT NULL,\n"
                              "  CONSTRAINT pk_p26 PRIMARY  KEY (`key_a`, `key_b`),\n"
                              "  CONSTRAINT uq_url UNIQUE (`url`)\n"
                              ");\n";
        char        outd[128];
        snprintf(outd, sizeof(outd), "/tmp/cg_p26_%ld", (long)getpid());
        char rmcmd[160];
        snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", outd);
        system(rmcmd);
        ASSERT(run_gen(p26_sql, outd, NULL) == 0, "PROD-26 gen failed");
        char hpath[256];
        snprintf(hpath, sizeof(hpath), "%s/p26_docs.h", outd);
        char cpath[256];
        snprintf(cpath, sizeof(cpath), "%s/p26_docs.c", outd);
        char* h = read_file(hpath);
        char* c = read_file(cpath);
        ASSERT(h != NULL && c != NULL, "p26_docs.h/c missing");
        if (h != NULL && c != NULL) {
            ASSERT(strstr(c, "http://x.test/--keep/*comment*/") != NULL,
                   "comment markers inside string literal were stripped");
            ASSERT(strstr(c, "it''s ok") != NULL, "escaped single quote in default lost");
            ASSERT(strstr(c, "key_a") != NULL && strstr(c, "CORM_FLAG_PRIMARY") != NULL,
                   "CONSTRAINT PRIMARY KEY columns not marked PK");
            ASSERT(strstr(c, "CORM_FLAG_UNIQUE") != NULL,
                   "CONSTRAINT UNIQUE single column not marked UNIQUE");
            ASSERT(strstr(c, "CORM_FIELD(P26_docs, status, CORM_TEXT, CORM_FLAG_NOT_NULL") != NULL,
                   "CHECK(...) with comma interfered with NOT NULL");
            ASSERT(strstr(c, ".primary_key_count = 3") != NULL ||
                       strstr(c, ".primary_keys") != NULL,
                   "composite PK metadata missing");
        }
        free(h);
        free(c);
        system(rmcmd);
        printf("PASS\n");
    }

    TEST("PROD-27: multi-TU link, composite PKs, BIGINT/JSONB/NUMERIC/UUID, C keyword");
    {
        const char* p27_sql = "CREATE TABLE p27_recs (\n"
                              "  tenant_id BIGSERIAL NOT NULL,\n"
                              "  item_id UUID NOT NULL,\n"
                              "  amount NUMERIC(10,2),\n"
                              "  meta JSONB,\n"
                              "  default TEXT NOT NULL,\n"
                              "  PRIMARY KEY (tenant_id, item_id)\n"
                              ");\n";
        char        outd[128];
        snprintf(outd, sizeof(outd), "/tmp/cg_p27_%ld", (long)getpid());
        char rmcmd[160];
        snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", outd);
        system(rmcmd);
        ASSERT(run_gen(p27_sql, outd, NULL) == 0, "PROD-27 gen failed");

        char hpath[256], cpath[256];
        snprintf(hpath, sizeof(hpath), "%s/p27_recs.h", outd);
        snprintf(cpath, sizeof(cpath), "%s/p27_recs.c", outd);
        char* h = read_file(hpath);
        char* c = read_file(cpath);
        ASSERT(h != NULL && c != NULL, "p27_recs.h/c missing");
        if (h && c) {
            ASSERT(strstr(h, "item_id[37]") != NULL, "UUID did not map to char[37]");
            ASSERT(strstr(h, "default_;") != NULL, "C keyword column not escaped in struct");
            ASSERT(strstr(c, "CORM_DOUBLE") != NULL, "NUMERIC did not map to CORM_DOUBLE");
            ASSERT(strstr(c, "CORM_JSONB") != NULL, "JSONB did not map to CORM_JSONB");
            ASSERT(strstr(c, "CORM_INT64") != NULL, "BIGSERIAL did not map to CORM_INT64");
            ASSERT(strstr(c, ".name = \"default\"") != NULL, "keyword field .name wrong");
            ASSERT(strstr(c, ".primary_key_count = 2") != NULL, "composite PK count != 2");
        }
        free(h);
        free(c);

#ifdef CORM_SOURCE_DIR
        /* Multi-TU compilation & linking check with -Werror (no unused static warnings) */
        char tu1[256], tu2[256], cmd[4096];
        snprintf(tu1, sizeof(tu1), "%s/tu1.c", outd);
        snprintf(tu2, sizeof(tu2), "%s/tu2.c", outd);
        FILE* f1 = fopen(tu1, "w");
        if (f1) {
            fprintf(f1,
                    "#include \"p27_recs.h\"\nsize_t tu1_sz(void) { return sizeof(P27_recs); }\n");
            fclose(f1);
        }
        FILE* f2 = fopen(tu2, "w");
        if (f2) {
            fprintf(f2,
                    "#include \"p27_recs.h\"\nextern size_t tu1_sz(void);\n"
                    "int main(void) { return P27_recs_model.field_count == 5 && tu1_sz() > 0 ? 0 : "
                    "1; }\n");
            fclose(f2);
        }
        snprintf(cmd,
                 sizeof(cmd),
                 "cc -Wall -Wextra -Werror -I%s/include -I%s %s/p27_recs.c %s %s -o %s/p27_app && "
                 "%s/p27_app",
                 CORM_SOURCE_DIR,
                 outd,
                 outd,
                 tu1,
                 tu2,
                 outd,
                 outd);
        ASSERT(system(cmd) == 0, "PROD-27 multi-TU compile+link+run failed");
#endif
        system(rmcmd);
        printf("PASS\n");
    }

    TEST("PROD-28: >256KB SQL file, missing --table error, and --db introspection");
    {
        /* 1. Large >256KB SQL DDL file must not truncate trailing tables */
        size_t pad_len = 280u * 1024u;
        char*  big_sql = malloc(pad_len + 512);
        ASSERT(big_sql != NULL, "oom allocating large sql");
        if (big_sql) {
            memset(big_sql, ' ', pad_len);
            memcpy(big_sql, "-- pad start\n", 13);
            big_sql[pad_len - 1] = '\n';
            strcpy(big_sql + pad_len,
                   "CREATE TABLE tail_models (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT "
                   "NULL);\n");
            char outd[128];
            snprintf(outd, sizeof(outd), "/tmp/cg_p28_big_%ld", (long)getpid());
            char rmcmd[160];
            snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", outd);
            system(rmcmd);
            ASSERT(run_gen(big_sql, outd, NULL) == 0, ">256KB SQL generation failed");
            char hp[256];
            snprintf(hp, sizeof(hp), "%s/tail_models.h", outd);
            ASSERT(file_exists(hp), "tail_models.h truncated past 256KB");
            system(rmcmd);
            free(big_sql);
        }

        /* 2. --table referencing missing table must fail */
        char sqlp[256], outd2[128], cmd2[2048];
        snprintf(sqlp, sizeof(sqlp), "/tmp/cg_p28_tbl_%ld.sql", (long)getpid());
        snprintf(outd2, sizeof(outd2), "/tmp/cg_p28_tbl_%ld", (long)getpid());
        FILE* sf = fopen(sqlp, "w");
        if (sf) {
            fputs("CREATE TABLE present_t (id INTEGER PRIMARY KEY);\n", sf);
            fclose(sf);
        }
        snprintf(cmd2,
                 sizeof(cmd2),
                 "%s --sql %s --table missing_t --output %s 2>/dev/null",
                 gen_path(),
                 sqlp,
                 outd2);
        ASSERT(system(cmd2) != 0, "--table missing_t should return non-zero");
        remove(sqlp);
        char rmcmd2[160];
        snprintf(rmcmd2, sizeof(rmcmd2), "rm -rf %s", outd2);
        system(rmcmd2);

        /* 3. --db on nonexistent path must fail AND not create empty db file */
        char nodb[256], cmd3[2048];
        snprintf(nodb, sizeof(nodb), "/tmp/cg_p28_noexist_%ld.db", (long)getpid());
        remove(nodb);
        snprintf(cmd3, sizeof(cmd3), "%s --db %s --output %s 2>/dev/null", gen_path(), nodb, outd2);
        ASSERT(system(cmd3) != 0, "--db nonexistent should fail");
        ASSERT(!file_exists(nodb), "--db created nonexistent sqlite file");
        system(rmcmd2);

        /* 4. Real SQLite DB introspection (--db) incl. composite PK */
        if (system("python3 -c \"import sqlite3\" 2>/dev/null") == 0) {
            char dbp[256], db_out[128], pycmd[2048], dbcmd[2048], rmcmd3[160];
            snprintf(dbp, sizeof(dbp), "/tmp/cg_p28_%ld.db", (long)getpid());
            snprintf(db_out, sizeof(db_out), "/tmp/cg_p28_db_%ld", (long)getpid());
            snprintf(rmcmd3, sizeof(rmcmd3), "rm -rf %s", db_out);
            remove(dbp);
            system(rmcmd3);
            snprintf(pycmd,
                     sizeof(pycmd),
                     "python3 -c \"import sqlite3; c=sqlite3.connect('%s'); "
                     "c.execute('CREATE TABLE db_users (id INTEGER PRIMARY KEY, email TEXT NOT "
                     "NULL)'); "
                     "c.execute('CREATE TABLE db_comp (a INTEGER NOT NULL, b INTEGER NOT NULL, "
                     "val TEXT, PRIMARY KEY (a, b))'); c.commit(); c.close()\"",
                     dbp);
            ASSERT(system(pycmd) == 0, "failed creating temp sqlite db");
            snprintf(dbcmd,
                     sizeof(dbcmd),
                     "%s --db %s --output %s 2>/dev/null",
                     gen_path(),
                     dbp,
                     db_out);
            ASSERT(system(dbcmd) == 0, "corm-gen --db failed");

            char uh[256], uc[256], chp[256], ccp[256];
            snprintf(uh, sizeof(uh), "%s/db_users.h", db_out);
            snprintf(uc, sizeof(uc), "%s/db_users.c", db_out);
            snprintf(chp, sizeof(chp), "%s/db_comp.h", db_out);
            snprintf(ccp, sizeof(ccp), "%s/db_comp.c", db_out);
            char* u_c = read_file(uc);
            char* c_c = read_file(ccp);
            ASSERT(file_exists(uh) && u_c != NULL, "db_users output missing");
            ASSERT(file_exists(chp) && c_c != NULL, "db_comp output missing");
            if (u_c) {
                ASSERT(strstr(u_c, "CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC") != NULL,
                       "--db single INTEGER PK missing AUTOINC");
            }
            if (c_c) {
                ASSERT(strstr(c_c, ".primary_key_count = 2") != NULL,
                       "--db composite PK dropped 2nd PK column (bitfield truncation)");
                ASSERT(strstr(c_c, "CORM_FLAG_AUTOINC") == NULL,
                       "--db composite PK should not set AUTOINC");
            }
            free(u_c);
            free(c_c);
            remove(dbp);
            system(rmcmd3);
        }
        printf("PASS\n");
    }

    TEST("[SEC-80] reject tables exceeding the 64-column cap (db and SQL paths)");
    {
        /* A real SQLite table may have up to 2000 columns; the tool's own
         * cols[64] array must fail closed instead of silently truncating,
         * otherwise the generated model drops columns (INSERTs omit them). */
        if (system("python3 -c \"import sqlite3\" 2>/dev/null") == 0) {
            char dbp[256], outd[128], dbcmd[2048], rmcmd[160];
            snprintf(dbp, sizeof(dbp), "/tmp/cg_sec80_%ld.db", (long)getpid());
            snprintf(outd, sizeof(outd), "/tmp/cg_sec80_%ld", (long)getpid());
            snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s %s", outd, dbp);
            remove(dbp);
            system(rmcmd);
            char pycmd[2048];
            snprintf(
                pycmd,
                sizeof(pycmd),
                "python3 -c \"import sqlite3; c=sqlite3.connect('%s'); "
                "c.execute('CREATE TABLE wide_t (id INTEGER PRIMARY KEY, ' + ', '.join('c' + "
                "str(i).zfill(2) + ' TEXT' for i in range(70)) + ')'); c.commit(); c.close()\"",
                dbp);
            ASSERT(system(pycmd) == 0, "failed creating wide-column db");
            snprintf(
                dbcmd, sizeof(dbcmd), "%s --db %s --output %s 2>/dev/null", gen_path(), dbp, outd);
            ASSERT(system(dbcmd) != 0, "--db path silently truncated 70-column table");
            system(rmcmd);
        }

        /* SQL DDL path: 65 columns must also fail closed (not 64 fields). */
        char sqlp[256], sql_out[128], rmcmd2[160];
        snprintf(sqlp, sizeof(sqlp), "/tmp/cg_sec80_%ld.sql", (long)getpid());
        snprintf(sql_out, sizeof(sql_out), "/tmp/cg_sec80_sql_%ld", (long)getpid());
        snprintf(rmcmd2, sizeof(rmcmd2), "rm -rf %s %s", sql_out, sqlp);
        FILE* sf = fopen(sqlp, "w");
        if (sf) {
            fputs("CREATE TABLE sqlwide (id INTEGER PRIMARY KEY, ", sf);
            for (int i = 0; i < 65; i++) {
                fprintf(sf, "%sc%02d TEXT", i ? ", " : "", i);
            }
            fputs(");\n", sf);
            fclose(sf);
        }
        ASSERT(run_gen_file(sqlp, sql_out) != 0, "SQL path silently truncated 65-column table");
        system(rmcmd2);
        printf("PASS\n");
    }

    TEST("[SEC-81] emitted output files are write-checked (no silent truncation)");
    {
        /* Writes must be verified: with SIGXFSZ trapped and ulimit -f 0 (any write >0 bytes fails),
         * stdio write failures are silent — the tool must still exit
         * non-zero instead of reporting success over truncated files. */
        char sqlp[256], outd[128], rmcmd3[160], cmd[4096];
        snprintf(sqlp, sizeof(sqlp), "/tmp/cg_sec81_%ld.sql", (long)getpid());
        snprintf(outd, sizeof(outd), "/tmp/cg_sec81_%ld", (long)getpid());
        snprintf(rmcmd3, sizeof(rmcmd3), "rm -rf %s %s", outd, sqlp);
        FILE* sf = fopen(sqlp, "w");
        if (sf) {
            /* Padding comments make the emitted file exceed the 512-byte cap. */
            for (int i = 0; i < 40; i++) {
                fprintf(sf, "-- padding comment line %d ----------------------------------\n", i);
            }
            fputs("CREATE TABLE sec81_t (id INTEGER PRIMARY KEY, name TEXT NOT NULL);\n", sf);
            fclose(sf);
        }
        snprintf(cmd,
                 sizeof(cmd),
                 "bash -c 'trap \"\" XFSZ; ulimit -f 0; \"%s\" --sql %s --output %s "
                 "2>/dev/null; exit $?'",
                 gen_path(),
                 sqlp,
                 outd);
        ASSERT(system(cmd) != 0, "write failure produced exit 0 with truncated files");
        system(rmcmd3);
        printf("PASS\n");
    }

    printf("\n=== %d failure(s) ===\n", failures);
    return failures;
}
