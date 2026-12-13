#include "corm/corm.h"
#include <stdio.h>
#include <stdlib.h>

typedef struct {
    int64_t id;
    char    title[64];
    int     views;
} article_t;

static corm_field_t article_fields[] = {
    CORM_FIELD(article_t, id, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(article_t, title, CORM_STRING, CORM_FLAG_NOT_NULL | CORM_FLAG_INDEX, NULL),
    CORM_FIELD(article_t, views, CORM_INT, 0, NULL),
};

static corm_model_t article_model = {
    .table_name = "articles",
    .struct_size = sizeof(article_t),
    .fields = article_fields,
    .field_count = 3,
    .primary_key = &article_fields[0],
};

int
main(void)
{
    const char* uri = getenv("MONGODB_URI");
    if (!uri || !uri[0]) {
        uri = "mongodb://127.0.0.1:27017/corm_demo";
    }

    corm_t*    db = NULL;
    corm_err_t err = corm_open(uri, &db);
    if (err != CORM_OK) {
        fprintf(stderr, "MongoDB not available (%s): %s\n", uri, corm_err_string(err));
        return 0;
    }

    corm_model_t* models[1] = {&article_model};
    corm_auto_migrate(db, models, 1);

    article_t art = {.title = "CORM with MongoDB", .views = 42};
    corm_create_one(db, &article_model, &art, NULL);
    printf("Inserted article id=%lld\n", (long long)art.id);

    corm_query_t* q = corm_query_new(db, &article_model);
    corm_query_where_expr(q, corm_expr_ge(corm_expr_column("views"), corm_expr_int(10)));
    corm_result_t* res = NULL;
    if (corm_find(q, &res) == CORM_OK && res) {
        printf("Matched %d article(s)\n", corm_result_row_count(res));
        corm_result_release(res);
    }
    corm_query_free(q);

    corm_close(db);
    return 0;
}
