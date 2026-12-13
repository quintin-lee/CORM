/**
 * @file model.h
 * @brief ORM model/field/relation descriptors, struct reflection macros, and value accessors.
 */
#ifndef CORM_MODEL_H
#define CORM_MODEL_H

#include "corm/types.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Field flags bitmask values. OR together and pass to corm_field_t.flags. */
#define CORM_FLAG_PRIMARY (1 << 0)     /**< Part of the primary key */
#define CORM_FLAG_AUTOINC (1 << 1)     /**< Auto-incrementing integer */
#define CORM_FLAG_NOT_NULL (1 << 2)    /**< Column must not be NULL */
#define CORM_FLAG_UNIQUE (1 << 3)      /**< Column has a UNIQUE constraint */
#define CORM_FLAG_SOFT_DELETE (1 << 4) /**< Delete sets a timestamp instead of removing row */
#define CORM_FLAG_INDEX                                                                            \
    (1 << 5) /**< Create a database index on this column                         \
            */
#define CORM_FLAG_VERSION                                                                          \
    (1 << 6) /**< Optimistic lock version counter (CORM_INT or CORM_INT64, auto-incremented) */

struct corm_field;

/** Encode a field value into a human-readable string.
 *  Called by corm_field_encode(). If NULL, a default encoder based on type is used.
 *  buf must have at least bufsz bytes allocated. Returns CORM_OK on success. */
typedef corm_err_t (*corm_field_encode_fn)(const struct corm_field* field,
                                           const void*              record,
                                           char*                    buf,
                                           size_t                   bufsz);

/** Decode a field value from a human-readable string.
 *  Called by corm_field_decode(). If NULL, a default decoder based on type is used.
 *  src points to a NUL-terminated string. */
typedef corm_err_t (*corm_field_decode_fn)(const struct corm_field* field,
                                           void*                    record,
                                           const char*              src);

/** Describes a single column/field in an ORM model. */
typedef struct corm_field {
    const char*          name;          /**< Column name in the database */
    corm_field_type_t    type;          /**< CORM type (INT, STRING, BLOB, etc.) */
    size_t               offset;        /**< Byte offset in the C struct (use offsetof) */
    size_t               size;          /**< Storage size in bytes */
    unsigned int         flags;         /**< Bitwise OR of CORM_FLAG_* values */
    const char*          default_value; /**< Default SQL expression or NULL */
    const char*          fk_ref;        /**< FK target in \"table.column\" format, or NULL */
    const char*          label;         /**< Human-readable label (may be NULL) */
    const char*          description;   /**< Documentation string (may be NULL) */
    corm_field_encode_fn encode;        /**< Custom encoder (may be NULL) */
    corm_field_decode_fn decode;        /**< Custom decoder (may be NULL) */
    void*                _reserved[2];  /**< Reserved for 1.x ABI stability */
} corm_field_t;

struct corm;
/** Lifecycle hook for model operations. Return CORM_OK on success. */
typedef corm_err_t (*corm_hook_t)(struct corm* db, void* record);

/** Relation type for relation-preloading support. */
typedef enum {
    CORM_REL_HAS_ONE,   /**< One-to-one relationship */
    CORM_REL_HAS_MANY,  /**< One-to-many relationship */
    CORM_REL_BELONGS_TO /**< Many-to-one relationship */
} corm_relation_type_t;

/** Describes a relationship between two models. */
typedef struct {
    const char*          name;         /**< Relation name used in preload calls */
    corm_relation_type_t type;         /**< Cardinality of the relationship */
    const char*          target_table; /**< Target model table name */
    const char*          foreign_key;  /**< Foreign key column in the target table */
    void*                _reserved[2]; /**< Reserved for 1.x ABI stability */
} corm_relation_t;

/** ORM model definition mapping a C struct to a database table. */
struct corm_model {
    const char*   table_name;           /**< Database table name */
    size_t        struct_size;          /**< sizeof() the C struct */
    corm_field_t* fields;               /**< Array of field descriptors */
    int           field_count;          /**< Number of entries in fields[] */
    corm_field_t* primary_key;          /**< Pointer to the primary-key field in fields[] */
    corm_hook_t   before_create, after_create, before_update, after_update, before_delete,
        after_delete, after_find;       /**< Lifecycle hooks (may be NULL) */
    corm_relation_t* relations;         /**< Array of relation descriptors for preloading */
    int              relation_count;    /**< Number of entries in relations[] */
    corm_field_t**   primary_keys;      /**< Array of pointers to PK fields for composite
                                 keys (NULL if single PK) */
    int              primary_key_count; /**< Number of entries in primary_keys[] (0 = single
                           PK via primary_key) */
    void*            _reserved[2];      /**< Reserved for 1.x ABI stability */
};
typedef struct corm_model corm_model_t;

