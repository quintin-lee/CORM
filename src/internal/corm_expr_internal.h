/**
 * @file corm_expr_internal.h
 * @brief Internal AST definitions for corm_expr_t.
 */
#ifndef CORM_EXPR_INTERNAL_H
#define CORM_EXPR_INTERNAL_H

#include "corm/expr.h"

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

#endif /* CORM_EXPR_INTERNAL_H */
