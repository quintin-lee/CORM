/* fuzzers/fuzz_validate.c — fuzz entry point for SQL clause validators and ISO datetime parser */

#include "../src/internal/corm_internal.h"
#include "corm/corm_pub.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int
LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    if (size == 0 || size > 4096) {
        return 0;
    }

    char* copy = (char*)malloc(size + 1);
    if (!copy) {
        return 0;
    }
    memcpy(copy, data, size);
    copy[size] = '\0';

    (void)corm_is_simple_identifier(copy);
    (void)corm_is_valid_order_clause(copy);
    (void)corm_is_valid_returning_clause(copy);
    (void)corm_is_valid_conflict_cols(copy);
    (void)corm_is_valid_conflict_action(copy);
    (void)corm_is_valid_join_clause(copy);
    (void)corm_is_valid_group_clause(copy);
    (void)corm_is_valid_having_clause(copy);
    (void)corm_is_valid_set_expr(copy);

    corm_err_t dt_err = CORM_OK;
    (void)corm_datetime_from_iso(copy, &dt_err);

    free(copy);
    return 0;
}
