#include "internal/corm_internal.h"
#include <stdlib.h>
#include <string.h>

/* ── Query builder ── */

static void corm_param_deep_copy(corm_value_t *val) {
  if (val->type == CORM_TEXT || val->type == CORM_STRING ||
      val->type == CORM_JSON || val->type == CORM_JSONB) {
    if (val->v.s)
      val->v.s = strdup(val->v.s);
  } else if (val->type == CORM_BLOB) {
    if (val->v.blob.data && val->v.blob.len > 0) {
      void *copy = malloc(val->v.blob.len);
      if (copy) {
        memcpy(copy, val->v.blob.data, val->v.blob.len);
        val->v.blob.data = copy;
      }
    }
  }
}

/** Compare two corm_value_t's for equality (by value, ignoring pointer).
 *  Used for PK deduplication and batch-result row matching in preload. */
static bool corm_value_equal(const corm_value_t *a, const corm_value_t *b) {
  if (a->is_null || b->is_null)
    return a->is_null == b->is_null;
  if (a->type != b->type)
    return false;
  switch (a->type) {
  case CORM_INT:
  case CORM_INT64:
  case CORM_DATETIME:
    return a->v.i == b->v.i;
  case CORM_FLOAT:
  case CORM_DOUBLE:
    return a->v.f == b->v.f;
  case CORM_STRING:
  case CORM_TEXT:
  case CORM_JSON:
  case CORM_JSONB:
    if (!a->v.s || !b->v.s)
      return a->v.s == b->v.s;
    return strcmp(a->v.s, b->v.s) == 0;
  case CORM_BLOB:
    if (a->v.blob.len != b->v.blob.len)
      return false;
    return memcmp(a->v.blob.data, b->v.blob.data, a->v.blob.len) == 0;
  case CORM_BOOL:
    return a->v.b == b->v.b;
  default:
    return false;
  }
}

static void corm_param_free(corm_value_t *val) {
  if ((val->type == CORM_TEXT || val->type == CORM_STRING ||
       val->type == CORM_JSON) &&
      val->v.s) {
    free(val->v.s);
    val->v.s = NULL;
  }
  if (val->type == CORM_BLOB && val->v.blob.data) {
    free(val->v.blob.data);
    val->v.blob.data = NULL;
  }
}

corm_query_t *corm_query_new(corm_t *db, corm_model_t *model) {
  corm_query_t *q = (corm_query_t *)calloc(1, sizeof(corm_query_t));
  if (!q)
    return NULL;
  q->db = db;
  q->model = model;
  q->op = CORM_OP_SELECT;
  q->limit = 0;
  q->offset = 0;
  q->param_count = 0;
  q->param_cap = 0;
  q->params = NULL;
  corm_strbuf_init(&q->select_cols);
  corm_strbuf_init(&q->where);
  corm_strbuf_init(&q->order);
  corm_strbuf_init(&q->group);
  corm_strbuf_init(&q->having);
  corm_strbuf_init(&q->joins);
  corm_strbuf_init(&q->set_clause);
  corm_strbuf_init(&q->conflict_cols);
  corm_strbuf_init(&q->conflict_action);
  corm_strbuf_init(&q->returning);
  return q;
}

void corm_query_free(corm_query_t *q) {
  if (!q)
    return;
  corm_strbuf_free(&q->select_cols);
  corm_strbuf_free(&q->where);
  corm_strbuf_free(&q->order);
  corm_strbuf_free(&q->group);
  corm_strbuf_free(&q->having);
  corm_strbuf_free(&q->joins);
  corm_strbuf_free(&q->set_clause);
  corm_strbuf_free(&q->conflict_cols);
  corm_strbuf_free(&q->conflict_action);
  corm_strbuf_free(&q->returning);
  for (int i = 0; i < q->param_count; i++)
    corm_param_free(&q->params[i]);
  free(q->params);
  free(q);
}

void corm_query_reset(corm_query_t *q) {
  if (!q)
    return;
  q->op = CORM_OP_SELECT;
  q->limit = 0;
  q->offset = 0;
  q->distinct = false;
  q->preload_rel[0] = '\0';
  for (int i = 0; i < q->param_count; i++)
    corm_param_free(&q->params[i]);
  q->param_count = 0;
  corm_strbuf_clear(&q->select_cols);
  corm_strbuf_clear(&q->where);
  corm_strbuf_clear(&q->order);
  corm_strbuf_clear(&q->group);
  corm_strbuf_clear(&q->having);
  corm_strbuf_clear(&q->joins);
  corm_strbuf_clear(&q->set_clause);
  corm_strbuf_clear(&q->conflict_cols);
  corm_strbuf_clear(&q->conflict_action);
  corm_strbuf_clear(&q->returning);
}

corm_query_t *corm_query_op(corm_query_t *q, corm_query_op_t op) {
  q->op = op;
  return q;
}

corm_query_t *corm_query_select(corm_query_t *q, const char *columns) {
  corm_strbuf_clear(&q->select_cols);
  corm_strbuf_append(&q->select_cols, columns);
  return q;
}

corm_query_t *corm_query_where(corm_query_t *q, const char *condition) {
  if (q->where.len > 0)
    corm_strbuf_append(&q->where, " AND ");
  corm_strbuf_append(&q->where, condition);
  return q;
}

corm_query_t *corm_query_or_where(corm_query_t *q, const char *condition) {
  if (q->where.len > 0)
    corm_strbuf_append(&q->where, " OR ");
  corm_strbuf_append(&q->where, condition);
  return q;
}

corm_query_t *corm_query_where_null(corm_query_t *q, const char *field) {
  if (!q || !field || !corm_is_valid_identifier(field))
    return q;
  if (q->where.len > 0)
    corm_strbuf_append(&q->where, " AND ");
  corm_strbuf_append(&q->where, field);
  corm_strbuf_append(&q->where, " IS NULL");
  return q;
}

