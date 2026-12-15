/**
 * @file model_internal.h
 * @brief Internal declarations shared by the model serialization translation units
 *        (model_schema.c, model_json.c).
 */
#ifndef CORM_MODEL_INTERNAL_H
#define CORM_MODEL_INTERNAL_H

#include "corm/corm.h"

/** Byte length of the JSON-escaped form of s[0..len). */
size_t corm__model_json_escape_len(const char* s, size_t len);

/** Write the JSON-escaped form of s[0..len) into dst (NUL-terminated).
 *  dst must have room for corm__model_json_escape_len(s, len) + 1 bytes. */
void corm__model_json_escape(char* dst, const char* s, size_t len);

#endif /* CORM_MODEL_INTERNAL_H */
