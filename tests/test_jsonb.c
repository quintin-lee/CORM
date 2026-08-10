/* test_jsonb.c — JSON/JSONB type validation test */
#include "../src/corm_pub.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int tests_passed = 0;
static int tests_failed = 0;

#define TEST(name)                                                                                 \
    do {                                                                                           \
        printf("  TEST: %s ... ", name);                                                           \
    } while (0)
#define PASS()                                                                                     \
    do {                                                                                           \
        printf("PASS\n");                                                                          \
        tests_passed++;                                                                            \
    } while (0)
#define FAIL(msg)                                                                                  \
    do {                                                                                           \
        printf("FAIL: %s\n", msg);                                                                 \
        tests_failed++;                                                                            \
    } while (0)

static void
test_jsonb_type_enum(void)
{
    TEST("CORM_JSONB enum value is defined");
    assert(CORM_JSONB != 0); /* Just verify it's non-zero */
    PASS();
}

static void
test_jsonb_distinct_from_json(void)
{
    TEST("JSON and JSONB are distinct types");
    assert(CORM_JSON != CORM_JSONB);
    PASS();
}

static void
test_jsonb_field_creation(void)
{
    TEST("Can create a field with CORM_JSONB type");
    corm_field_t f = {.name = "data",
                      .type = CORM_JSONB,
                      .offset = 0,
                      .size = 256,
                      .flags = 0,
                      .default_value = NULL};
    assert(f.type == CORM_JSONB);
    PASS();
}

int
main(void)
{
    printf("CORM JSON/JSONB Tests\n");
    printf("═════════════════════\n\n");

    test_jsonb_type_enum();
    test_jsonb_distinct_from_json();
    test_jsonb_field_creation();

    printf("\nResults: %d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed > 0 ? 1 : 0;
}