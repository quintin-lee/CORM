/* fuzzers/fuzz_dialect.c — fuzz entry point for dialect.c */

#include "corm/corm_pub.h"
#include <stddef.h>
#include <string.h>

/* Fuzzer entry point: exercise corm_dialect_quote and
 * corm_dialect_placeholder_str with random data. */
int
LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    if (size == 0) {
        return 0;
    }

    /* Make the input null-terminated for safe string handling */
    size_t safe_size = size + 1;
    char*  copy = (char*)malloc(safe_size);
    if (!copy) {
        return 0;
    }
    memcpy(copy, data, size);
    copy[size] = '\0';

    /* Test corm_dialect_quote with backends */
    corm_dialect_quote(CORM_BACKEND_SQLITE, copy);
    corm_dialect_quote(CORM_BACKEND_MYSQL, copy);
    corm_dialect_quote(CORM_BACKEND_POSTGRES, copy);

    /* Test corm_dialect_placeholder_str with various indices */
    char buf[16];
    corm_dialect_placeholder_str(CORM_BACKEND_SQLITE, 0, buf, sizeof(buf));
    corm_dialect_placeholder_str(CORM_BACKEND_MYSQL, -1, buf, sizeof(buf));
    corm_dialect_placeholder_str(CORM_BACKEND_POSTGRES, 12345, buf, sizeof(buf));

    free(copy);
    return 0;
}