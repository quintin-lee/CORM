#include "corm/corm.h"
#include "corm/model_schema.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stddef.h>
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

/* ── Test model ── */

typedef struct {
    int           id;
    char          name[64];
    int           age;
    double        score;
    bool          active;
    int64_t       created_at;
    char*         bio;
    unsigned char avatar[32];
} schema_user_t;

static corm_field_t schema_user_fields[] = {
    CORM_FIELD2(schema_user_t,
                id,
                CORM_INT,
                CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC,
                NULL,
                "ID",
                "Unique identifier"),
    CORM_FIELD2(
        schema_user_t, name, CORM_STRING, CORM_FLAG_NOT_NULL, NULL, "Name", "User display name"),
    CORM_FIELD2(schema_user_t, age, CORM_INT, 0, "0", "Age", "Age in years"),
    CORM_FIELD2(schema_user_t, score, CORM_DOUBLE, 0, "0.0", "Score", "Competition score"),
    CORM_FIELD2(schema_user_t,
                active,
                CORM_BOOL,
                CORM_FLAG_NOT_NULL,
                "true",
                "Active",
                "Whether the user is active"),
    CORM_FIELD2(schema_user_t,
                created_at,
                CORM_DATETIME,
                CORM_FLAG_NOT_NULL,
                "0",
                "CreatedAt",
                "Account creation time"),
    CORM_FIELD2(schema_user_t, bio, CORM_TEXT, 0, NULL, "Bio", "User biography text"),
    CORM_FIELD2(schema_user_t, avatar, CORM_BLOB, 0, NULL, "Avatar", "Profile picture data"),
};

static corm_model_t schema_user_model = {
    .table_name = "schema_users",
    .struct_size = sizeof(schema_user_t),
    .fields = schema_user_fields,
    .field_count = 8,
    .primary_key = &schema_user_fields[0],
};

/* ── Tests ── */

static void
test_field_count(void)
{
    TEST("corm_model_field_count");
    assert(corm_model_field_count(&schema_user_model) == 8);
    PASS();
}

static void
test_field_at(void)
{
    TEST("corm_model_field_at");
    corm_field_t* f;

    f = corm_model_field_at(&schema_user_model, 0);
    assert(f != NULL);
    assert(strcmp(f->name, "id") == 0);
    assert(f->type == CORM_INT);

    f = corm_model_field_at(&schema_user_model, 7);
    assert(f != NULL);
    assert(strcmp(f->name, "avatar") == 0);
    assert(f->type == CORM_BLOB);

    assert(corm_model_field_at(&schema_user_model, -1) == NULL);
    assert(corm_model_field_at(&schema_user_model, 8) == NULL);
    assert(corm_model_field_at(NULL, 0) == NULL);
    PASS();
}

static void
test_field_type_name(void)
{
    TEST("corm_field_type_name");
    assert(strcmp(corm_field_type_name(CORM_INT), "INT") == 0);
    assert(strcmp(corm_field_type_name(CORM_INT64), "INT64") == 0);
    assert(strcmp(corm_field_type_name(CORM_FLOAT), "FLOAT") == 0);
    assert(strcmp(corm_field_type_name(CORM_DOUBLE), "DOUBLE") == 0);
    assert(strcmp(corm_field_type_name(CORM_STRING), "STRING") == 0);
    assert(strcmp(corm_field_type_name(CORM_TEXT), "TEXT") == 0);
    assert(strcmp(corm_field_type_name(CORM_BLOB), "BLOB") == 0);
    assert(strcmp(corm_field_type_name(CORM_BOOL), "BOOL") == 0);
    assert(strcmp(corm_field_type_name(CORM_DATETIME), "DATETIME") == 0);
    assert(strcmp(corm_field_type_name(CORM_JSON), "JSON") == 0);
    assert(strcmp(corm_field_type_name(CORM_JSONB), "JSONB") == 0);
    assert(strcmp(corm_field_type_name((corm_field_type_t)99), "UNKNOWN") == 0);
    PASS();
}

static void
test_field_nullable(void)
{
    TEST("corm_field_is_nullable");
    assert(corm_field_is_nullable(&schema_user_fields[0]) == 0); /* id: PRIMARY */
    assert(corm_field_is_nullable(&schema_user_fields[1]) == 0); /* name: NOT_NULL */
    assert(corm_field_is_nullable(&schema_user_fields[2]) == 1); /* age: no flags */
    assert(corm_field_is_nullable(&schema_user_fields[6]) == 1); /* bio: TEXT, nullable */
    assert(corm_field_is_nullable(NULL) == 0);
    PASS();
}