corm_query_t *corm_query_where_not_null(corm_query_t *q, const char *field) {
  if (!q || !field || !corm_is_valid_identifier(field))
    return q;
  if (q->where.len > 0)
    corm_strbuf_append(&q->where, " AND ");
  corm_strbuf_append(&q->where, field);
  corm_strbuf_append(&q->where, " IS NOT NULL");
  return q;
}

corm_query_t *corm_query_where_in(corm_query_t *q, const char *field,
                                  corm_value_t *vals, int count) {
  if (!q || !field || !vals || count <= 0 || !corm_is_valid_identifier(field))
    return q;
  if (q->where.len > 0)
    corm_strbuf_append(&q->where, " AND ");
  corm_strbuf_append(&q->where, field);
  corm_strbuf_append(&q->where, " IN (");

  corm_backend_type_t bt = q->db ? q->db->backend->type : CORM_BACKEND_SQLITE;
  for (int i = 0; i < count; i++) {
    if (i > 0)
      corm_strbuf_append(&q->where, ", ");
    char ph_buf[16];
    corm_dialect_placeholder_str(bt, q->param_count, ph_buf, sizeof(ph_buf));
    corm_strbuf_append(&q->where, ph_buf);
    corm_query_bind(q, vals[i]);
  }
  corm_strbuf_append(&q->where, ")");
  return q;
}

corm_query_t *corm_query_where_between(corm_query_t *q, const char *field,
                                       corm_value_t min_val,
                                       corm_value_t max_val) {
  if (!q || !field || !corm_is_valid_identifier(field))
    return q;
  if (q->where.len > 0)
    corm_strbuf_append(&q->where, " AND ");
  corm_strbuf_append(&q->where, field);
  corm_strbuf_append(&q->where, " BETWEEN ");

  corm_backend_type_t bt = q->db ? q->db->backend->type : CORM_BACKEND_SQLITE;

  char ph1[16], ph2[16];
  corm_dialect_placeholder_str(bt, q->param_count, ph1, sizeof(ph1));
  corm_strbuf_append(&q->where, ph1);
  corm_query_bind(q, min_val);

  corm_strbuf_append(&q->where, " AND ");

  corm_dialect_placeholder_str(bt, q->param_count, ph2, sizeof(ph2));
  corm_strbuf_append(&q->where, ph2);
  corm_query_bind(q, max_val);

  return q;
}

/* ── Helper: build IN/NOT-IN clause with configurable conjunction ── */

static corm_query_t *where_in_with_conj(corm_query_t *q, const char *field,
                                        corm_value_t *vals, int count,
                                        const char *conj, int negate) {
  if (!q || !field || !vals || count <= 0 || !corm_is_valid_identifier(field))
    return q;
  if (q->where.len > 0)
    corm_strbuf_append(&q->where, conj);
  corm_strbuf_append(&q->where, field);
  corm_strbuf_append(&q->where, negate ? " NOT IN (" : " IN (");

  corm_backend_type_t bt = q->db ? q->db->backend->type : CORM_BACKEND_SQLITE;
  for (int i = 0; i < count; i++) {
    if (i > 0)
      corm_strbuf_append(&q->where, ", ");
    char ph_buf[16];
    corm_dialect_placeholder_str(bt, q->param_count, ph_buf, sizeof(ph_buf));
    corm_strbuf_append(&q->where, ph_buf);
    corm_query_bind(q, vals[i]);
  }
  corm_strbuf_append(&q->where, ")");
  return q;
}

corm_query_t *corm_query_where_not_in(corm_query_t *q, const char *field,
                                      corm_value_t *vals, int count) {
  return where_in_with_conj(q, field, vals, count, " AND ", 1);
}

corm_query_t *corm_query_or_where_in(corm_query_t *q, const char *field,
                                     corm_value_t *vals, int count) {
  return where_in_with_conj(q, field, vals, count, " OR ", 0);
}

corm_query_t *corm_query_or_where_not_in(corm_query_t *q, const char *field,
                                         corm_value_t *vals, int count) {
  return where_in_with_conj(q, field, vals, count, " OR ", 1);
}

/* ── Helper: build BETWEEN clause with configurable conjunction ── */

static corm_query_t *where_between_with_conj(corm_query_t *q, const char *field,
                                             corm_value_t min_val,
                                             corm_value_t max_val,
                                             const char *conj) {
  if (!q || !field || !corm_is_valid_identifier(field))
    return q;
  if (q->where.len > 0)
    corm_strbuf_append(&q->where, conj);
  corm_strbuf_append(&q->where, field);
  corm_strbuf_append(&q->where, " BETWEEN ");

  corm_backend_type_t bt = q->db ? q->db->backend->type : CORM_BACKEND_SQLITE;

  char ph1[16], ph2[16];
  corm_dialect_placeholder_str(bt, q->param_count, ph1, sizeof(ph1));
  corm_strbuf_append(&q->where, ph1);
  corm_query_bind(q, min_val);

  corm_strbuf_append(&q->where, " AND ");

  corm_dialect_placeholder_str(bt, q->param_count, ph2, sizeof(ph2));
  corm_strbuf_append(&q->where, ph2);
  corm_query_bind(q, max_val);

  return q;
}

corm_query_t *corm_query_or_where_between(corm_query_t *q, const char *field,
                                          corm_value_t min_val,
                                          corm_value_t max_val) {
  return where_between_with_conj(q, field, min_val, max_val, " OR ");
}

/* ── Helper: build IS NULL / IS NOT NULL with configurable conjunction ── */

static corm_query_t *where_null_with_conj(corm_query_t *q, const char *field,
                                          const char *conj, int negate) {
  if (!q || !field || !corm_is_valid_identifier(field))
    return q;
  if (q->where.len > 0)
    corm_strbuf_append(&q->where, conj);
  corm_strbuf_append(&q->where, field);
  corm_strbuf_append(&q->where, negate ? " IS NOT NULL" : " IS NULL");
  return q;
}

corm_query_t *corm_query_or_where_null(corm_query_t *q, const char *field) {
  return where_null_with_conj(q, field, " OR ", 0);
}

