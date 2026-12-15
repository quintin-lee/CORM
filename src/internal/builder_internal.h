/**
 * @file builder_internal.h
 * @brief Internal declarations shared by the SQL builder translation units
 *        (builder.c, builder_placeholder.c, builder_insert.c).
 */
#ifndef CORM_BUILDER_INTERNAL_H
#define CORM_BUILDER_INTERNAL_H

#include "corm/corm.h"

/** Append helper: bail out of the caller with the corm_err_t on failure. */
#define SQL_TRY(expr)                                                                              \
    do {                                                                                           \
        corm_err_t _sb_err = (expr);                                                               \
        if (_sb_err != CORM_OK) {                                                                  \
            return _sb_err;                                                                        \
        }                                                                                          \
    } while (0)

/** Append a dialect-quoted identifier. */
corm_err_t corm__builder_qident(corm_strbuf_t* sql, corm_backend_type_t bt, const char* name);

/** True if c is an identifier body character [A-Za-z0-9_]. */
bool corm__builder_is_ident_char_or_digit(char c);

/** True if c can start an identifier [A-Za-z_]. */
bool corm__builder_is_ident_start_char(char c);

/** Append `text` rewriting `?` to dialect-aware renumbered placeholders
 *  ($1/$N style) starting at `*pi_inout`. */
corm_err_t corm__builder_append_renum_placeholders(corm_strbuf_t*      sql,
                                                   corm_backend_type_t bt,
                                                   const char*         text,
                                                   int*                pi_inout);

/** Append `text` rewriting `?` to dialect-aware placeholders starting at
 *  `*pi_inout` (advancing it for each rewritten placeholder). */
corm_err_t corm__builder_append_with_placeholders(corm_strbuf_t*      sql,
                                                  corm_backend_type_t bt,
                                                  const char*         text,
                                                  int*                pi_inout);

/** Re-bind expression-tree WHERE params, placing them ahead of tail HAVING params. */
corm_err_t corm__builder_rebind_expr_where(corm_query_t* q, corm_backend_type_t bt);

/** Build the INSERT statement (including upsert/returning/merge variants). */
corm_err_t
corm__builder_build_insert_sql(corm_query_t* q, corm_strbuf_t* sql, corm_backend_type_t bt);

#endif /* CORM_BUILDER_INTERNAL_H */