static void
test_field_flags(void)
{
    TEST("corm_field_flags");
    assert(corm_field_flags(&schema_user_fields[0]) == (CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC));
    assert(corm_field_flags(&schema_user_fields[1]) == CORM_FLAG_NOT_NULL);
    assert(corm_field_flags(&schema_user_fields[2]) == 0);
    assert(corm_field_flags(NULL) == 0);
    PASS();
}

static void
test_field_encode_int(void)
{
    TEST("corm_field_encode INT");
    schema_user_t u;
    memset(&u, 0, sizeof(u));
    u.id = 42;

    char buf[128];
    assert(corm_field_encode(&schema_user_fields[0], &u, buf, sizeof(buf)) == CORM_OK);
    assert(strcmp(buf, "42") == 0);
    PASS();
}

static void
test_field_encode_string(void)
{
    TEST("corm_field_encode STRING");
    schema_user_t u;
    memset(&u, 0, sizeof(u));
    strncpy(u.name, "Alice", sizeof(u.name) - 1);

    char buf[128];
    assert(corm_field_encode(&schema_user_fields[1], &u, buf, sizeof(buf)) == CORM_OK);
    assert(strcmp(buf, "Alice") == 0);
    PASS();
}

static void
test_field_encode_double(void)
{
    TEST("corm_field_encode DOUBLE");
    schema_user_t u;
    memset(&u, 0, sizeof(u));
    u.score = 3.14;

    char buf[128];
    assert(corm_field_encode(&schema_user_fields[3], &u, buf, sizeof(buf)) == CORM_OK);
    assert(strcmp(buf, "3.14") == 0);
    PASS();
}

static void
test_field_encode_bool(void)
{
    TEST("corm_field_encode BOOL");
    schema_user_t u;
    memset(&u, 0, sizeof(u));
    u.active = true;

    char buf[128];
    assert(corm_field_encode(&schema_user_fields[4], &u, buf, sizeof(buf)) == CORM_OK);
    assert(strcmp(buf, "true") == 0);

    u.active = false;
    assert(corm_field_encode(&schema_user_fields[4], &u, buf, sizeof(buf)) == CORM_OK);
    assert(strcmp(buf, "false") == 0);
    PASS();
}

static void
test_field_encode_null_string(void)
{
    TEST("corm_field_encode NULL string/TEXT");
    schema_user_t u;
    memset(&u, 0, sizeof(u));
    /* name is empty, bio is NULL */

    char buf[128];
    corm_field_encode(&schema_user_fields[1], &u, buf, sizeof(buf));
    assert(strcmp(buf, "") == 0);

    corm_field_encode(&schema_user_fields[6], &u, buf, sizeof(buf));
    assert(strcmp(buf, "") == 0);
    PASS();
}

static void
test_field_decode_int(void)
{
    TEST("corm_field_decode INT");
    schema_user_t u;
    memset(&u, 0, sizeof(u));

    assert(corm_field_decode(&schema_user_fields[0], &u, "99") == CORM_OK);
    assert(u.id == 99);
    PASS();
}

static void
test_field_decode_string(void)
{
    TEST("corm_field_decode STRING");
    schema_user_t u;
    memset(&u, 0, sizeof(u));

    assert(corm_field_decode(&schema_user_fields[1], &u, "Bob") == CORM_OK);
    assert(strcmp(u.name, "Bob") == 0);
    PASS();
}

static void
test_field_decode_bool(void)
{
    TEST("corm_field_decode BOOL");
    schema_user_t u;
    memset(&u, 0, sizeof(u));

    assert(corm_field_decode(&schema_user_fields[4], &u, "true") == CORM_OK);
    assert(u.active == true);

    assert(corm_field_decode(&schema_user_fields[4], &u, "false") == CORM_OK);
    assert(u.active == false);

    assert(corm_field_decode(&schema_user_fields[4], &u, "1") == CORM_OK);
    assert(u.active == true);
    PASS();
}