corm_query_t *corm_query_or_where_not_null(corm_query_t *q, const char *field) {
  return where_null_with_conj(q, field, " OR ", 1);
}

corm_query_t *corm_query_join(corm_query_t *q, const char *join_clause) {
  if (!q || !join_clause)
    return q;
  corm_strbuf_append(&q->joins, join_clause);
  return q;
}

corm_query_t *corm_query_order(corm_query_t *q, const char *order) {
  if (!q || !order)
    return q;
  corm_strbuf_clear(&q->order);
  corm_strbuf_append(&q->order, order);
  return q;
}

corm_query_t *corm_query_group(corm_query_t *q, const char *group) {
  if (!q || !group)
    return q;
  corm_strbuf_clear(&q->group);
  corm_strbuf_append(&q->group, group);
  return q;
}

corm_query_t *corm_query_having(corm_query_t *q, const char *condition) {
  if (!q || !condition)
    return q;
  corm_strbuf_clear(&q->having);
  corm_strbuf_append(&q->having, condition);
  return q;
}

corm_query_t *corm_query_limit(corm_query_t *q, int limit) {
  if (!q)
    return q;
  q->limit = limit;
  return q;
}

corm_query_t *corm_query_offset(corm_query_t *q, int offset) {
  if (!q)
    return q;
  q->offset = offset;
  return q;
}

corm_query_t *corm_query_bind(corm_query_t *q, corm_value_t val) {
  if (!q)
    return q;
  if (q->param_count >= q->param_cap) {
    int new_cap = q->param_cap ? q->param_cap * 2 : 8;
    corm_value_t *tmp = (corm_value_t *)realloc(
        q->params, (size_t)new_cap * sizeof(corm_value_t));
    if (!tmp)
      return q;
    q->params = tmp;
    q->param_cap = new_cap;
  }
  corm_param_deep_copy(&val);
  q->params[q->param_count++] = val;
  return q;
}

corm_query_t *corm_query_set(corm_query_t *q, const char *field,
                             corm_value_t val) {
  if (!q || !field || !corm_is_valid_identifier(field))
    return q;
  if (q->set_clause.len > 0)
    corm_strbuf_append(&q->set_clause, ", ");
  corm_backend_type_t bt = q->db ? q->db->backend->type : CORM_BACKEND_SQLITE;
  const char *qchar = corm_dialect_quote(bt, field);
  corm_strbuf_append(&q->set_clause, qchar);
  corm_strbuf_append(&q->set_clause, field);
  corm_strbuf_append(&q->set_clause, qchar);
  corm_strbuf_append(&q->set_clause, " = ");
  char ph_buf[16];
  corm_dialect_placeholder_str(bt, q->param_count, ph_buf, sizeof(ph_buf));
  corm_strbuf_append(&q->set_clause, ph_buf);
  corm_query_bind(q, val);
  q->op = CORM_OP_UPDATE;
  return q;
}

corm_query_t *corm_query_set_raw(corm_query_t *q, const char *clause) {
  corm_strbuf_clear(&q->set_clause);
  corm_strbuf_append(&q->set_clause, clause);
  q->op = CORM_OP_UPDATE;
  return q;
}

corm_query_t *corm_query_set_expr(corm_query_t *q, const char *field,
                                  const char *expr) {
  if (!q || !field || !expr || !corm_is_valid_identifier(field))
    return q;
  if (q->set_clause.len > 0)
    corm_strbuf_append(&q->set_clause, ", ");
  corm_backend_type_t bt = q->db ? q->db->backend->type : CORM_BACKEND_SQLITE;
  const char *qchar = corm_dialect_quote(bt, field);
  corm_strbuf_append(&q->set_clause, qchar);
  corm_strbuf_append(&q->set_clause, field);
  corm_strbuf_append(&q->set_clause, qchar);
  corm_strbuf_append(&q->set_clause, " = ");
  corm_strbuf_append(&q->set_clause, expr);
  q->op = CORM_OP_UPDATE;
  return q;
}

corm_query_t *corm_query_unscoped(corm_query_t *q) {
  if (q)
    q->unscoped = true;
  return q;
}

corm_query_t *corm_query_distinct(corm_query_t *q) {
  if (q)
    q->distinct = true;
  return q;
}

corm_query_t *corm_query_preload(corm_query_t *q, const char *relation_name) {
  if (!q || !relation_name || !corm_is_valid_identifier(relation_name))
    return q;
  snprintf(q->preload_rel, sizeof(q->preload_rel), "%s", relation_name);
  return q;
}

corm_query_t *corm_query_on_conflict(corm_query_t *q,
                                     const char *constraint_cols,
                                     const char *action) {
  if (!q)
    return q;
  corm_strbuf_clear(&q->conflict_cols);
  corm_strbuf_clear(&q->conflict_action);
  if (constraint_cols) {
    corm_strbuf_append(&q->conflict_cols, constraint_cols);
  }
  if (action) {
    corm_strbuf_append(&q->conflict_action, action);
  }
  return q;
}

corm_query_t *corm_query_returning(corm_query_t *q, const char *columns) {
  if (!q)
    return q;
  corm_strbuf_clear(&q->returning);
  if (columns) {
    corm_strbuf_append(&q->returning, columns);
  }
  return q;
}

/* ── Execution ── */

static corm_err_t query_exec(corm_query_t *q, corm_strbuf_t *sql) {
  corm_backend_type_t bt = q->db ? q->db->backend->type : CORM_BACKEND_SQLITE;
  corm_err_t err = corm_build_sql(q, sql, bt);
  if (err)
    return err;
  return CORM_OK;
}

