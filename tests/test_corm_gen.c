#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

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
    ssize_t n = readlink("/proc/self/exe", g_gen_path, sizeof(g_gen_path) - 16);
    if (n > 0) {
        g_gen_path[n] = '\0';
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
    FILE* f = fopen(path, "r");
    if (!f) {
        return NULL;
    }
    char*  buf = malloc(65536);
    size_t n = fread(buf, 1, 65535, f);
    buf[n] = '\0';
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
        ASSERT(h != NULL, "items.h missing");
        if (h != NULL) {
            ASSERT(strstr(h, "CORM_FIELD(Items, id, CORM_INT") != NULL, "missing CORM_INT for id");
            ASSERT(strstr(h, "CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC") != NULL,
                   "missing PK|AUTOINC flags");
        }
        free(h);
        printf("PASS\n");
    }

    TEST("SQL: TEXT NOT NULL");
    {
        const char* sql =
            "CREATE TABLE users (id INTEGER PRIMARY KEY AUTOINCREMENT, email TEXT NOT NULL);\n";
        system("rm -rf /tmp/cg_t2");
        ASSERT(run_gen(sql, "/tmp/cg_t2", NULL) == 0, "gen failed");
        char* h = read_file("/tmp/cg_t2/users.h");
        ASSERT(h != NULL, "users.h missing");
        if (h != NULL) {
            ASSERT(strstr(h, "CORM_FIELD(Users, email, CORM_TEXT") != NULL,
                   "missing CORM_TEXT for email");
            ASSERT(strstr(h, "CORM_FLAG_NOT_NULL") != NULL, "missing NOT NULL flag");
        }
        free(h);
        printf("PASS\n");
    }

    TEST("SQL: TEXT DEFAULT 'pending'");
    {
        const char* sql = "CREATE TABLE orders (id INTEGER PRIMARY KEY AUTOINCREMENT, status TEXT "
                          "NOT NULL DEFAULT 'pending');\n";
        system("rm -rf /tmp/cg_t3");
        ASSERT(run_gen(sql, "/tmp/cg_t3", NULL) == 0, "gen failed");
        char* h = read_file("/tmp/cg_t3/orders.h");
        ASSERT(h != NULL, "orders.h missing");
        if (h != NULL) {
            ASSERT(strstr(h, "\"'pending'\"") != NULL, "missing quoted string default");
        }
        free(h);
        printf("PASS\n");
    }

    TEST("SQL: BOOLEAN DEFAULT 1");
    {
        const char* sql = "CREATE TABLE flags (id INTEGER PRIMARY KEY AUTOINCREMENT, active "
                          "BOOLEAN DEFAULT 1);\n";
        system("rm -rf /tmp/cg_t4");
        ASSERT(run_gen(sql, "/tmp/cg_t4", NULL) == 0, "gen failed");
        char* h = read_file("/tmp/cg_t4/flags.h");
        ASSERT(h != NULL, "flags.h missing");
        if (h != NULL) {
            ASSERT(strstr(h, "\"1\"") != NULL, "missing numeric default");
        }
        free(h);
        printf("PASS\n");
    }

    TEST("SQL: DOUBLE type mapping");
    {
        const char* sql =
            "CREATE TABLE prices (id INTEGER PRIMARY KEY AUTOINCREMENT, amount DOUBLE NOT NULL);\n";
        system("rm -rf /tmp/cg_t5");
        ASSERT(run_gen(sql, "/tmp/cg_t5", NULL) == 0, "gen failed");
        char* h = read_file("/tmp/cg_t5/prices.h");
        ASSERT(h != NULL, "prices.h missing");
        if (h != NULL) {
            ASSERT(strstr(h, "double") != NULL, "missing double type");
            ASSERT(strstr(h, "CORM_DOUBLE") != NULL, "missing CORM_DOUBLE");
        }
        free(h);
        printf("PASS\n");
    }

    TEST("SQL: DATETIME type mapping");
    {
        const char* sql = "CREATE TABLE events (id INTEGER PRIMARY KEY AUTOINCREMENT, created "
                          "DATETIME NOT NULL);\n";
        system("rm -rf /tmp/cg_t6");
        ASSERT(run_gen(sql, "/tmp/cg_t6", NULL) == 0, "gen failed");
        char* h = read_file("/tmp/cg_t6/events.h");
        ASSERT(h != NULL, "events.h missing");
        if (h != NULL) {
            ASSERT(strstr(h, "int64_t") != NULL, "missing int64_t");
            ASSERT(strstr(h, "CORM_DATETIME") != NULL, "missing CORM_DATETIME");
        }
        free(h);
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
        ASSERT(h != NULL, "config.h missing");
        if (h != NULL) {
            ASSERT(strstr(h, "key[128]") != NULL, "missing VARCHAR(128) -> key[128]");
            ASSERT(strstr(h, "CORM_STRING") != NULL, "missing CORM_STRING for VARCHAR");
            ASSERT(strstr(h, "char*") != NULL && strstr(h, "value;") != NULL,
                   "missing TEXT -> char* value");
            ASSERT(strstr(h, "CORM_TEXT") != NULL, "missing CORM_TEXT for value");
        }
        free(h);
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
        ASSERT(h != NULL, "all_types.h missing");
        if (h != NULL) {
            ASSERT(strstr(h, "CORM_INT64") != NULL, "missing CORM_INT64 for BIGINT");
            ASSERT(strstr(h, "CORM_BLOB") != NULL && strstr(h, "payload[256]") != NULL,
                   "missing fixed-size BLOB buffer");
            ASSERT(strstr(h,
                          "CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC | CORM_FLAG_NOT_NULL | "
                          "CORM_FLAG_UNIQUE") != NULL,
                   "missing all 4 flags");
            ASSERT(strstr(h, ", NULL),") != NULL, "missing bare NULL default");
            ASSERT(strstr(h, "\"NULL\"") == NULL, "unexpected quoted NULL default");
        }
        free(h);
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
        char* h = read_file("/tmp/cg_sec25/sec25_t.h");
        ASSERT(h != NULL, "sec25_t.h missing");
        if (h != NULL) {
            ASSERT(strstr(h, "\\\"); int hacked=1; \\\"") != NULL,
                   "quotes inside default_val were not C-escaped");
        }
        free(h);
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
        ASSERT(h != NULL, "sec76_t.h missing");
        if (h != NULL) {
            /* Invalid VARCHAR(16abc) must degrade safely to char* (TEXT), not fixed array */
            ASSERT(strstr(h, "char*") != NULL && strstr(h, "bad_v;") != NULL,
                   "invalid VARCHAR(16abc) produced fixed array");
            /* Control byte 0x01 followed by 'a' must use 3-digit octal \001 */
            ASSERT(strstr(h, "\\001a") != NULL && strstr(h, "\\x01a") == NULL,
                   "control byte used greedy \\x01 escape before hex digit");
        }
        free(h);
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
        char* h = read_file(hpath);
        ASSERT(h != NULL, "p26_docs.h missing");
        if (h != NULL) {
            ASSERT(strstr(h, "http://x.test/--keep/*comment*/") != NULL,
                   "comment markers inside string literal were stripped");
            ASSERT(strstr(h, "it''s ok") != NULL, "escaped single quote in default lost");
            ASSERT(strstr(h, "key_a") != NULL && strstr(h, "CORM_FLAG_PRIMARY") != NULL,
                   "CONSTRAINT PRIMARY KEY columns not marked PK");
            ASSERT(strstr(h, "CORM_FLAG_UNIQUE") != NULL,
                   "CONSTRAINT UNIQUE single column not marked UNIQUE");
            ASSERT(strstr(h, "CORM_FIELD(P26_docs, status, CORM_TEXT, CORM_FLAG_NOT_NULL") != NULL,
                   "CHECK(...) with comma interfered with NOT NULL");
        }
        free(h);
        system(rmcmd);
        printf("PASS\n");
    }

    printf("\n=== %d failure(s) ===\n", failures);
    return failures;
}
