#include "../src/corm_pub.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Define a PostgreSQL model ── */
typedef struct {
    int    id;
    char   title[256];
    double price;
    int    stock;
} product_t;

static corm_field_t product_fields[] = {
    CORM_FIELD(product_t, id, CORM_INT, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(product_t, title, CORM_STRING, CORM_FLAG_NOT_NULL, NULL),
    CORM_FIELD(product_t, price, CORM_DOUBLE, 0, "0.0"),
    CORM_FIELD(product_t, stock, CORM_INT, 0, "0"),
};

static corm_model_t product_model = {
    .table_name = "products",
    .struct_size = sizeof(product_t),
    .fields = product_fields,
    .field_count = 4,
    .primary_key = &product_fields[0],
};

static corm_err_t
add_bonus_product(corm_t* db, void* arg)
{
    (void)arg;
    product_t bonus = {0, "Bonus Wireless Mouse", 49.99, 100};
    return corm_create_one(db, &product_model, &bonus, NULL);
}

int
main(void)
{
    corm_t*    db = NULL;
    corm_err_t err;

    printf("╔════════════════════════════════════════╗\n");
    printf("║   CORM — PostgreSQL Usage Example      ║\n");
    printf("╚════════════════════════════════════════╝\n\n");

    /* ── Open database ── */
    printf("1. Connecting to PostgreSQL...\n");
    err = corm_open("postgres://postgres:postgres@127.0.0.1:5432/postgres", &db);
    if (err != CORM_OK) {
        printf("   ERROR: Could not connect to PostgreSQL (code %d)\n", err);
        printf("   (Make sure PostgreSQL is running and credentials are correct)\n");
        return 1;
    }
    printf("   ✓ Connected to PostgreSQL\n\n");

    /* ── Register model ── */
    printf("2. Registering model...\n");
    err = corm_register_model(db, &product_model);
    if (err == CORM_OK) {
        printf("   ✓ Model 'products' registered & validated\n\n");
    } else {
        printf("   ✗ Model registration failed with code %d\n\n", err);
    }

    /* ── Drop existing table for clean start ── */
    printf("3. Cleaning up old data...\n");
    corm_exec(db, "DROP TABLE IF EXISTS products");
    printf("   ✓ Old table dropped\n\n");

    /* ── Auto-migrate ── */
    printf("4. Running auto-migration...\n");
    corm_model_t* models[] = {&product_model};
    err = corm_auto_migrate(db, models, 1);
    if (err == CORM_OK) {
        printf("   ✓ Table 'products' created with PostgreSQL SERIAL primary key\n");
    } else {
        printf("   ⚠ Migration returned %d\n", err);
    }
    printf("\n");

    /* ── Insert using ORM ── */
    printf("5. Inserting records (ORM)...\n");
    product_t items[] = {
        {0, "Mechanical Keyboard",    129.99, 50},
        {0, "Gaming Monitor 27-inch", 349.50, 20},
        {0, "USB-C Docking Station",  89.90,  75},
    };
    for (int i = 0; i < 3; i++) {
        err = corm_create_one(db, &product_model, &items[i], NULL);
        printf("   %s: %s (Price: $%.2f)\n",
               err == CORM_OK ? "✓ Inserted" : "✗ Failed",
               items[i].title,
               items[i].price);
    }
    printf("\n");

    /* ── Query using Query Builder ── */
    printf("6. Querying records (Query Builder + Count)...\n");
    {
        CORM_AUTO_QUERY q = corm_query_new(db, &product_model);
        corm_query_where(q, "price > ?");
        corm_query_bind(q, (corm_value_t){.type = CORM_DOUBLE, .v.f = 50.0});
        corm_query_order(q, "price DESC");

        int64_t count = 0;
        corm_query_count(q, &count);
        printf("   Products with price > $50.00: %lld item(s)\n", (long long)count);

        CORM_AUTO_RESULT res = NULL;
        err = corm_find(q, &res);
        if (err == CORM_OK && res) {
            int row_num = 1;
            while (corm_result_next(res)) {
                int         id = (int)corm_result_int(res, res->current_row, 0);
                const char* title = corm_result_string(res, res->current_row, 1);
                double      price = corm_result_double(res, res->current_row, 2);
                int         stock = (int)corm_result_int(res, res->current_row, 3);
                printf("   %d. [%d] %s — $%.2f (Stock: %d)\n",
                       row_num++,
                       id,
                       title ? title : "?",
                       price,
                       stock);
            }
        }
    }
    printf("\n");

    /* ── Automatic Transaction Helper ── */
    printf("7. Running corm_transaction closure...\n");
    err = corm_transaction(db, add_bonus_product, NULL);
    if (err == CORM_OK) {
        printf("   ✓ Transaction committed automatically (Bonus product added)\n");
    } else {
        printf("   ✗ Transaction rolled back (code %d)\n", err);
    }
    printf("\n");

    /* ── Final count ── */
    corm_result_t* res = NULL;
    corm_raw(db, "SELECT COUNT(*) FROM products", &res);
    if (res) {
        printf("8. Total products in PostgreSQL database: ");
        corm_result_reset(res);
        if (corm_result_next(res)) {
            printf("%lld\n", (long long)corm_result_int(res, 0, 0));
        }
        corm_result_release(res);
    }

    /* ── Close ── */
    printf("\n9. Closing PostgreSQL database...\n");
    err = corm_close(db);
    printf("   %s\n", err == CORM_OK ? "✓ Done" : "✗ Error closing");

    printf("\n╔════════════════════════════════════════╗\n");
    printf("║   CORM PostgreSQL example completed.   ║\n");
    printf("╚════════════════════════════════════════╝\n");
    return 0;
}