corm_err_t corm_find(corm_query_t *q, corm_result_t **out) {
  if (q && q->model && !q->unscoped) {
    for (int i = 0; i < q->model->field_count; i++) {
      if (q->model->fields[i].flags & CORM_FLAG_SOFT_DELETE) {
        corm_query_where_null(q, q->model->fields[i].name);
        break;
      }
    }
  }

  corm_strbuf_t sql;
  corm_strbuf_init(&sql);
  q->op = CORM_OP_SELECT;
  corm_err_t err = query_exec(q, &sql);
  if (err) {
    corm_strbuf_free(&sql);
    return err;
  }

  err = q->db->backend->query(q->db, corm_strbuf_cstr(&sql), q->params,
                              q->param_count, out);
  corm_strbuf_free(&sql);

  /* ── Preload relations (batch IN-clause — avoids N+1) ── */
  if (err == CORM_OK && *out && q->preload_rel[0] && q->model->relations &&
      q->model->relation_count > 0) {
    corm_result_t *result = *out;

    /* Find matching relation by name */
    corm_relation_t *rel = NULL;
    int rel_idx;
    for (rel_idx = 0; rel_idx < q->model->relation_count; rel_idx++) {
      if (strcmp(q->model->relations[rel_idx].name, q->preload_rel) == 0) {
        rel = &q->model->relations[rel_idx];
        break;
      }
    }
    if (rel &&
        (rel->type == CORM_REL_HAS_ONE || rel->type == CORM_REL_HAS_MANY ||
         rel->type == CORM_REL_BELONGS_TO)) {
      corm_model_t *target = corm_find_model(q->db, rel->target_table);
      if (target && q->model->primary_key) {
        corm_field_t *fk_field = corm_find_field(target, rel->foreign_key);
        int pk_col = -1;
        for (int j = 0; j < result->column_count; j++) {
          if (strcmp(result->column_names[j], q->model->primary_key->name) ==
              0) {
            pk_col = j;
            break;
          }
        }
        if (fk_field && pk_col >= 0) {
          /* Phase 1: collect deduplicated PK values from source result */
          corm_value_t *pk_vals = NULL;
          int pk_count = 0, pk_cap = 0;
          for (int row = 0; row < result->row_count; row++) {
            corm_value_t *pk_val = &result->rows[row][pk_col];
            if (pk_val->is_null)
              continue;
            int found = 0;
            for (int k = 0; k < pk_count; k++) {
              if (corm_value_equal(&pk_vals[k], pk_val)) {
                found = 1;
                break;
              }
            }
            if (!found) {
              if (pk_count >= pk_cap) {
                pk_cap = pk_cap ? pk_cap * 2 : 32;
                corm_value_t *tmp = (corm_value_t *)corm_realloc(
                    pk_vals, (size_t)pk_cap * sizeof(corm_value_t));
                if (!tmp) {
                  for (int k = 0; k < pk_count; k++)
                    corm_param_free(&pk_vals[k]);
                  corm_free(pk_vals);
                  goto preload_done;
                }
                pk_vals = tmp;
              }
              pk_vals[pk_count] = *pk_val;
              pk_vals[pk_count].type = fk_field->type;
              corm_param_deep_copy(&pk_vals[pk_count]);
              pk_count++;
            }
          }

          if (pk_count > 0) {
            /* Phase 2: execute one batch query */
            corm_strbuf_t psql;
            corm_strbuf_init(&psql);
            corm_strbuf_appendf(&psql, "SELECT * FROM %s WHERE %s IN (",
                                rel->target_table, rel->foreign_key);
            for (int k = 0; k < pk_count; k++) {
              if (k > 0)
                corm_strbuf_append(&psql, ", ");
              char ph_buf[16];
              corm_dialect_placeholder_str(q->db->backend->type, k, ph_buf,
                                           sizeof(ph_buf));
              corm_strbuf_append(&psql, ph_buf);
            }
            corm_strbuf_append(&psql, ")");

            corm_result_t *batch = NULL;
            q->db->backend->query(q->db, corm_strbuf_cstr(&psql), pk_vals,
                                  pk_count, &batch);
            corm_strbuf_free(&psql);

            /* Phase 3: distribute batch rows to per-parent results */
            if (batch) {
              int batch_fk_col = -1;
              for (int j = 0; j < batch->column_count; j++) {
                if (strcmp(batch->column_names[j], rel->foreign_key) == 0) {
                  batch_fk_col = j;
                  break;
                }
              }

              if (batch_fk_col >= 0) {
                result->preloaded = (corm_result_t **)corm_calloc(
                    (size_t)result->row_count, sizeof(corm_result_t *));
                if (result->preloaded) {
                  for (int row = 0; row < result->row_count; row++) {
                    corm_value_t *pk_val = &result->rows[row][pk_col];
                    if (pk_val->is_null)
                      continue;

                    /* Count matching rows in batch for this PK */
                    int match_count = 0;
                    for (int b = 0; b < batch->row_count; b++) {
                      if (!batch->rows[b][batch_fk_col].is_null &&
                          corm_value_equal(&batch->rows[b][batch_fk_col],
                                           pk_val))
                        match_count++;
                    }

                    if (match_count == 0)
                      continue;

                    /* Create result with just the matching rows */
                    corm_result_t *sub =
                        corm_result_new(batch->column_count, match_count);
                    if (!sub)
                      continue;
                    for (int j = 0; j < batch->column_count; j++) {
                      sub->column_names[j] =
                          corm_strdup(batch->column_names[j]);
                      sub->column_types[j] = batch->column_types[j];
                    }

                    int dst = 0;
                    for (int b = 0; b < batch->row_count; b++) {
                      if (batch->rows[b][batch_fk_col].is_null ||
                          !corm_value_equal(&batch->rows[b][batch_fk_col],
                                            pk_val))
                        continue;
                      for (int j = 0; j < batch->column_count; j++) {
                        sub->rows[dst][j] = batch->rows[b][j];
                        corm_param_deep_copy(&sub->rows[dst][j]);
                      }
                      dst++;
                    }
                    result->preloaded[row] = sub;
                  }
                }
              }
              corm_result_release(batch);
            }
          }

          /* Free collected PK values */
          for (int k = 0; k < pk_count; k++)
            corm_param_free(&pk_vals[k]);
          corm_free(pk_vals);
        preload_done:;
        }
      }
    }
  }

  return err;
}

