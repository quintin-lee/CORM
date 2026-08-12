# RFC 0002 — Expression Tree

| Field      | Value                    |
|------------|--------------------------|
| **Number** | 0002                     |
| **Title**  | Expression Tree for Query Building |
| **Author** | Sisyphus <quintin>       |
| **Status** | Implemented              |
| **Created** | 2026-08-10               |
| **Updated** | 2026-08-10               |

## Summary

Add an expression tree AST (`corm_expr_t`) for building WHERE clauses programmatically, with visitor-based SQL generation and automatic parameter binding.

## Motivation

Current query builder requires string-based WHERE clauses:
```c
corm_query_where(q, "age > ? AND status = ?", ...);
```

This is error-prone:
- SQL injection risk if strings are concatenated
- No type safety — can't express `expr_and(expr_gt(col("age"), int(18)), ...)`
- Parameter ordering must match exactly

An expression tree lets users build conditions as typed AST nodes.

## Design

### AST Nodes

```c
typedef enum {
    CORM_EXPR_COLUMN,    /* column reference: corm_expr_column("age") */
    CORM_EXPR_LITERAL,   /* constant: corm_expr_int(42), corm_expr_text("foo") */
    CORM_EXPR_BINOP,     /* binary: corm_expr_eq(a, b), corm_expr_and(a, b) */
    CORM_EXPR_UNOP,      /* unary: corm_expr_is_null(a) */
    CORM_EXPR_NOT,       /* negation: corm_expr_not(a) */
} corm_expr_type_t;

typedef struct corm_expr {
    corm_expr_type_t type;
    union {
        struct { const char* name; } col;
        struct { corm_value_t value; } lit;
        struct { struct corm_expr* left; struct corm_expr* right; corm_expr_binop_t op; } bin;
        struct { struct corm_expr* operand; corm_expr_unop_t op; } unop;
    } data;
} corm_expr_t;
```

### Literals

| Constructor          | Type       | Renders As       | Params |
|---------------------|------------|------------------|--------|
| `corm_expr_int(n)`  | CORM_INT64 | inline `42`      | none   |
| `corm_expr_bool(b)` | CORM_BOOL  | inline `1`/`0`   | none   |
| `corm_expr_text(s)` | CORM_TEXT  | `?` placeholder  | binds s |
| `corm_expr_blob(d,l)`| CORM_BLOB | `?` placeholder  | binds d |
| `corm_expr_null()`  | NULL       | `NULL`           | none   |

### Binary Operations

`eq`, `neq`, `gt`, `ge`, `lt`, `le`, `like`, `and`, `or`, `is_null`, `is_not_null`

### Integration with Query Builder

```c
corm_query_t* q = corm_query_new(db, &model);
corm_query_op(q, CORM_OP_SELECT);

corm_expr_t* expr = corm_expr_and(
    corm_expr_gt(corm_expr_column("age"), corm_expr_int(18)),
    corm_expr_eq(corm_expr_column("status"), corm_expr_text("active"))
);

corm_query_where_expr(q, expr);  /* query now owns expr */

corm_find(q, &result);  /* auto-binds 'active' into params */
```

### SQL Generation

Visitor pattern: `corm_expr_render(expr, sql, bt, &param_idx)`

Dialect-aware placeholders:
- SQLite/MySQL: `?`
- PostgreSQL: `$1`, `$2`

### Parameter Binding

`corm_expr_bind_params(expr, query)` collects literal params from the expression tree into the query's param array. Called automatically during `corm_build_sql()`.

## Public API Surface

```c
// include/corm/expr.h
corm_expr_t* corm_expr_column(const char* name);
corm_expr_t* corm_expr_int(int64_t value);
corm_expr_t* corm_expr_text(const char* value);
corm_expr_t* corm_expr_blob(const void* data, size_t len);
corm_expr_t* corm_expr_bool(bool value);
corm_expr_t* corm_expr_null(void);

corm_expr_t* corm_expr_eq(corm_expr_t*, corm_expr_t*);
corm_expr_t* corm_expr_neq(corm_expr_t*, corm_expr_t*);
corm_expr_t* corm_expr_gt(corm_expr_t*, corm_expr_t*);
corm_expr_t* corm_expr_ge(corm_expr_t*, corm_expr_t*);
corm_expr_t* corm_expr_lt(corm_expr_t*, corm_expr_t*);
corm_expr_t* corm_expr_le(corm_expr_t*, corm_expr_t*);
corm_expr_t* corm_expr_like(corm_expr_t*, corm_expr_t*);

corm_expr_t* corm_expr_and(corm_expr_t*, corm_expr_t*);
corm_expr_t* corm_expr_or(corm_expr_t*, corm_expr_t*);
corm_expr_t* corm_expr_not(corm_expr_t*);

corm_expr_t* corm_expr_is_null(corm_expr_t*);
corm_expr_t* corm_expr_is_not_null(corm_expr_t*);

corm_err_t corm_expr_render(const corm_expr_t* expr, corm_strbuf_t* sql,
                            corm_backend_type_t bt, int* param_idx);
int        corm_expr_bind_params(corm_expr_t* expr, struct corm_query* q);
void       corm_expr_free(corm_expr_t* expr);
```

## Drawbacks

- Expression nodes are individually malloc'd (not arena-backed by default)
- AST ownership transfers to query — caller must not free expr after `corm_query_where_expr()`
- Complex expressions can produce hard-to-debug SQL

## Alternatives Considered

| Alternative | Pros | Cons | Why Rejected |
|-------------|------|------|--------------|
| Chain `corm_query_where_*` | Simpler API | No composition, no type safety | AST is more powerful |
| Lambda-based predicates | Flexible | Hard to serialize, no param binding | Too complex for C |
| JSON predicate DSL | Human-readable | Needs JSON parser | Overkill for C |

## Reference Implementation

Commit `607eacd` — feat(query): add expression tree API with auto-parameter binding.

## Related

- RFC 0001: Memory Arena — arena queries benefit from expression trees
