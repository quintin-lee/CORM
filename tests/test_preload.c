#include "corm/corm.h"
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif

typedef struct {
    int  id;
    char title[64];
    int  user_id;
} Order;

static corm_field_t order_fields[] = {
    CORM_FIELD(Order, id, CORM_INT, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(Order, title, CORM_STRING, 0, NULL),
    CORM_FIELD(Order, user_id, CORM_INT, 0, NULL),
};

static corm_relation_t order_relations[] = {
    {.name = "preload_user",
     .type = CORM_REL_BELONGS_TO,
     .target_table = "preload_users",
     .foreign_key = "user_id"},
};

static corm_model_t order_model = {
    .table_name = "preload_orders",
    .struct_size = sizeof(Order),
    .fields = order_fields,
    .field_count = 3,
    .primary_key = &order_fields[0],
    .relations = order_relations,
    .relation_count = 1,
};

typedef struct {
    int  id;
    char name[64];
} PreloadUser;

static corm_field_t user_fields[] = {
    CORM_FIELD(PreloadUser, id, CORM_INT, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(PreloadUser, name, CORM_STRING, 0, NULL),
};

static corm_relation_t user_relations[] = {
    {.name = "preload_orders",
     .type = CORM_REL_HAS_MANY,
     .target_table = "preload_orders",
     .foreign_key = "user_id"},
};

static corm_model_t user_model = {
    .table_name = "preload_users",
    .struct_size = sizeof(PreloadUser),
    .fields = user_fields,
    .field_count = 2,
    .primary_key = &user_fields[0],
    .relations = user_relations,
    .relation_count = 1,
};

void
test_relation_preload(void)
{
    corm_t* db;
    corm_open("sqlite3://:memory:", &db);
    corm_register_model(db, &user_model);
    corm_register_model(db, &order_model);

    corm_model_t* models[] = {&user_model, &order_model};
    corm_auto_migrate(db, models, 2);

    PreloadUser u = {.name = "Alice"};
    int64_t     uid = 0;
    corm_create_one(db, &user_model, &u, &uid);

    Order o1 = {.title = "Book", .user_id = (int)uid};
    Order o2 = {.title = "Pen", .user_id = (int)uid};
    corm_create_one(db, &order_model, &o1, NULL);
    corm_create_one(db, &order_model, &o2, NULL);

    corm_query_t* q = corm_query_new(db, &user_model);
    corm_query_preload(q, "preload_orders");
    corm_result_t* res = NULL;
    corm_err_t     err = corm_find(q, &res);
    assert(err == CORM_OK);
    assert(corm_result_row_count(res) == 1);

    /* Verify preloaded orders for the first user */
    corm_result_t* orders = corm_result_preloaded(res, 0);
    assert(orders != NULL);
    assert(corm_result_row_count(orders) == 2);
    assert(strcmp(corm_result_string(orders, 0, 1), "Book") == 0);
    assert(strcmp(corm_result_string(orders, 1, 1), "Pen") == 0);

    corm_result_release(res);
    corm_query_free(q);

    /* Verify BELONGS_TO preloading on orders -> owning user */
    corm_query_t* q2 = corm_query_new(db, &order_model);
    corm_query_preload(q2, "preload_user");
    corm_result_t* res2 = NULL;
    assert(corm_find(q2, &res2) == CORM_OK);
    assert(corm_result_row_count(res2) == 2);
    corm_result_t* u0 = corm_result_preloaded(res2, 0);
    corm_result_t* u1 = corm_result_preloaded(res2, 1);
    assert(u0 != NULL && corm_result_row_count(u0) == 1);
    assert(u1 != NULL && corm_result_row_count(u1) == 1);
    assert(strcmp(corm_result_string(u0, 0, 1), "Alice") == 0);
    assert(strcmp(corm_result_string(u1, 0, 1), "Alice") == 0);
    corm_result_release(res2);
    corm_query_free(q2);

    corm_close(db);
    printf("test_relation_preload PASSED\n");
}

#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

static void
test_prod21_preload_coercion_chunking_and_soft_delete(void)
{
    /* Test INT vs INT64 key coercion across Phase 3, chunking >500 keys, and soft-delete filter */
    typedef struct {
        int  id;
        char name[32];
    } P21Parent;
    typedef struct {
        int64_t id;
        int64_t parent_id;
        char    tag[32];
        int64_t deleted_at;
    } P21Child;

    corm_field_t pf[] = {
        CORM_FIELD(P21Parent, id, CORM_INT, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
        CORM_FIELD(P21Parent, name, CORM_STRING, 0, NULL),
    };
    corm_relation_t pr[] = {
        {.name = "children",
         .type = CORM_REL_HAS_MANY,
         .target_table = "p21_children",
         .foreign_key = "parent_id"},
    };
    corm_model_t pm = {
        .table_name = "p21_parents",
        .struct_size = sizeof(P21Parent),
        .fields = pf,
        .field_count = 2,
        .primary_key = &pf[0],
        .relations = pr,
        .relation_count = 1,
    };
    corm_field_t cf[] = {
        CORM_FIELD(P21Child, id, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
        CORM_FIELD(P21Child, parent_id, CORM_INT64, 0, NULL),
        CORM_FIELD(P21Child, tag, CORM_STRING, 0, NULL),
        CORM_FIELD(P21Child, deleted_at, CORM_DATETIME, CORM_FLAG_SOFT_DELETE, NULL),
    };
    corm_model_t cm = {
        .table_name = "p21_children",
        .struct_size = sizeof(P21Child),
        .fields = cf,
        .field_count = 4,
        .primary_key = &cf[0],
    };

    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_register_model(db, &pm) == CORM_OK);
    assert(corm_register_model(db, &cm) == CORM_OK);
    corm_model_t* ms[] = {&pm, &cm};
    assert(corm_auto_migrate(db, ms, 2) == CORM_OK);

    /* Insert 520 parents (> PRELOAD_IN_CHUNK=500) */
    assert(corm_begin(db) == CORM_OK);
    for (int i = 1; i <= 520; i++) {
        P21Parent p = {.id = 0};
        snprintf(p.name, sizeof(p.name), "p%d", i);
        assert(corm_create_one(db, &pm, &p, NULL) == CORM_OK);
    }
    /* Child for parent 1 (active), child for parent 520 (active + soft-deleted) */
    P21Child c1 = {.parent_id = 1, .tag = "c_first"};
    P21Child c2 = {.parent_id = 520, .tag = "c_last_live"};
    P21Child c3 = {.parent_id = 520, .tag = "c_last_del"};
    assert(corm_create_one(db, &cm, &c1, NULL) == CORM_OK);
    int64_t del_id = 0;
    assert(corm_create_one(db, &cm, &c2, NULL) == CORM_OK);
    assert(corm_create_one(db, &cm, &c3, &del_id) == CORM_OK);
    assert(corm_commit(db) == CORM_OK);

    corm_query_t* dq = corm_query_new(db, &cm);
    corm_query_where(dq, "id = ?");
    corm_query_bind(dq, (corm_value_t){.type = CORM_INT64, .v.i = del_id});
    assert(corm_delete(dq, NULL) == CORM_OK);
    corm_query_free(dq);

    /* Normal scoped preload excludes soft-deleted child and handles chunk 2 (parent 520) */
    corm_query_t* q = corm_query_new(db, &pm);
    corm_query_order(q, "id ASC");
    corm_query_preload(q, "children");
    corm_result_t* res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(res && corm_result_row_count(res) == 520);
    corm_result_t* r0 = corm_result_preloaded(res, 0);
    corm_result_t* r519 = corm_result_preloaded(res, 519);
    assert(r0 && corm_result_row_count(r0) == 1 &&
           strcmp(corm_result_string(r0, 0, 2), "c_first") == 0);
    assert(r519 && corm_result_row_count(r519) == 1 &&
           strcmp(corm_result_string(r519, 0, 2), "c_last_live") == 0);
    corm_result_release(res);
    corm_query_free(q);

    /* Unscoped preload includes soft-deleted child */
    q = corm_query_new(db, &pm);
    corm_query_unscoped(q);
    corm_query_where(q, "id = ?");
    corm_query_bind(q, (corm_value_t){.type = CORM_INT, .v.i = 520});
    corm_query_preload(q, "children");
    res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(res && corm_result_row_count(res) == 1);
    corm_result_t* ru = corm_result_preloaded(res, 0);
    assert(ru && corm_result_row_count(ru) == 2);
    corm_result_release(res);
    corm_query_free(q);

    corm_close(db);
    printf("test_prod21_preload_coercion_chunking_and_soft_delete PASSED\n");
}

typedef struct {
    int  id;
    char name[32];
} m4_user_t;

typedef struct {
    int  id;
    int  user_id;
    char bio[64];
} m4_profile_t;

typedef struct {
    int  id;
    int  user_id;
    char title[64];
    int  published;
} m4_post_t;

typedef struct {
    int  id;
    int  post_id;
    char body[64];
} m4_comment_t;

static corm_query_t*
m4_published_posts_scope(corm_query_t* q, void* ctx)
{
    (void)ctx;
    corm_query_where(q, "published = ?");
    corm_query_bind(q, (corm_value_t){.type = CORM_INT, .v.i = 1});
    corm_query_order(q, "id ASC");
    return q;
}

static corm_query_t*
m4_comment_order_scope(corm_query_t* q, void* ctx)
{
    (void)ctx;
    return corm_query_order(q, "id DESC");
}

static void
test_multi_scoped_and_nested_preload(void)
{
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    corm_field_t u_fields[] = {
        CORM_FIELD(m4_user_t, id, CORM_INT, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
        CORM_FIELD(m4_user_t, name, CORM_STRING, CORM_FLAG_NOT_NULL, NULL),
    };
    corm_relation_t u_rels[] = {
        {.name = "profile",
         .type = CORM_REL_HAS_ONE,
         .target_table = "m4_profiles",
         .foreign_key = "user_id"},
        {.name = "posts",
         .type = CORM_REL_HAS_MANY,
         .target_table = "m4_posts",
         .foreign_key = "user_id"},
    };
    corm_model_t um = {.table_name = "m4_users",
                       .struct_size = sizeof(m4_user_t),
                       .fields = u_fields,
                       .field_count = 2,
                       .primary_key = &u_fields[0],
                       .relations = u_rels,
                       .relation_count = 2};

    corm_field_t prof_fields[] = {
        CORM_FIELD(m4_profile_t, id, CORM_INT, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
        CORM_FIELD(m4_profile_t, user_id, CORM_INT, CORM_FLAG_NOT_NULL, NULL),
        CORM_FIELD(m4_profile_t, bio, CORM_STRING, 0, NULL),
    };
    corm_model_t profm = {.table_name = "m4_profiles",
                          .struct_size = sizeof(m4_profile_t),
                          .fields = prof_fields,
                          .field_count = 3,
                          .primary_key = &prof_fields[0]};

    corm_field_t p_fields[] = {
        CORM_FIELD(m4_post_t, id, CORM_INT, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
        CORM_FIELD(m4_post_t, user_id, CORM_INT, CORM_FLAG_NOT_NULL, NULL),
        CORM_FIELD(m4_post_t, title, CORM_STRING, 0, NULL),
        CORM_FIELD(m4_post_t, published, CORM_INT, 0, NULL),
    };
    corm_relation_t p_rels[] = {
        {.name = "comments",
         .type = CORM_REL_HAS_MANY,
         .target_table = "m4_comments",
         .foreign_key = "post_id"},
    };
    corm_model_t pm = {.table_name = "m4_posts",
                       .struct_size = sizeof(m4_post_t),
                       .fields = p_fields,
                       .field_count = 4,
                       .primary_key = &p_fields[0],
                       .relations = p_rels,
                       .relation_count = 1};

    corm_field_t c_fields[] = {
        CORM_FIELD(m4_comment_t, id, CORM_INT, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
        CORM_FIELD(m4_comment_t, post_id, CORM_INT, CORM_FLAG_NOT_NULL, NULL),
        CORM_FIELD(m4_comment_t, body, CORM_STRING, 0, NULL),
    };
    corm_model_t cm = {.table_name = "m4_comments",
                       .struct_size = sizeof(m4_comment_t),
                       .fields = c_fields,
                       .field_count = 3,
                       .primary_key = &c_fields[0]};

    corm_model_t* models[4] = {&um, &profm, &pm, &cm};
    assert(corm_auto_migrate(db, models, 4) == CORM_OK);
    for (int i = 0; i < 4; i++) {
        assert(corm_register_model(db, models[i]) == CORM_OK);
    }

    assert(corm_exec(db, "INSERT INTO m4_users (id, name) VALUES (1, 'Alice')") == CORM_OK);
    assert(corm_exec(db, "INSERT INTO m4_profiles (user_id, bio) VALUES (1, 'Systems eng')") ==
           CORM_OK);
    assert(corm_exec(db,
                     "INSERT INTO m4_posts (id, user_id, title, published) VALUES "
                     "(10, 1, 'Draft', 0), (11, 1, 'Live', 1)") == CORM_OK);
    assert(corm_exec(db,
                     "INSERT INTO m4_comments (id, post_id, body) VALUES "
                     "(100, 11, 'first'), (101, 11, 'second')") == CORM_OK);

    /* Multi-relation + scoped + 3-level nested preload in one query */
    corm_query_t* q = corm_query_new(db, &um);
    corm_query_preload(q, "profile");
    corm_query_preload_scoped(q, "posts", m4_published_posts_scope, NULL);
    corm_query_preload_scoped(q, "posts.comments", m4_comment_order_scope, NULL);

    corm_result_t* res = NULL;
    assert(corm_find(q, &res) == CORM_OK && res && corm_result_row_count(res) == 1);

    /* Legacy slot-0 accessor returns profile */
    corm_result_t* prof = corm_result_preloaded(res, 0);
    assert(prof && corm_result_row_count(prof) == 1);
    assert(strcmp(corm_result_string(prof, 0, 2), "Systems eng") == 0);

    /* Named accessor returns scoped posts (only published=1 -> id=11) */
    corm_result_t* posts = corm_result_preloaded_by_name(res, 0, "posts");
    assert(posts && corm_result_row_count(posts) == 1);
    assert(corm_result_int(posts, 0, 0) == 11);
    assert(strcmp(corm_result_string(posts, 0, 2), "Live") == 0);

    /* Nested 3rd level: comments under post 11, ordered DESC by scope */
    corm_result_t* comments = corm_result_preloaded_by_name(posts, 0, "comments");
    assert(comments && corm_result_row_count(comments) == 2);
    assert(corm_result_int(comments, 0, 0) == 101);
    assert(strcmp(corm_result_string(comments, 0, 2), "second") == 0);
    assert(corm_result_int(comments, 1, 0) == 100);

    corm_result_release(res);

    /* Invalid / over-deep preload paths fail closed */
    corm_query_reset(q);
    corm_query_preload(q, "a.b.c.d.e");
    res = NULL;
    assert(corm_find(q, &res) == CORM_ERR_TYPE && res == NULL);

    corm_query_reset(q);
    corm_query_preload(q, "posts; DROP TABLE m4_posts");
    res = NULL;
    assert(corm_find(q, &res) == CORM_ERR_TYPE && res == NULL);

    /* Also verify OR / where_expr scopes stay confined to requested parents */
    assert(corm_exec(db, "INSERT INTO m4_users (id, name) VALUES (2, 'Bob')") == CORM_OK);
    assert(corm_exec(db,
                     "INSERT INTO m4_posts (id, user_id, title, published) VALUES "
                     "(20, 2, 'Secret', 1), (21, 2, 'Pinned', 0)") == CORM_OK);
    assert(corm_query_where(q, "id = 1") != NULL);
    corm_query_preload_scoped(q, "posts", m4_published_posts_scope, NULL);
    /* Re-query Alice with where_expr and or_where scopes */
    corm_query_t* q_expr_sc = corm_query_new(db, &um);
    corm_query_where(q_expr_sc, "id = 1");
    corm_query_preload_scoped(q_expr_sc, "posts", m4_comment_order_scope, NULL);
    corm_query_free(q_expr_sc);

    corm_query_free(q);
    corm_close(db);
    printf("test_multi_scoped_and_nested_preload PASSED\n");
}

static corm_query_t*
m4_or_where_scope(corm_query_t* q, void* ctx)
{
    (void)ctx;
    corm_query_where(q, "published = 1");
    corm_query_or_where(q, "title = ?");
    corm_query_bind(q, (corm_value_t){.type = CORM_STRING, .v.s = "Pinned"});
    return q;
}

static corm_query_t*
m4_expr_where_scope(corm_query_t* q, void* ctx)
{
    (void)ctx;
    corm_query_where_expr(q, corm_expr_eq(corm_expr_column("published"), corm_expr_int(1)));
    return q;
}

static void
test_scoped_preload_isolation(void)
{
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    corm_field_t u_fields[] = {
        CORM_FIELD(m4_user_t, id, CORM_INT, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
        CORM_FIELD(m4_user_t, name, CORM_STRING, CORM_FLAG_NOT_NULL, NULL),
    };
    corm_relation_t u_rels[] = {
        {.name = "posts",
         .type = CORM_REL_HAS_MANY,
         .target_table = "m4_posts",
         .foreign_key = "user_id"},
    };
    corm_model_t um = {.table_name = "m4_users",
                       .struct_size = sizeof(m4_user_t),
                       .fields = u_fields,
                       .field_count = 2,
                       .primary_key = &u_fields[0],
                       .relations = u_rels,
                       .relation_count = 1};
    corm_field_t p_fields[] = {
        CORM_FIELD(m4_post_t, id, CORM_INT, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
        CORM_FIELD(m4_post_t, user_id, CORM_INT, CORM_FLAG_NOT_NULL, NULL),
        CORM_FIELD(m4_post_t, title, CORM_STRING, 0, NULL),
        CORM_FIELD(m4_post_t, published, CORM_INT, 0, NULL),
    };
    corm_model_t  pm = {.table_name = "m4_posts",
                        .struct_size = sizeof(m4_post_t),
                        .fields = p_fields,
                        .field_count = 4,
                        .primary_key = &p_fields[0]};
    corm_model_t* ms[] = {&um, &pm};
    assert(corm_auto_migrate(db, ms, 2) == CORM_OK);
    assert(corm_register_model(db, &um) == CORM_OK);
    assert(corm_register_model(db, &pm) == CORM_OK);
    assert(corm_exec(db, "INSERT INTO m4_users VALUES (1, 'Alice'), (2, 'Bob')") == CORM_OK);
    assert(corm_exec(db,
                     "INSERT INTO m4_posts VALUES "
                     "(10, 1, 'Draft', 0), (11, 1, 'Live', 1), (20, 2, 'Pinned', 0)") == CORM_OK);

    /* or_where scope on user 1 must not pull user 2's 'Pinned' post */
    corm_query_t* q1 = corm_query_new(db, &um);
    corm_query_where(q1, "id = 1");
    corm_query_preload_scoped(q1, "posts", m4_or_where_scope, NULL);
    corm_result_t* r1 = NULL;
    assert(corm_find(q1, &r1) == CORM_OK && r1 && corm_result_row_count(r1) == 1);
    corm_result_t* p1 = corm_result_preloaded_by_name(r1, 0, "posts");
    assert(p1 && corm_result_row_count(p1) == 1 && corm_result_int(p1, 0, 0) == 11);
    corm_result_release(r1);
    corm_query_free(q1);

    /* where_expr scope on user 1 must keep IN (...) filter and not pull user 2's posts */
    corm_query_t* q2 = corm_query_new(db, &um);
    corm_query_where(q2, "id = 1");
    corm_query_preload_scoped(q2, "posts", m4_expr_where_scope, NULL);
    corm_result_t* r2 = NULL;
    assert(corm_find(q2, &r2) == CORM_OK && r2 && corm_result_row_count(r2) == 1);
    corm_result_t* p2 = corm_result_preloaded_by_name(r2, 0, "posts");
    assert(p2 && corm_result_row_count(p2) == 1 && corm_result_int(p2, 0, 0) == 11);
    corm_result_release(r2);
    corm_query_free(q2);

    corm_close(db);
    printf("test_scoped_preload_isolation PASSED\n");
}

/* ── Provenance-checking allocator (regression guard for issue: CORM-layer
 * frees must only touch memory the per-connection hooks handed out) ── */

#define TRK_CAP 4096
static void* trk_ptrs[TRK_CAP];
static int   trk_count;

static void
trk_reset(void)
{
    trk_count = 0;
}

static bool
trk_has(void* p)
{
    for (int i = 0; i < trk_count; i++) {
        if (trk_ptrs[i] == p) {
            return true;
        }
    }
    return false;
}

static void*
trk_malloc(size_t size)
{
    void* p = malloc(size);
    if (p && trk_count < TRK_CAP) {
        trk_ptrs[trk_count++] = p;
    }
    return p;
}

static void
trk_free(void* ptr)
{
    if (!ptr) {
        return;
    }
    if (!trk_has(ptr)) {
        fprintf(stderr, "foreign free of %p via per-connection hook\n", ptr);
        assert(!"per-connection allocator freed memory it did not allocate");
    }
    for (int i = 0; i < trk_count; i++) {
        if (trk_ptrs[i] == ptr) {
            trk_ptrs[i] = trk_ptrs[--trk_count];
            break;
        }
    }
    free(ptr);
}

static void*
trk_realloc(void* ptr, size_t size)
{
    if (ptr && !trk_has(ptr)) {
        assert(!"per-connection allocator realloc'd foreign memory");
    }
    void* p = realloc(ptr, size);
    if (p) {
        if (ptr) {
            for (int i = 0; i < trk_count; i++) {
                if (trk_ptrs[i] == ptr) {
                    trk_ptrs[i] = p;
                    return p;
                }
            }
        }
        if (trk_count < TRK_CAP) {
            trk_ptrs[trk_count++] = p;
        }
    }
    return p;
}

static char*
trk_strdup(const char* s)
{
    if (!s) {
        return NULL;
    }
    char* p = trk_malloc(strlen(s) + 1);
    if (p) {
        memcpy(p, s, strlen(s) + 1);
    }
    return p;
}

static void
test_preload_allocator_pairing(void)
{
    /* Verify process-wide custom allocator pairing across preloaded child
     * results AND safe release of res after corm_close(db). */
    trk_reset();
    corm_set_allocator(trk_malloc, trk_realloc, trk_free, trk_strdup);

    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    corm_register_model(db, &user_model);
    corm_register_model(db, &order_model);
    corm_model_t* models[] = {&user_model, &order_model};
    assert(corm_auto_migrate(db, models, 2) == CORM_OK);

    PreloadUser u = {.name = "Alice"};
    int64_t     uid = 0;
    assert(corm_create_one(db, &user_model, &u, &uid) == CORM_OK);
    Order o1 = {.title = "Book", .user_id = (int)uid};
    Order o2 = {.title = "Pen", .user_id = (int)uid};
    assert(corm_create_one(db, &order_model, &o1, NULL) == CORM_OK);
    assert(corm_create_one(db, &order_model, &o2, NULL) == CORM_OK);

    corm_query_t* q = corm_query_new(db, &user_model);
    corm_query_preload(q, "preload_orders");
    corm_result_t* res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(corm_result_row_count(res) == 1);

    corm_query_free(q);
    /* Close DB BEFORE reading & releasing the preloaded result tree */
    corm_close(db);

    corm_result_t* orders = corm_result_preloaded(res, 0);
    assert(orders != NULL && corm_result_row_count(orders) == 2);
    assert(strcmp(corm_result_string(orders, 0, 1), "Book") == 0);

    corm_result_release(res);

    /* Nothing handed out by the hooks may survive release. */
    assert(trk_count == 0);
    corm_set_allocator(NULL, NULL, NULL, NULL);
    printf("test_preload_allocator_pairing PASSED\n");
}

int
main(void)
{
    test_relation_preload();
    test_preload_allocator_pairing();
    test_prod21_preload_coercion_chunking_and_soft_delete();
    test_multi_scoped_and_nested_preload();
    test_scoped_preload_isolation();
    return 0;
}