corm_err_t corm_first(corm_query_t *q, void *record) {
  q->limit = 1;
  q->offset = 0;
  corm_result_t *res = NULL;
  corm_err_t err = corm_find(q, &res);
  if (err)
    return err;
  if (!res || res->row_count == 0) {
    corm_result_release(res);
    return CORM_ERR_NOTFOUND;
  }

  /* Map first row into struct */
  for (int i = 0; i < q->model->field_count; i++) {
    corm_field_t *f = &q->model->fields[i];
    /* Find column by name */
    for (int j = 0; j < res->column_count; j++) {
      if (strcmp(res->column_names[j], f->name) == 0) {
        corm_value_t *val = &res->rows[0][j];
        corm_field_set_value(record, f, val);
        break;
      }
    }
  }

  if (q && q->model && q->model->after_find) {
    q->model->after_find(q->db, record);
  }

  corm_result_release(res);
  return CORM_OK;
}

corm_err_t corm_create(corm_query_t *q, void *record, int64_t *insert_id) {
  if (q && q->model && q->model->before_create) {
    corm_err_t hook_err = q->model->before_create(q->db, record);
    if (hook_err != CORM_OK)
      return hook_err;
  }

  corm_strbuf_t sql;
  corm_strbuf_init(&sql);
  q->op = CORM_OP_INSERT;
  corm_err_t err = query_exec(q, &sql);
  if (err) {
    corm_strbuf_free(&sql);
    return err;
  }

  /* Build bind params from record */
  for (int i = 0; i < q->model->field_count; i++) {
    corm_field_t *f = &q->model->fields[i];
    if (f->flags & CORM_FLAG_AUTOINC)
      continue;
    corm_value_t val = corm_field_get_value(record, f);
    corm_query_bind(q, val);
  }

  err = q->db->backend->exec(q->db, corm_strbuf_cstr(&sql), q->params,
                             q->param_count);
  corm_strbuf_free(&sql);

  if (err == CORM_OK) {
    if (insert_id)
      *insert_id = q->db->backend->last_insert_id(q->db);
    if (q && q->model && q->model->after_create) {
      q->model->after_create(q->db, record);
    }
  }

  return err;
}

/* Internal: update with the actual record pointer passed to hooks */
static corm_err_t corm_update_internal(corm_query_t *q, int *affected,
                                       void *record) {
  if (q && q->model && q->model->before_update) {
    corm_err_t hook_err = q->model->before_update(q->db, record);
    if (hook_err != CORM_OK)
      return hook_err;
  }

  corm_strbuf_t sql;
  corm_strbuf_init(&sql);
  q->op = CORM_OP_UPDATE;
  corm_err_t err = query_exec(q, &sql);
  if (err) {
    corm_strbuf_free(&sql);
    return err;
  }

  err = q->db->backend->exec(q->db, corm_strbuf_cstr(&sql), q->params,
                             q->param_count);
  corm_strbuf_free(&sql);

  if (err == CORM_OK) {
    if (affected)
      *affected = q->db->backend->rows_affected(q->db);
    if (q && q->model && q->model->after_update) {
      q->model->after_update(q->db, record);
    }
  }

  return err;
}

corm_err_t corm_update(corm_query_t *q, int *affected) {
  return corm_update_internal(q, affected, NULL);
}

/* Internal: delete with the actual record pointer passed to hooks */
static corm_err_t corm_delete_internal(corm_query_t *q, int *affected,
                                       void *record) {
  if (q && q->model) {
    for (int i = 0; i < q->model->field_count; i++) {
      if (q->model->fields[i].flags & CORM_FLAG_SOFT_DELETE) {
        corm_value_t ts = {
            .type = CORM_STRING, .is_null = false, .v.s = "deleted"};
        corm_query_set(q, q->model->fields[i].name, ts);
        return corm_update_internal(q, affected, record);
      }
    }
  }

  if (q && q->model && q->model->before_delete) {
    corm_err_t hook_err = q->model->before_delete(q->db, record);
    if (hook_err != CORM_OK)
      return hook_err;
  }

  corm_strbuf_t sql;
  corm_strbuf_init(&sql);
  q->op = CORM_OP_DELETE;
  corm_err_t err = query_exec(q, &sql);
  if (err) {
    corm_strbuf_free(&sql);
    return err;
  }

  err = q->db->backend->exec(q->db, corm_strbuf_cstr(&sql), q->params,
                             q->param_count);
  corm_strbuf_free(&sql);

  if (err == CORM_OK) {
    if (affected)
      *affected = q->db->backend->rows_affected(q->db);
    if (q && q->model && q->model->after_delete) {
      q->model->after_delete(q->db, record);
    }
  }

  return err;
}

corm_err_t corm_delete(corm_query_t *q, int *affected) {
  return corm_delete_internal(q, affected, NULL);
}

/* ── High-level convenience ── */

corm_err_t corm_find_all(corm_t *db, corm_model_t *model, const char *where,
                         void *records, int *count) {
  corm_query_t *q = corm_query_new(db, model);
  if (!q)
    return CORM_ERR_NOMEM;
  if (where)
    corm_query_where(q, where);

  corm_result_t *res = NULL;
  corm_err_t err = corm_find(q, &res);
  if (err) {
    corm_query_free(q);
    return err;
  }

  int max_capacity = (count && *count > 0) ? *count : -1;
  int total_rows = res ? res->row_count : 0;
  int copy_count = total_rows;
  if (max_capacity > 0 && copy_count > max_capacity) {
    copy_count = max_capacity;
  }

  if (res && count)
    *count = copy_count;

  /* Copy rows into records array */
  if (res && records) {
    uint8_t *ptr = (uint8_t *)records;
    for (int r = 0; r < copy_count; r++) {
      for (int i = 0; i < model->field_count; i++) {
        corm_field_t *f = &model->fields[i];
        for (int j = 0; j < res->column_count; j++) {
          if (strcmp(res->column_names[j], f->name) == 0) {
            corm_field_set_value(ptr, f, &res->rows[r][j]);
            break;
          }
        }
      }
      if (model && model->after_find) {
        model->after_find(db, ptr);
      }
      ptr += model->struct_size;
    }
  }

  corm_result_release(res);
  corm_query_free(q);
  return CORM_OK;
}

