#include "corm/corm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Define an Oracle model ── */
typedef struct {
    int64_t id;
    char    title[256];
    double  price;
    int     stock;
} ora_product_t;

static corm_field_t ora_product_fields[] = {
    CORM_FIELD(ora_product_t, id, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(ora_product_t, title, CORM_STRING, CORM_FLAG_NOT_NULL, NULL),
    CORM_FIELD(ora_product_t, price, CORM_DOUBLE, 0, "0.0"),
    CORM_FIELD(ora_product_t, stock, CORM_INT, 0, "0"),
};

static corm_model_t ora_product_model = {
    .table_name = "corm_ora_products",
    .struct_size = sizeof(ora_product_t),
    .fields = ora_product_fields,
    .field_count = 4,
    .primary_key = &ora_product_fields[0],
};

int
main(void)
{
    const char* dsn = getenv("CORM_ORACLE_DSN");
    if (!dsn || !dsn[0]) {
        dsn = "oracle://system:oracle@127.0.0.1:1521/FREEPDB1";
    }

    corm_t*    db = NULL;
    corm_err_t err = corm_open(dsn, &db);
    if (err != CORM_OK) {
        printf("Could not connect to Oracle (code %d)\n", err);
        return 1;
    }

    corm_model_t* models[] = {&ora_product_model};
    err = corm_auto_migrate(db, models, 1);
    if (err != CORM_OK) {
        printf("Auto-migrate failed: %s\n", corm_get_error(db)->message);
        corm_close(db);
        return 1;
    }

    ora_product_t item = {
        .id = 0, .title = "Oracle Mechanical Keyboard", .price = 129.99, .stock = 20};
    int64_t new_id = 0;
    err = corm_create_one(db, &ora_product_model, &item, &new_id);
    if (err == CORM_OK) {
        printf("Inserted row id=%lld\n", (long long)new_id);
    }

    corm_query_t* q = corm_query_new(db, &ora_product_model);
    if (q) {
        corm_query_limit(q, 10);
        corm_result_t* res = NULL;
        if (corm_find(q, &res) == CORM_OK && res) {
            printf("Found %d rows\n", corm_result_row_count(res));
            corm_result_release(res);
        }
        corm_query_free(q);
    }

    corm_close(db);
    return 0;
}