static void
test_field_blob_hex_roundtrip_and_rejects(void)
{
    TEST("BLOB field encode/decode hex symmetry + placeholder rejection");
    schema_user_t u;
    memset(&u, 0, sizeof(u));
    for (size_t i = 0; i < sizeof(u.avatar); i++) {
        u.avatar[i] = (unsigned char)(0x10 + i);
    }

    /* encode must emit hex that decodes back losslessly */
    char buf[128];
    assert(corm_field_encode(&schema_user_fields[7], &u, buf, sizeof(buf)) == CORM_OK);
    assert(strlen(buf) == sizeof(u.avatar) * 2);

    schema_user_t v;
    memset(&v, 0, sizeof(v));
    assert(corm_field_decode(&schema_user_fields[7], &v, buf) == CORM_OK);
    assert(memcmp(v.avatar, u.avatar, sizeof(u.avatar)) == 0);

    /* legacy "<blob N bytes>" placeholder carries no data: fail closed */
    memset(&v, 0, sizeof(v));
    assert(corm_field_decode(&schema_user_fields[7], &v, "<blob 32 bytes>") == CORM_ERR_TYPE);
    assert(v.avatar[0] == 0);

    /* malformed hex and wrong length fail closed */
    assert(corm_field_decode(&schema_user_fields[7], &v, "zz") == CORM_ERR_TYPE);
    assert(corm_field_decode(&schema_user_fields[7], &v, "abc") == CORM_ERR_TYPE);
    char too_long[70];
    memset(too_long, 'a', 66); /* even hex length: 33 bytes > 32 */
    too_long[66] = '\0';
    assert(corm_field_decode(&schema_user_fields[7], &v, too_long) == CORM_ERR_BOUNDS);

    /* empty string means zeroed blob */
    assert(corm_field_decode(&schema_user_fields[7], &v, "") == CORM_OK);
    assert(v.avatar[0] == 0);

    /* encode into a buffer too small for hex must report BOUNDS, not truncate silently */
    char tiny[8];
    assert(corm_field_encode(&schema_user_fields[7], &u, tiny, sizeof(tiny)) == CORM_ERR_BOUNDS);
    PASS();
}

static void
test_field_decode_datetime_invalid(void)
{
    TEST("corm_field_decode DATETIME propagates parse errors");
    schema_user_t u;
    memset(&u, 0, sizeof(u));

    assert(corm_field_decode(&schema_user_fields[5], &u, "not-a-date") == CORM_ERR_TYPE);
    assert(u.created_at == 0);

    assert(corm_field_decode(&schema_user_fields[5], &u, "2024-01-15T10:30:00Z") == CORM_OK);
    assert(u.created_at > 0);
    PASS();
}

static void
test_field_encode_null_record(void)
{
    TEST("corm_field_encode NULL record");
    char buf[128];
    assert(corm_field_encode(&schema_user_fields[0], NULL, buf, sizeof(buf)) == CORM_ERR_NULL);
    PASS();
}

static void
test_model_to_json(void)
{
    TEST("corm_model_to_json");
    schema_user_t u;
    memset(&u, 0, sizeof(u));
    u.id = 1;
    strncpy(u.name, "Alice", sizeof(u.name) - 1);
    u.age = 30;
    u.score = 9.5;
    u.active = true;
    u.created_at = 0;
    u.bio = NULL;
    memset(u.avatar, 0, sizeof(u.avatar));

    char* json = NULL;
    assert(corm_model_to_json(&schema_user_model, &u, &json) == CORM_OK);
    assert(json != NULL);

    /* Check that all fields are present */
    assert(strstr(json, "\"id\"") != NULL);
    assert(strstr(json, "1") != NULL);
    assert(strstr(json, "\"name\"") != NULL);
    assert(strstr(json, "\"Alice\"") != NULL);
    assert(strstr(json, "\"age\"") != NULL);
    assert(strstr(json, "30") != NULL);
    assert(strstr(json, "\"score\"") != NULL);
    assert(strstr(json, "9.5") != NULL);
    assert(strstr(json, "\"active\"") != NULL);
    assert(strstr(json, "true") != NULL);
    assert(strstr(json, "\"avatar\"") != NULL);

    printf("    JSON: %s\n", json);
    corm_free(json);
    PASS();
}

