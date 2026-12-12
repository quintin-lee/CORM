/**
 * @file cache_internal.h
 * @brief Private wire codec, SHA-256 query key hasher, and time helpers for src/cache/.
 */
#ifndef CORM_CACHE_PRIVATE_H
#define CORM_CACHE_PRIVATE_H

#include "corm/corm_pub.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

int64_t corm_cache_now_ms(void);
int64_t corm_cache_add_ttl_ms(int64_t now, int64_t ttl_ms);
bool    corm_cache_consttime_str_eq(const char* a, const char* b);

bool       corm_cache_result_encode(const corm_result_t* res, uint8_t** out_buf, size_t* out_len);
corm_err_t corm_cache_result_decode(const uint8_t* data, size_t len, corm_result_t** out);
bool       corm_cache_hash_query_sha256(const corm_t* db, const corm_query_t* q, char out_hex[65]);
bool       corm_cache_hash_table_sha256(const char* table, char out_hex[65]);

#endif
