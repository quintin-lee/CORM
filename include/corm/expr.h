/**
 * @file expr.h
 * @brief Parameterized SQL expression tree AST constructors, predicates, and rendering helpers.
 */
#ifndef CORM_EXPR_H
#define CORM_EXPR_H

#ifdef __cplusplus
extern "C" {
#endif

#include "strbuf.h"
#include "types.h"

struct corm_query; /* forward decl — corm_expr_bind_params needs full type */

/**
 * Expression node types.
 *
 * CORM_EXPR_COLUMN   — unquoted column name (safe: caller guarantees valid id)
 * CORM_EXPR_LITERAL  — immutable corm_value_t owned by caller
 * CORM_EXPR_BINOP    — left + op + right
 * CORM_EXPR_UNOP     — op + operand
 * CORM_EXPR_NOT      — logical negation of operand
 */
typedef enum {
    CORM_EXPR_COLUMN,
    CORM_EXPR_LITERAL,
    CORM_EXPR_BINOP,
    CORM_EXPR_UNOP,
    CORM_EXPR_NOT,
    CORM_EXPR_LIST,
    CORM_EXPR_SUBQUERY, /**< Scalar subquery: (SELECT ...) */
    CORM_EXPR_EXISTS,   /**< EXISTS (SELECT ...) */
} corm_expr_type_t;

typedef struct corm_expr corm_expr_t;

/** Binary operators for CORM_EXPR_BINOP. */
typedef enum {
    CORM_EXPR_OP_EQ,   /**< = */
    CORM_EXPR_OP_NEQ,  /**< <> */
    CORM_EXPR_OP_GT,   /**< > */
    CORM_EXPR_OP_GE,   /**< >= */
    CORM_EXPR_OP_LT,   /**< < */
    CORM_EXPR_OP_LE,   /**< <= */
    CORM_EXPR_OP_AND,  /**< AND */
    CORM_EXPR_OP_OR,   /**< OR */
    CORM_EXPR_OP_LIKE, /**< LIKE */
    CORM_EXPR_OP_IN,   /**< IN (right = array expr) */
} corm_expr_binop_t;

/** Unary operators for CORM_EXPR_UNOP / CORM_EXPR_NOT. */
typedef enum {
    CORM_EXPR_UNOP_IS_NULL,     /**< IS NULL */
    CORM_EXPR_UNOP_IS_NOT_NULL, /**< IS NOT NULL */
} corm_expr_unop_t;

/* ── Node structures ── */

/** A leaf expression holding a SQL identifier (column name). */
typedef struct {
    corm_expr_type_t type;
    const char*      name; /**< Quoted or unquoted — treated as identifier */
} corm_expr_column_t;

/** A leaf expression holding a constant value. */
typedef struct {
    corm_expr_type_t type;
    corm_value_t     value;
} corm_expr_literal_t;

/** A binary operator expression. */
typedef struct {
    corm_expr_type_t  type;
    corm_expr_binop_t op;
    corm_expr_t*      left;
    corm_expr_t*      right;
} corm_expr_binop_data;

/** A unary operator expression (IS NULL, IS NOT NULL). */
typedef struct {
    corm_expr_type_t type;
    corm_expr_unop_t op;
    corm_expr_t*     operand;
} corm_expr_unop_data;

/** A list of literal values for CORM_EXPR_OP_IN. */
typedef struct {
    corm_expr_type_t type;
    corm_value_t*    items;
    int              count;
} corm_expr_list_t;

/** A snapshot of a subquery/CTE: pre-rendered SQL fragment + deep-copied params. */
typedef struct {
    corm_expr_type_t type;
    char*            sql;       /**< Rendered subquery SQL (owned) */
    corm_value_t*    params;    /**< Deep-copied params (owned) */
    int              param_count;
    bool             recursive; /**< WITH RECURSIVE flag (CTE only) */
} corm_expr_subquery_t;

/* ── Unified expression handle ── */

struct corm_expr {
    corm_expr_type_t type;
    union {
        corm_expr_column_t   col;
        corm_expr_literal_t  lit;
        corm_expr_binop_data bin;
        corm_expr_unop_data  unop;
        corm_expr_list_t     list;
        corm_expr_subquery_t subq;
    } data;
};

/* ── Constructors — literals ── */

/** Column reference. Deep-copies name; identifier-quoted by the SQL builder. */
corm_expr_t* corm_expr_column(const char* name);

/** Integer literal. */
corm_expr_t* corm_expr_int(int64_t value);

/** Floating-point literal. */
corm_expr_t* corm_expr_double(double value);

/** Text/string literal. Deep-copies the string. */
corm_expr_t* corm_expr_text(const char* value);

/** Blob literal. Deep-copies the data. */
corm_expr_t* corm_expr_blob(const void* data, size_t len);

/** Boolean literal. */
corm_expr_t* corm_expr_bool(bool value);

/** NULL literal. */
corm_expr_t* corm_expr_null(void);

/* ── Constructors — comparisons ── */

corm_expr_t* corm_expr_eq(corm_expr_t* left, corm_expr_t* right);
corm_expr_t* corm_expr_ne(corm_expr_t* left, corm_expr_t* right);
corm_expr_t* corm_expr_gt(corm_expr_t* left, corm_expr_t* right);
corm_expr_t* corm_expr_ge(corm_expr_t* left, corm_expr_t* right);
corm_expr_t* corm_expr_lt(corm_expr_t* left, corm_expr_t* right);
corm_expr_t* corm_expr_le(corm_expr_t* left, corm_expr_t* right);
corm_expr_t* corm_expr_like(corm_expr_t* left, corm_expr_t* right);
/** IN predicate: \p col IN (vals[0], ..., vals[count-1]). Deep-copies vals. */
corm_expr_t* corm_expr_in(corm_expr_t* col, const corm_value_t* vals, int count);

/* ── Constructors — logical ── */

corm_expr_t* corm_expr_and(corm_expr_t* left, corm_expr_t* right);
corm_expr_t* corm_expr_or(corm_expr_t* left, corm_expr_t* right);
corm_expr_t* corm_expr_not(corm_expr_t* operand);

/* ── Constructors — null tests ── */

corm_expr_t* corm_expr_is_null(corm_expr_t* operand);
corm_expr_t* corm_expr_is_not_null(corm_expr_t* operand);

/* ── Constructors — subqueries ── */

/** Scalar subquery expression: col = (SELECT ...), col > (SELECT ...), etc.
 *  The subquery is snapshotted (SQL + params deep-copied) at call time;
 *  caller may safely free the subquery afterwards. */
corm_expr_t* corm_expr_subquery(const struct corm_query* sub);

/** EXISTS (SELECT ...) predicate. */
corm_expr_t* corm_expr_exists(const struct corm_query* sub);

/** NOT EXISTS (SELECT ...) predicate. */
corm_expr_t* corm_expr_not_exists(const struct corm_query* sub);

/** IN subquery: col IN (SELECT ...). \p subq must be a CORM_EXPR_SUBQUERY node
 *  created by corm_expr_subquery() (ownership transferred). */
corm_expr_t* corm_expr_in_subquery(corm_expr_t* col, corm_expr_t* subq);

struct corm_query; /* forward decl — corm_expr_bind_params needs full type */

/* ── SQL generation ── */

/**
 * Render an expression tree into a strbuf as SQL with ?/$N placeholders.
 * The expression does NOT bind parameters — use corm_expr_bind_params() for
 * that. Returns CORM_OK on success, CORM_ERR_NOMEM on allocation failure.
 *
 * Example: corm_expr_gt(corm_expr_column("age"), corm_expr_int(18))
 *          → "age > ?"  (SQLite/MySQL)  or  "age > $1"  (PostgreSQL)
 */
corm_err_t corm_expr_render(const corm_expr_t*  expr,
                            corm_strbuf_t*      sql,
                            corm_backend_type_t bt,
                            int*                param_idx);

/**
 * Bind literal parameters from an expression tree into a query's param array.
 * Must be called after corm_expr_render() and before query execution.
 * Returns the number of params bound, or -1 on allocation failure.
 */
int corm_expr_bind_params(corm_expr_t* expr, struct corm_query* q);

/* ── Cleanup ── */

/**
 * Free an expression tree and all its children.
 * Deep-copies (text, blob) are also freed.
 */
void corm_expr_free(corm_expr_t* expr);

/**
 * Deep-copy an expression tree. Returns NULL on allocation failure
 * (or for unknown node types); NULL input yields NULL.
 */
corm_expr_t* corm_expr_clone(const corm_expr_t* expr);

#ifdef __cplusplus
}
#endif

#endif /* CORM_EXPR_H */
