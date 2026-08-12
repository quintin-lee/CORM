# RFC 0003 — Schema Metadata System

| Field      | Value                    |
|------------|--------------------------|
| **Number** | 0003                     |
| **Title**  | Schema Metadata & Serialization |
| **Author** | Sisyphus <quintin>       |
| **Status** | Implemented              |
| **Created** | 2026-08-11               |
| **Updated** | 2026-08-11               |

## Summary

Extend `corm_field_t` with documentation fields and encode/decode hooks, then add schema metadata APIs for JSON, protobuf, and OpenAPI serialization.

## Motivation

CORM models describe struct layouts but have no way to:
- Generate API documentation
- Export schema for external tools
- Serialize/deserialize records to/from JSON

A schema metadata system enables code generation, API docs, and interop.

## Design

### corm_field_t Extensions

```c
typedef struct corm_field {
    const char* name;
    corm_field_type_t type;
    size_t offset, size;
    unsigned int flags;
    const char* default_value, *fk_ref;
    const char* label;            /* NEW: human-readable name */
    const char* description;      /* NEW: field documentation */
    corm_field_encode_fn encode;  /* NEW: custom serializer */
    corm_field_decode_fn decode;  /* NEW: custom deserializer */
} corm_field_t;

/* Helper macro with doc fields */
#define CORM_FIELD2(st, fn, ft, fl, def, lbl, desc) \
    { .name=#fn, .type=ft, .offset=offsetof(st,fn), .size=sizeof(((st*)0)->fn), \
      .flags=fl, .default_value=def, .label=lbl, .description=desc, \
      .encode=NULL, .decode=NULL }
```

### New Public API

```c
// include/corm/model_schema.h
int corm_model_field_count(const corm_model_t* model);
const corm_field_t* corm_model_field_at(const corm_model_t* model, int index);
const char* corm_field_type_name(corm_field_type_t type);
bool corm_field_is_nullable(const corm_field_t* f);
unsigned int corm_field_flags(const corm_field_t* f);

/* Encode/decode with custom hooks */
corm_err_t corm_field_encode(const corm_field_t* f, const void* record, char* buf, size_t cap);
corm_err_t corm_field_decode(const corm_field_t* f, void* record, const char* val);

/* Serialization */
corm_err_t corm_model_to_json(const corm_model_t* model, const void* record, char** out);
corm_err_t corm_model_from_json(const corm_model_t* model, void* record, const char* json);
corm_err_t corm_model_to_proto(const corm_model_t* model, char* buf, size_t bufsz);
corm_err_t corm_model_to_openapi(const corm_model_t* model, char** out);
```

### JSON Serialization

```c
// Output for a user record:
{"id":1,"name":"Alice","age":30,"score":9.5,"active":true,
 "created_at":"1970-01-01T00:00:00Z","bio":"","avatar":"<blob 32 bytes>"}
```

Minimal hand-rolled JSON parser — no external deps.

### Protobuf Generation

```protobuf
message SchemaUsers {
  optional int32 id = 1;
  required string name = 2;
  optional int32 age = 3;
  optional double score = 4;
  optional bool active = 5;
  optional int64 created_at = 6;
  optional string bio = 7;
  optional bytes avatar = 8;
}
```

Table name → PascalCase message name. NOT_NULL fields → `required`.

### OpenAPI Generation

```json
{
  "type": "object",
  "properties": {
    "id": {"type": "integer", "description": "Unique identifier"},
    "name": {"type": "string", "description": "User name"},
    ...
  },
  "required": ["id", "name", "active", "created_at"]
}
```

## Benchmarks

JSON encode/decode for a 8-field struct: ~500ns on modern CPU. Negligible vs I/O.

## Public API Surface

New header: `include/corm/model_schema.h`
New source: `src/model_schema.c`

All functions in `corm_model_schema.h` are new — no existing API changes except `corm_field_t` extension.

## Drawbacks

- `corm_field_t` struct grew by 32 bytes (4 pointers) — increases model size
- JSON parser is minimal — doesn't support arrays, nested objects
- Protobuf output is text-only — no `.proto` file generation (future work)

## Alternatives Considered

| Alternative | Pros | Cons | Why Rejected |
|-------------|------|------|--------------|
| cJSON/libjson | Feature-rich | External dep | CORM targets zero-dep |
| flatbuffers | Zero-copy | Overkill for ORM | Schema introspection enough |
| protobuf-c | Industry standard | Heavy dependency | Custom generator simpler |

## Reference Implementation

Commit `a92f2d3` — feat(schema): add Schema Metadata System with JSON/proto/OpenAPI generators.

## Related

- RFC 0002: Expression Tree — expression literals render as JSON-safe values