/** Validate model schema definition (checks non-null names, struct size, valid
 *  field identifiers, and duplicate field names). */
CORM_API corm_err_t corm_validate_model(const corm_model_t* model);

/** Get the number of fields in a model. */
CORM_API int corm_model_field_count(const corm_model_t* model);

/** Get a pointer to the field at index i (0-based).
 *  Returns NULL if i is out of range. */
CORM_API corm_field_t* corm_model_field_at(const corm_model_t* model, int i);

/** Get the type name string for a corm_field_type_t (e.g. "INT", "STRING"). */
CORM_API const char* corm_field_type_name(corm_field_type_t type);

/** Check if a field is nullable (no CORM_FLAG_NOT_NULL set). */
CORM_API int corm_field_is_nullable(const corm_field_t* field);

/** Get the flags bitmask of a field. */
CORM_API unsigned int corm_field_flags(const corm_field_t* field);

/** Encode a field value from a record into a string.
 *  Uses the field's custom encode function if set, otherwise uses a built-in default.
 *  buf must have at least bufsz bytes. Returns CORM_OK on success. */
CORM_API corm_err_t corm_field_encode(const corm_field_t* field,
                                      const void*         record,
                                      char*               buf,
                                      size_t              bufsz);

/** Decode a field value from a string into a record.
 *  Uses the field's custom decode function if set, otherwise uses a built-in default.
 *  Returns CORM_OK on success. */
CORM_API corm_err_t corm_field_decode(const corm_field_t* field, void* record, const char* src);

/** Serialize a model record to a JSON string.
 *  Allocates the output buffer with corm_malloc; caller must corm_free().
 *  Returns CORM_OK on success, sets *out to the allocated buffer. */
CORM_API corm_err_t corm_model_to_json(const corm_model_t* model, const void* record, char** out);

/** Deserialize a JSON string into a model record.
 *  Supports the JSON format produced by corm_model_to_json().
 *  Returns CORM_OK on success. */
CORM_API corm_err_t corm_model_from_json(const corm_model_t* model, void* record, const char* json);

/** Generate a protobuf .proto definition for a model.
 *  Writes to the provided buffer (bufsz bytes). Returns the number of bytes written
 *  (excluding NUL), or -1 if the buffer is too small.
 *  Example output:
 *    message User {
 *      int32 id = 1;
 *      string name = 2;
 *    }
 */
CORM_API int corm_model_to_proto(const corm_model_t* model, char* buf, size_t bufsz);

/** Generate an OpenAPI 3.0 schema fragment for a model.
 *  Writes JSON to the provided buffer. Returns CORM_OK on success.
 *  Output is a JSON object with "type", "properties", and optional "required" array. */
CORM_API corm_err_t corm_model_to_openapi(const corm_model_t* model, char* buf, size_t bufsz);

/** Convenience macro to define a corm_field_t from a struct type and field
 *  name.
 *
 *  Example: CORM_FIELD(user_t, name, CORM_STRING, CORM_FLAG_NOT_NULL, NULL)
 *
 *  Extended form with label and description:
 *  CORM_FIELD2(user_t, name, CORM_STRING, CORM_FLAG_NOT_NULL, NULL, "Name", "User name")
 */
#define CORM_FIELD(st, fn, ft, fl, def)                                                            \
    {.name = #fn,                                                                                  \
     .type = (ft),                                                                                 \
     .offset = offsetof(st, fn),                                                                   \
     .size = sizeof(((st*)0)->fn),                                                                 \
     .flags = (fl),                                                                                \
     .default_value = (def),                                                                       \
     .label = NULL,                                                                                \
     .description = NULL,                                                                          \
     .encode = NULL,                                                                               \
     .decode = NULL}

#define CORM_FIELD2(st, fn, ft, fl, def, lbl, desc)                                                \
    {.name = #fn,                                                                                  \
     .type = (ft),                                                                                 \
     .offset = offsetof(st, fn),                                                                   \
     .size = sizeof(((st*)0)->fn),                                                                 \
     .flags = (fl),                                                                                \
     .default_value = (def),                                                                       \
     .label = (lbl),                                                                               \
     .description = (desc),                                                                        \
     .encode = NULL,                                                                               \
     .decode = NULL}

#ifdef __cplusplus
}
#endif

#endif /* CORM_MODEL_H */