corm_err_t corm_create_one(corm_t *db, corm_model_t *model, void *record,
                           int64_t *insert_id) {
  corm_query_t *q = corm_query_new(db, model);
  if (!q)
    return CORM_ERR_NOMEM;
  corm_err_t err = corm_create(q, record, insert_id);
  corm_query_free(q);
  return err;
}

corm_err_t corm_find_one(corm_t *db, corm_model_t *model, const char *where,
                         void *record) {
  corm_query_t *q = corm_query_new(db, model);
  if (!q)
    return CORM_ERR_NOMEM;
  if (where)
    corm_query_where(q, where);
  corm_err_t err = corm_first(q, record);
  corm_query_free(q);
  return err;
}

corm_err_t corm_count(corm_t *db, corm_model_t *model, const char *where,
                      int *count) {
  if (count)
    *count = 0;
  corm_query_t *q = corm_query_new(db, model);
  if (!q)
    return CORM_ERR_NOMEM;
  corm_query_select(q, "COUNT(*)");
  if (where)
    corm_query_where(q, where);
  corm_result_t *res = NULL;
  corm_err_t err = corm_find(q, &res);
  if (err) {
    corm_result_release(res);
    corm_query_free(q);
    return err;
  }
  if (res && res->row_count > 0 && count)
    *count = (int)res->rows[0][0].v.i;
  corm_result_release(res);
  corm_query_free(q);
  return CORM_OK;
}

corm_err_t corm_create_batch(corm_t *db, corm_model_t *model, void *records,
                             int count, int batch_size, int *inserted_count) {
  if (!db || !model || !records || count <= 0)
    return CORM_ERR_NULL;
  if (batch_size <= 0)
    batch_size = 100;

  /* Count non-AUTOINC fields */
  int val_count = 0;
  for (int i = 0; i < model->field_count; i++) {
    if (!(model->fields[i].flags & CORM_FLAG_AUTOINC))
      val_count++;
  }
  if (val_count <= 0)
    return CORM_ERR_MISMATCH;

  /* Cap batch_size to avoid hitting backend parameter limits */
  corm_backend_type_t bt = db->backend->type;
  int max_params;
  switch (bt) {
  case CORM_BACKEND_SQLITE:
    max_params = 900; /* conservative: SQLite default is 999 */
    break;
  case CORM_BACKEND_MYSQL:
    max_params = 65535; /* MySQL has large limit */
    break;
  case CORM_BACKEND_POSTGRES:
    max_params = 10000; /* PostgreSQL practical limit */
    break;
  default:
    max_params = 500;
  }
  int max_batch_by_limit = max_params / val_count;
  if (max_batch_by_limit < 1)
    max_batch_by_limit = 1;
  if (batch_size > max_batch_by_limit)
    batch_size = max_batch_by_limit;
  uint8_t *bytes = (uint8_t *)records;
  int total_inserted = 0;

  for (int i = 0; i < count; i += batch_size) {
    int current_batch = (i + batch_size > count) ? (count - i) : batch_size;
    corm_backend_type_t bt = db->backend->type;

    /* Build SQL: INSERT INTO t (c1,c2,...) VALUES (p,p,...),(p,p,...) */
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    {
      const char *q = corm_dialect_quote(bt, model->table_name);
      corm_strbuf_appendf(&sql, "INSERT INTO %s%s%s (", q, model->table_name,
                          q);
    }
    int ci = 0;
    for (int j = 0; j < model->field_count; j++) {
      corm_field_t *f = &model->fields[j];
      if (f->flags & CORM_FLAG_AUTOINC)
        continue;
      if (ci > 0)
        corm_strbuf_append(&sql, ", ");
      const char *q = corm_dialect_quote(bt, f->name);
      corm_strbuf_append(&sql, q);
      corm_strbuf_append(&sql, f->name);
      corm_strbuf_append(&sql, q);
      ci++;
    }
    corm_strbuf_append(&sql, ") VALUES ");

    /* Build query for bind params (deep-copy behavior via corm_query_bind) */
    corm_query_t *q = corm_query_new(db, model);
    if (!q) {
      corm_strbuf_free(&sql);
      if (inserted_count)
        *inserted_count = total_inserted;
      return CORM_ERR_NOMEM;
    }

    int param_idx = 0;
    for (int r = 0; r < current_batch; r++) {
      if (r > 0)
        corm_strbuf_append(&sql, ", (");
      else
        corm_strbuf_append(&sql, "(");
      void *rec = bytes + (i + r) * model->struct_size;
      int fi = 0;
      for (int j = 0; j < model->field_count; j++) {
        corm_field_t *f = &model->fields[j];
        if (f->flags & CORM_FLAG_AUTOINC)
          continue;
        if (fi > 0)
          corm_strbuf_append(&sql, ", ");
        char ph_buf[16];
        corm_dialect_placeholder_str(bt, param_idx++, ph_buf, sizeof(ph_buf));
        corm_strbuf_append(&sql, ph_buf);
        fi++;
      }
      corm_strbuf_append(&sql, ")");

      /* Bind params for this row */
      for (int j = 0; j < model->field_count; j++) {
        corm_field_t *f = &model->fields[j];
        if (f->flags & CORM_FLAG_AUTOINC)
          continue;
        corm_value_t val = corm_field_get_value(rec, f);
        corm_query_bind(q, val);
      }
    }

    corm_err_t err = db->backend->exec(db, corm_strbuf_cstr(&sql), q->params,
                                       q->param_count);
    corm_strbuf_free(&sql);
    corm_query_free(q);

    if (err != CORM_OK) {
      if (inserted_count)
        *inserted_count = total_inserted;
      return err;
    }
    total_inserted += current_batch;
  }

  if (inserted_count)
    *inserted_count = total_inserted;
  return CORM_OK;
}

