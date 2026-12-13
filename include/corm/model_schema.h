/**
 * @file model_schema.h
 * @brief Helpers mapping CORM field types to JSON Schema and Protocol Buffers type names.
 */
#ifndef CORM_MODEL_SCHEMA_H
#define CORM_MODEL_SCHEMA_H

#include "corm/model.h"

#ifdef __cplusplus
extern "C" {
#endif

/** JSON schema format string for a corm_field_type_t.
 *  Returns e.g. "integer", "string", "number", "boolean", "string (format: date-time)". */
CORM_API const char* corm_field_json_type(const corm_field_t* field);

/** protobuf scalar type name for a corm_field_type_t.
 *  Returns e.g. "int32", "string", "double", "bool", "int64", "bytes". */
CORM_API const char* corm_field_proto_type(const corm_field_t* field);

#ifdef __cplusplus
}
#endif

#endif /* CORM_MODEL_SCHEMA_H */