static void
test_model_to_json_special_chars(void)
{
    TEST("corm_model_to_json escapes special chars");
    schema_user_t u;
    memset(&u, 0, sizeof(u));
    u.id = 2;
    strncpy(u.name, "O'Brien\n\"hero\"", sizeof(u.name) - 1);
    u.age = 0;
    u.active = false;

    char* json = NULL;
    assert(corm_model_to_json(&schema_user_model, &u, &json) == CORM_OK);
    assert(json != NULL);

    /* Backslash and quote should be escaped */
    assert(strstr(json, "\\n") != NULL);
    assert(strstr(json, "\\'") == NULL); /* single quote doesn't need escaping in JSON */
    assert(strstr(json, "\\\"") != NULL);

    corm_free(json);
    PASS();
}

static void
test_model_from_json(void)
{
    TEST("corm_model_from_json");
    schema_user_t u;
    memset(&u, 0, sizeof(u));
    u.id = 999; /* will be overwritten */

    const char* json =
        "{\"id\" : 42, \"name\" : \"Charlie\", \"age\" : 25, "
        "\"score\" : 8.5, \"active\" : true, \"created_at\" : \"2024-01-15T10:30:00Z\", "
        "\"bio\" : null, \"avatar\" : \"abababababababababababababababab"
        "abababababababababababababababab\"}";

    corm_err_t err = corm_model_from_json(&schema_user_model, &u, json);
    assert(err == CORM_OK);
    assert(u.id == 42);
    assert(strcmp(u.name, "Charlie") == 0);
    for (size_t i = 0; i < sizeof(u.avatar); i++) {
        assert(u.avatar[i] == 0xAB); /* hex avatar decoded losslessly */
    }
    assert(u.age == 25);
    assert(u.active == true);
    assert(fabs(u.score - 8.5) < 0.001);
    assert(u.age == 25);
    assert(fabs(u.score - 8.5) < 0.001);
    assert(u.active == true);
    PASS();
}

static void
test_model_from_json_missing_fields(void)
{
    TEST("corm_model_from_json missing fields");
    schema_user_t u;
    memset(&u, 0, sizeof(u));
    u.id = 100;
    strncpy(u.name, "Original", sizeof(u.name) - 1);

    const char* json = "{\"age\" : 50}";
    assert(corm_model_from_json(&schema_user_model, &u, json) == CORM_OK);
    assert(u.id == 100);                     /* unchanged */
    assert(strcmp(u.name, "Original") == 0); /* unchanged */
    assert(u.age == 50);                     /* updated */
    PASS();
}

static void
test_model_to_proto(void)
{
    TEST("corm_model_to_proto");
    char buf[1024];

    int n = corm_model_to_proto(&schema_user_model, buf, sizeof(buf));
    assert(n > 0);

    /* Check message name */
    assert(strstr(buf, "message SchemaUsers") != NULL);

    /* Check fields */
    assert(strstr(buf, "int32 id") != NULL);
    assert(strstr(buf, "string name") != NULL);
    assert(strstr(buf, "int32 age") != NULL);
    assert(strstr(buf, "double score") != NULL);
    assert(strstr(buf, "bool active") != NULL);
    assert(strstr(buf, "int64 created_at") != NULL);
    assert(strstr(buf, "string bio") != NULL);
    assert(strstr(buf, "bytes avatar") != NULL);

    /* required fields (NOT_NULL) */
    assert(strstr(buf, "required string name") != NULL);
    assert(strstr(buf, "required bool active") != NULL);
    assert(strstr(buf, "required int64 created_at") != NULL);

    printf("    PROTO:\n%s", buf);
    PASS();
}

static void
test_model_to_proto_null_buf(void)
{
    TEST("corm_model_to_proto null buf (size query)");
    int n = corm_model_to_proto(&schema_user_model, NULL, 0);
    assert(n > 0); /* returns required size */
    PASS();
}

static void
test_model_to_proto_small_buf(void)
{
    TEST("corm_model_to_proto small buf");
    char buf[10];
    int  n = corm_model_to_proto(&schema_user_model, buf, sizeof(buf));
    assert(n == -1); /* buffer too small */
    PASS();
}