static corm_err_t corm_delete_batch_fast(corm_t *db, corm_model_t *model,
                                         void *records, int count,
                                         int pk_field_idx, int soft_delete_idx,
                                         int *affected_count) {
  corm_backend_type_t bt = db->backend->type;
  int max_params;
  switch (bt) {
  case CORM_BACKEND_SQLITE:
    max_params = 900;
    break;
  case CORM_BACKEND_MYSQL:
    max_params = 65535;
    break;
  case CORM_BACKEND_POSTGRES:
    max_params = 10000;
    break;
  default:
    max_params = 500;
  }

  uint8_t *bytes = (uint8_t *)records;
  int total_affected = 0;

  corm_begin(db);

  for (int i = 0; i < count; i += max_params) {
    int current_batch = (i + max_params > count) ? (count - i) : max_params;
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);

    const char *q = corm_dialect_quote(bt, model->table_name);
    const char *pk_q = corm_dialect_quote(bt, model->fields[pk_field_idx].name);

    if (soft_delete_idx >= 0) {
      const char *sd_q =
          corm_dialect_quote(bt, model->fields[soft_delete_idx].name);
      char ph[16];
      corm_dialect_placeholder_str(bt, 0, ph, sizeof(ph));
      corm_strbuf_appendf(
          &sql, "UPDATE %s%s%s SET %s%s%s = %s WHERE %s%s%s IN (", q,
          model->table_name, q, sd_q, model->fields[soft_delete_idx].name, sd_q,
          ph, pk_q, model->fields[pk_field_idx].name, pk_q);
    } else {
      corm_strbuf_appendf(&sql, "DELETE FROM %s%s%s WHERE %s%s%s IN (", q,
                          model->table_name, q, pk_q,
                          model->fields[pk_field_idx].name, pk_q);
    }

    int total_binds = current_batch + (soft_delete_idx >= 0 ? 1 : 0);
    corm_value_t *params =
        (corm_value_t *)corm_calloc((size_t)total_binds, sizeof(corm_value_t));
    if (!params) {
      corm_strbuf_free(&sql);
      corm_rollback(db);
      if (affected_count)
        *affected_count = total_affected;
      return CORM_ERR_NOMEM;
    }

    int param_idx = 0;
    if (soft_delete_idx >= 0) {
      params[param_idx++] = (corm_value_t){
          .type = CORM_STRING, .is_null = false, .v.s = "deleted"};
    }

    for (int r = 0; r < current_batch; r++) {
      if (r > 0)
        corm_strbuf_append(&sql, ", ");
      char ph_buf[16];
      corm_dialect_placeholder_str(bt, param_idx, ph_buf, sizeof(ph_buf));
      corm_strbuf_append(&sql, ph_buf);

      void *rec = bytes + (i + r) * model->struct_size;
      params[param_idx++] =
          corm_field_get_value(rec, &model->fields[pk_field_idx]);
    }
    corm_strbuf_append(&sql, ")");

    corm_err_t err =
        db->backend->exec(db, corm_strbuf_cstr(&sql), params, param_idx);
    corm_strbuf_free(&sql);
    corm_free(params);

    if (err != CORM_OK) {
      corm_rollback(db);
      if (affected_count)
        *affected_count = total_affected;
      return err;
    }
    total_affected += db->backend->rows_affected(db);
  }

  corm_commit(db);
  if (affected_count)
    *affected_count = total_affected;
  return CORM_OK;
}

static corm_err_t corm_batch_op_common(
    corm_t *db, corm_model_t *model, void *records, int count,
    int *affected_count,
    corm_err_t (*single_op_fn)(corm_query_t *q, int *aff, void *rec),
    bool is_delete, int soft_delete_idx) {
  int pk_fields[64];
  int pk_count = 0;
  for (int j = 0; j < model->field_count && pk_count < 64; j++) {
    if (model->fields[j].flags & CORM_FLAG_PRIMARY)
      pk_fields[pk_count++] = j;
  }
  if (pk_count == 0)
    return CORM_ERR_MISMATCH;

  uint8_t *bytes = (uint8_t *)records;
  int total_affected = 0;
  corm_err_t global_err = CORM_OK;

  corm_begin(db);
  for (int i = 0; i < count; i++) {
    void *rec = bytes + i * model->struct_size;
    corm_query_t *q = corm_query_new(db, model);
    if (!q) {
      corm_rollback(db);
      if (affected_count)
        *affected_count = total_affected;
      return CORM_ERR_NOMEM;
    }

    if (!is_delete) {
      for (int j = 0; j < model->field_count; j++) {
        corm_field_t *f = &model->fields[j];
        if (f->flags & CORM_FLAG_PRIMARY)
          continue;
        corm_value_t val = corm_field_get_value(rec, f);
        corm_query_set(q, f->name, val);
      }
    } else if (soft_delete_idx >= 0) {
      corm_value_t ts = {
          .type = CORM_STRING, .is_null = false, .v.s = "deleted"};
      corm_query_set(q, model->fields[soft_delete_idx].name, ts);
    }

    corm_strbuf_t where;
    corm_strbuf_init(&where);
    for (int k = 0; k < pk_count; k++) {
      if (k > 0)
        corm_strbuf_append(&where, " AND ");
      corm_strbuf_appendf(&where, "%s = ?", model->fields[pk_fields[k]].name);
    }
    corm_query_where(q, corm_strbuf_cstr(&where));
    corm_strbuf_free(&where);

    for (int k = 0; k < pk_count; k++) {
      corm_value_t pk_val =
          corm_field_get_value(rec, &model->fields[pk_fields[k]]);
      corm_query_bind(q, pk_val);
    }

    int aff = 0;
    corm_err_t err = single_op_fn(q, &aff, rec);
    total_affected += aff;
    corm_query_free(q);

    if (err != CORM_OK) {
      global_err = err;
      break;
    }
  }

  if (global_err != CORM_OK)
    corm_rollback(db);
  else
    corm_commit(db);

  if (affected_count)
    *affected_count = total_affected;
  return global_err;
}

