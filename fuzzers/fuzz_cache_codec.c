/* fuzzers/fuzz_cache_codec.c — fuzz entry point for binary cache result wire decoder */

#include "../src/cache/cache_internal.h"
#include "corm/corm_pub.h"

#include <stddef.h>
#include <stdint.h>

int
LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    if (size > 65536) {
        return 0;
    }

    corm_result_t* res = NULL;
    if (corm_cache_result_decode(data, size, &res) == CORM_OK && res) {
        uint8_t* reencoded = NULL;
        size_t   reencoded_len = 0;
        if (corm_cache_result_encode(res, &reencoded, &reencoded_len) && reencoded) {
            corm_free(reencoded);
        }
        corm_result_release(res);
    }

    return 0;
}