static void
test_model_to_openapi(void)
{
    TEST("corm_model_to_openapi");
    char buf[2048];

    assert(corm_model_to_openapi(&schema_user_model, buf, sizeof(buf)) == CORM_OK);

    /* Check structure */
    assert(strstr(buf, "\"type\":\"object\"") != NULL);
    assert(strstr(buf, "\"properties\"") != NULL);
    assert(strstr(buf, "\"required\"") != NULL);

    /* Check field types */
    assert(strstr(buf, "\"id\"") != NULL);
    assert(strstr(buf, "\"type\":\"integer\"") != NULL);
    assert(strstr(buf, "\"name\"") != NULL);
    assert(strstr(buf, "\"type\":\"string\"") != NULL);
    assert(strstr(buf, "\"score\"") != NULL);
    assert(strstr(buf, "\"type\":\"number\"") != NULL);
    assert(strstr(buf, "\"active\"") != NULL);
    assert(strstr(buf, "\"type\":\"boolean\"") != NULL);
    assert(strstr(buf, "\"avatar\"") != NULL);

    /* Check description */
    assert(strstr(buf, "\"description\":\"Unique identifier\"") != NULL);
    assert(strstr(buf, "\"description\":\"User display name\"") != NULL);

    /* Check datetime format */
    assert(strstr(buf, "\"format\":\"date-time\"") != NULL);

    /* Check required array */
    assert(strstr(buf, "\"required\":[\"id\",\"name\",\"active\",\"created_at\"]") != NULL);

    printf("    OPENAPI: %s\n", buf);
    PASS();
}

static void
test_model_to_openapi_small_buf(void)
{
    TEST("corm_model_to_openapi small buf");
    char buf[4];
    assert(corm_model_to_openapi(&schema_user_model, buf, sizeof(buf)) == CORM_ERR_BOUNDS);
    PASS();
}

static void
test_model_to_openapi_null(void)
{
    TEST("corm_model_to_openapi null args");
    char buf[256];
    assert(corm_model_to_openapi(NULL, buf, sizeof(buf)) == CORM_ERR_NULL);
    assert(corm_model_to_openapi(&schema_user_model, NULL, sizeof(buf)) == CORM_ERR_NULL);
    PASS();
}

/* ── Model with hostile column names (OpenAPI escaping regression) ── */

typedef struct {
    int  id;
    char name[64];
} openapi_esc_t;

static corm_field_t openapi_esc_fields[] = {
    {
     .name = "id",
     .type = CORM_INT,
     .offset = offsetof(openapi_esc_t, id),
     .size = sizeof(int),
     .flags = CORM_FLAG_PRIMARY | CORM_FLAG_NOT_NULL,
     .label = "ID",
     .description = "ok",
     },
    {
     .name = "na\"me\ttab",
     .type = CORM_STRING,
     .offset = offsetof(openapi_esc_t,            name),
     .size = sizeof(((openapi_esc_t*)0)->name),
     .flags = CORM_FLAG_NOT_NULL,
     .label = "L",
     .description = "d",
     },
};

static corm_model_t openapi_esc_model = {
    .table_name = "esc",
    .struct_size = sizeof(openapi_esc_t),
    .fields = openapi_esc_fields,
    .field_count = 2,
    .primary_key = &openapi_esc_fields[0],
};

static void
test_model_to_openapi_escapes_field_names(void)
{
    TEST("corm_model_to_openapi escapes field names");
    char       buf[1024];
    corm_err_t rc = corm_model_to_openapi(&openapi_esc_model, buf, sizeof(buf));
    assert(rc == CORM_OK);
    /* properties key must be a single escaped JSON string */
    assert(strstr(buf, "\"na\\\"me\\ttab\":{") != NULL);
    /* required array entry must be escaped too */
    assert(strstr(buf, "\"required\":[\"id\",\"na\\\"me\\ttab\"]") != NULL);
    /* the raw unescaped form must not appear anywhere */
    assert(strstr(buf, "\"na\"me\ttab\"") == NULL);
    PASS();
}

static void
test_custom_encode_decode(void)
{
    TEST("custom encode/decode functions");

    /* Define a field with custom encoder */
    corm_field_t custom_field = {
        .name = "custom_val",
        .type = CORM_INT,
        .offset = offsetof(schema_user_t, id),
        .size = sizeof(int),
        .flags = 0,
        .default_value = NULL,
        .fk_ref = NULL,
        .label = NULL,
        .description = NULL,
        .encode = NULL,
        .decode = NULL,
    };

    /* Use default encoder */
    schema_user_t u;
    u.id = 123;
    char buf[64];
    assert(corm_field_encode(&custom_field, &u, buf, sizeof(buf)) == CORM_OK);
    assert(strcmp(buf, "123") == 0);

    assert(corm_field_decode(&custom_field, &u, "456") == CORM_OK);
    assert(u.id == 456);
    PASS();
}