corm_err_t corm_update_batch(corm_t *db, corm_model_t *model, void *records,
                             int count, int *affected_count) {
  if (!db || !model || !records || count <= 0)
    return CORM_ERR_NULL;
  return corm_batch_op_common(db, model, records, count, affected_count,
                              corm_update_internal, false, -1);
}

corm_err_t corm_delete_batch(corm_t *db, corm_model_t *model, void *records,
                             int count, int *affected_count) {
  if (!db || !model || !records || count <= 0)
    return CORM_ERR_NULL;

  int pk_fields[64];
  int pk_count = 0;
  for (int j = 0; j < model->field_count && pk_count < 64; j++) {
    if (model->fields[j].flags & CORM_FLAG_PRIMARY)
      pk_fields[pk_count++] = j;
  }
  if (pk_count == 0)
    return CORM_ERR_MISMATCH;

  int soft_delete_idx = -1;
  for (int j = 0; j < model->field_count; j++) {
    if (model->fields[j].flags & CORM_FLAG_SOFT_DELETE) {
      soft_delete_idx = j;
      break;
    }
  }

  /* Fast path: single PK and no delete hooks */
  if (pk_count == 1 && !model->before_delete && !model->after_delete) {
    return corm_delete_batch_fast(db, model, records, count, pk_fields[0],
                                  soft_delete_idx, affected_count);
  }

  return corm_batch_op_common(db, model, records, count, affected_count,
                              soft_delete_idx >= 0 ? corm_update_internal
                                                   : corm_delete_internal,
                              true, soft_delete_idx);
}

corm_err_t corm_query_count(corm_query_t *q, int64_t *out_count) {
  if (!q || !q->db || !out_count)
    return CORM_ERR_NULL;

  corm_strbuf_t old_cols = q->select_cols;
  corm_strbuf_init(&q->select_cols);
  corm_strbuf_append(&q->select_cols, "COUNT(*)");

  corm_result_t *res = NULL;
  corm_err_t err = corm_find(q, &res);

  corm_strbuf_free(&q->select_cols);
  q->select_cols = old_cols;

  if (err != CORM_OK)
    return err;

  if (!res || res->row_count == 0) {
    corm_result_release(res);
    *out_count = 0;
    return CORM_OK;
  }

  *out_count = res->rows[0][0].v.i;
  corm_result_release(res);
  return CORM_OK;
}

/* ── Aggregation helpers ── */

static corm_err_t corm_aggregate(corm_query_t *q, const char *field,
                                 const char *fn, corm_value_t *out_val) {
  if (!q || !q->db || !field || !out_val)
    return CORM_ERR_NULL;

  corm_strbuf_t old_cols = q->select_cols;
  corm_strbuf_init(&q->select_cols);

  corm_backend_type_t bt = q->db->backend->type;
  const char *qchar = corm_dialect_quote(bt, field);
  corm_strbuf_append(&q->select_cols, fn);
  corm_strbuf_append(&q->select_cols, "(");
  corm_strbuf_append(&q->select_cols, qchar);
  corm_strbuf_append(&q->select_cols, field);
  corm_strbuf_append(&q->select_cols, qchar);
  corm_strbuf_append(&q->select_cols, ")");

  corm_result_t *res = NULL;
  corm_err_t err = corm_find(q, &res);

  corm_strbuf_free(&q->select_cols);
  q->select_cols = old_cols;

  if (err != CORM_OK)
    return err;

  if (!res || res->row_count == 0) {
    corm_result_release(res);
    out_val->is_null = true;
    return CORM_OK;
  }

  *out_val = res->rows[0][0];
  corm_result_release(res);
  return CORM_OK;
}

corm_err_t corm_query_sum(corm_query_t *q, const char *field, double *out) {
  if (!out)
    return CORM_ERR_NULL;
  corm_value_t val = {0};
  corm_err_t err = corm_aggregate(q, field, "SUM", &val);
  if (err != CORM_OK)
    return err;
  if (val.is_null) {
    *out = 0.0;
    return CORM_OK;
  }
  *out = (val.type == CORM_DOUBLE || val.type == CORM_FLOAT) ? val.v.f
                                                             : (double)val.v.i;
  return CORM_OK;
}

corm_err_t corm_query_avg(corm_query_t *q, const char *field, double *out) {
  if (!out)
    return CORM_ERR_NULL;
  corm_value_t val = {0};
  corm_err_t err = corm_aggregate(q, field, "AVG", &val);
  if (err != CORM_OK)
    return err;
  if (val.is_null) {
    *out = 0.0;
    return CORM_OK;
  }
  *out = (val.type == CORM_DOUBLE || val.type == CORM_FLOAT) ? val.v.f
                                                             : (double)val.v.i;
  return CORM_OK;
}

corm_err_t corm_query_min(corm_query_t *q, const char *field, int64_t *out) {
  if (!out)
    return CORM_ERR_NULL;
  corm_value_t val = {0};
  corm_err_t err = corm_aggregate(q, field, "MIN", &val);
  if (err != CORM_OK)
    return err;
  if (val.is_null) {
    *out = 0;
    return CORM_OK;
  }
  *out = val.v.i;
  return CORM_OK;
}

corm_err_t corm_query_max(corm_query_t *q, const char *field, int64_t *out) {
  if (!out)
    return CORM_ERR_NULL;
  corm_value_t val = {0};
  corm_err_t err = corm_aggregate(q, field, "MAX", &val);
  if (err != CORM_OK)
    return err;
  if (val.is_null) {
    *out = 0;
    return CORM_OK;
  }
  *out = val.v.i;
  return CORM_OK;
}
