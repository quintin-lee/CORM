/* fuzzers/fuzz_dialect.c — fuzz entry point for dialect helpers and JSON decoding */

#include "corm/corm_pub.h"
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    int64_t id;
    char    name[64];
} fuzz_json_row_t;

static corm_field_t fuzz_json_fields[] = {
    CORM_FIELD(fuzz_json_row_t, id, CORM_INT64, CORM_FLAG_PRIMARY, NULL),
    CORM_FIELD(fuzz_json_row_t, name, CORM_STRING, 0, NULL),
};

static corm_model_t fuzz_json_model = {
    .table_name = "fuzz_json",
    .struct_size = sizeof(fuzz_json_row_t),
    .fields = fuzz_json_fields,
    .field_count = 2,
    .primary_key = &fuzz_json_fields[0],
};

int
LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    if (size == 0 || size > 8192) {
        return 0;
    }

    char* copy = (char*)malloc(size + 1);
    if (!copy) {
        return 0;
    }
    memcpy(copy, data, size);
    copy[size] = '\0';

    corm_dialect_quote(CORM_BACKEND_SQLITE, copy);
    corm_dialect_quote(CORM_BACKEND_MYSQL, copy);
    corm_dialect_quote(CORM_BACKEND_POSTGRES, copy);
    corm_dialect_quote(CORM_BACKEND_MONGODB, copy);
    corm_dialect_quote(CORM_BACKEND_ORACLE, copy);

    char buf[32];
    int  idx = (int)(unsigned char)data[0] - 16;
    corm_dialect_placeholder_str(CORM_BACKEND_SQLITE, idx, buf, sizeof(buf));
    corm_dialect_placeholder_str(CORM_BACKEND_MYSQL, idx, buf, sizeof(buf));
    corm_dialect_placeholder_str(CORM_BACKEND_POSTGRES, idx, buf, sizeof(buf));
    corm_dialect_placeholder_str(CORM_BACKEND_ORACLE, idx, buf, sizeof(buf));
    corm_dialect_type_name_str(CORM_BACKEND_POSTGRES,
                               (corm_field_type_t)((unsigned char)data[0] % 12),
                               size,
                               buf,
                               sizeof(buf));
    corm_dialect_type_name_str(CORM_BACKEND_ORACLE,
                               (corm_field_type_t)((unsigned char)data[0] % 12),
                               size,
                               buf,
                               sizeof(buf));

    fuzz_json_row_t row;
    memset(&row, 0, sizeof(row));
    (void)corm_model_from_json(&fuzz_json_model, &row, copy);

    free(copy);
    return 0;
}