static void
test_json_roundtrip(void)
{
    TEST("JSON roundtrip");
    schema_user_t original;
    memset(&original, 0, sizeof(original));
    original.id = 7;
    strncpy(original.name, "RoundTrip", sizeof(original.name) - 1);
    original.age = 42;
    original.score = 3.14;
    original.active = true;
    for (size_t i = 0; i < sizeof(original.avatar); i++) {
        original.avatar[i] = (unsigned char)i;
    }

    char* json = NULL;
    assert(corm_model_to_json(&schema_user_model, &original, &json) == CORM_OK);
    assert(json != NULL);

    schema_user_t restored;
    memset(&restored, 0, sizeof(restored));
    assert(corm_model_from_json(&schema_user_model, &restored, json) == CORM_OK);

    assert(restored.id == original.id);
    assert(strcmp(restored.name, original.name) == 0);
    assert(restored.age == original.age);
    assert(fabs(restored.score - original.score) < 0.001);
    assert(restored.active == original.active);
    assert(memcmp(restored.avatar, original.avatar, sizeof(original.avatar)) == 0);

    corm_free(json);
    corm_free(restored.bio);
    PASS();
}

static void
test_text_field_json(void)
{
    TEST("TEXT field JSON roundtrip");
    schema_user_t u;
    memset(&u, 0, sizeof(u));
    u.id = 3;
    u.bio = corm_strdup("Hello world");

    char* json = NULL;
    assert(corm_model_to_json(&schema_user_model, &u, &json) == CORM_OK);
    assert(strstr(json, "Hello world") != NULL);

    schema_user_t u2;
    memset(&u2, 0, sizeof(u2));
    assert(corm_model_from_json(&schema_user_model, &u2, json) == CORM_OK);
    assert(strcmp(u2.bio, "Hello world") == 0);

    corm_free(json);
    corm_free(u.bio);
    corm_free(u2.bio);
    PASS();
}

static void
test_field_count_null(void)
{
    TEST("corm_model_field_count null model");
    assert(corm_model_field_count(NULL) == 0);
    PASS();
}

static void
test_json_comma_nested_and_escapes(void)
{
    TEST("corm_model_from_json handles commas, nested objects, trailing backslash, escapes");
    schema_user_t u;
    memset(&u, 0, sizeof(u));

    /* Value containing comma and brace before target field 'age' */
    const char* json1 = "{\"bio\": \"hello, } world\", \"extra\": {\"k\": \"v, }\"}, \"age\": 42, "
                        "\"name\": \"A\\b\\f\\/B\"}";
    assert(corm_model_from_json(&schema_user_model, &u, json1) == CORM_OK);
    assert(u.age == 42);
    assert(strcmp(u.name, "A\b\f/B") == 0);
    corm_free(u.bio);

    /* Truncated trailing backslash must not over-read */
    memset(&u, 0, sizeof(u));
    const char* bad_json = "{\"name\":\"abc\\";
    assert(corm_model_from_json(&schema_user_model, &u, bad_json) == CORM_OK);

    /* OpenAPI small buffer with description must return BOUNDS without overflow */
    char small[40];
    assert(corm_model_to_openapi(&schema_user_model, small, sizeof(small)) == CORM_ERR_BOUNDS);
    PASS();
}

static void
test_sec65_json_scope_nul_and_bounds(void)
{
    TEST("[SEC-65] json_find_key single object scope, NUL escape & truncation guards");
    schema_user_t u;
    memset(&u, 0, sizeof(u));

    /* Sibling object key must NOT bleed into first object scope */
    const char* multi_obj = "{\"id\": 1}{\"name\": \"hijacked\"}";
    assert(corm_model_from_json(&schema_user_model, &u, multi_obj) == CORM_OK);
    assert(u.id == 1);
    assert(u.name[0] == '\0');

    /* Embedded \u0000 must fail closed */
    memset(&u, 0, sizeof(u));
    const char* nul_json = "{\"name\": \"ab\\u0000cd\"}";
    assert(corm_model_from_json(&schema_user_model, &u, nul_json) == CORM_ERR_TYPE);

    /* Oversized string (> field->size or >= 512 JSON token) returns CORM_ERR_BOUNDS */
    char long_str[128];
    memset(long_str, 'A', sizeof(long_str) - 1);
    long_str[sizeof(long_str) - 1] = '\0';
    assert(corm_field_decode(&schema_user_fields[1], &u, long_str) == CORM_ERR_BOUNDS);

    char huge_json[700];
    snprintf(huge_json, sizeof(huge_json), "{\"name\": \"");
    size_t pos = strlen(huge_json);
    memset(huge_json + pos, 'B', 550);
    snprintf(huge_json + pos + 550, sizeof(huge_json) - pos - 550, "\"}");
    assert(corm_model_from_json(&schema_user_model, &u, huge_json) == CORM_ERR_BOUNDS);

    PASS();
}

static void
test_prod25_json_dynamic_nan_and_jsonb(void)
{
    TEST("PROD-25 dynamic JSON (>512B TEXT), NaN reject, and CORM_JSONB");
    typedef struct {
        int    id;
        char*  bio;
        char*  meta;
        double score;
    } P25Doc;
    static corm_field_t p25_fields[] = {
        CORM_FIELD(P25Doc, id, CORM_INT, CORM_FLAG_PRIMARY, NULL),
        CORM_FIELD(P25Doc, bio, CORM_TEXT, 0, NULL),
        CORM_FIELD(P25Doc, meta, CORM_JSONB, 0, NULL),
        CORM_FIELD(P25Doc, score, CORM_DOUBLE, 0, NULL),
    };
    static corm_model_t p25_model = {
        .table_name = "p25_docs",
        .struct_size = sizeof(P25Doc),
        .fields = p25_fields,
        .field_count = 4,
        .primary_key = &p25_fields[0],
    };

    char* big_bio = (char*)malloc(800);
    assert(big_bio != NULL);
    memset(big_bio, 'X', 799);
    big_bio[799] = '\0';

    P25Doc d = {.id = 7, .bio = big_bio, .meta = "{\"k\":1}", .score = 12.25};
    char*  json = NULL;
    assert(corm_model_to_json(&p25_model, &d, &json) == CORM_OK);
    assert(json != NULL && strlen(json) > 800);

    P25Doc decoded = {0};
    assert(corm_model_from_json(&p25_model, &decoded, json) == CORM_OK);
    assert(decoded.id == 7);
    assert(decoded.bio && strlen(decoded.bio) == 799);
    assert(decoded.meta && strcmp(decoded.meta, "{\"k\":1}") == 0);
    assert(decoded.score == 12.25);

    /* Non-finite double (NaN) fails closed instead of generating invalid JSON */
    d.score = NAN;
    char* bad_json = NULL;
    assert(corm_model_to_json(&p25_model, &d, &bad_json) == CORM_ERR_TYPE);
    assert(bad_json == NULL);

    corm_free(decoded.bio);
    corm_free(decoded.meta);
    corm_free(json);
    free(big_bio);
    PASS();
}

/* ── Main ── */

int
main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    printf("Running model schema metadata tests...\n");

    test_field_count();
    test_field_count_null();
    test_field_at();
    test_field_type_name();
    test_field_nullable();
    test_field_flags();
    test_field_encode_int();
    test_field_encode_string();
    test_field_encode_double();
    test_field_encode_bool();
    test_field_encode_null_string();
    test_field_encode_null_record();
    test_field_decode_int();
    test_field_decode_string();
    test_field_decode_bool();
    test_field_blob_hex_roundtrip_and_rejects();
    test_field_decode_datetime_invalid();
    test_custom_encode_decode();
    test_model_to_json();
    test_model_to_json_special_chars();
    test_model_from_json();
    test_model_from_json_missing_fields();
    test_json_roundtrip();
    test_text_field_json();
    test_model_to_proto();
    test_model_to_proto_null_buf();
    test_model_to_proto_small_buf();
    test_model_to_openapi();
    test_model_to_openapi_small_buf();
    test_model_to_openapi_null();
    test_model_to_openapi_escapes_field_names();
    test_json_comma_nested_and_escapes();
    test_sec65_json_scope_nul_and_bounds();
    test_prod25_json_dynamic_nan_and_jsonb();

    printf("\nResults: %d passed, %d failed out of %d\n",
           tests_passed,
           tests_failed,
           tests_passed + tests_failed);

    return tests_failed > 0 ? 1 : 0;
}
