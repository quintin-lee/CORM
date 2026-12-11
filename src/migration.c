#include "internal/corm_internal.h"
#include <stdio.h>
#include <string.h>

/* ── Auto-migration: create/alter tables from model definitions ── */

static void
sb_acc(corm_err_t* acc, corm_err_t step)
{
    if (*acc == CORM_OK && step != CORM_OK) {
        *acc = step;
    }
}

static const char*
sqlite_pick_rowid_alias(const corm_model_t* model)
{
    static const char* const aliases[] = {"rowid", "_rowid_", "oid"};
    for (size_t a = 0; a < sizeof(aliases) / sizeof(aliases[0]); a++) {
        int shadowed = 0;
        for (int i = 0; i < model->field_count; i++) {
            if (model->fields[i].name &&
                corm_ascii_strcasecmp(model->fields[i].name, aliases[a]) == 0) {
                shadowed = 1;
                break;
            }
        }
        if (!shadowed) {
            return aliases[a];
        }
    }
    return NULL;
}

/* Build a single column definition for CREATE TABLE.
 * Appends: <quoted_name> <type> [constraints...] to sql.
 * Returns CORM_OK on success, or error code on failure. */
static corm_err_t
build_column_def(corm_strbuf_t*      sql,
                 corm_backend_type_t backend,
                 int                 pk_count,
                 const corm_field_t* f,
                 const char**        sqlite_autoinc_col)
{
    corm_err_t sb_err = CORM_OK;

    /* Column name */
    sb_err = corm_append_quoted_ident(sql, backend, f->name);
    if (sb_err != CORM_OK) {
        return sb_err;
    }

    /* Column type */
    if (f->flags & CORM_FLAG_AUTOINC) {
        if (backend == CORM_BACKEND_MYSQL) {
            /* MySQL needs type before AUTO_INCREMENT, e.g. "INT AUTO_INCREMENT" */
            char type_buf[64];
            corm_dialect_type_name_str(backend, f->type, f->size, type_buf, sizeof(type_buf));
            sb_err = corm_strbuf_appendf(sql, " %s AUTO_INCREMENT", type_buf);
            if (sb_err != CORM_OK) {
                return sb_err;
            }
        } else if (backend == CORM_BACKEND_POSTGRES) {
            const char* pg_seq = (f->type == CORM_INT64) ? "BIGSERIAL" : "SERIAL";
            if ((f->flags & CORM_FLAG_PRIMARY) && pk_count == 1) {
                return corm_strbuf_appendf(sql, " %s PRIMARY KEY", pg_seq);
            }
            sb_err = corm_strbuf_appendf(sql, " %s", pg_seq);
            if (sb_err != CORM_OK) {
                return sb_err;
            }
        } else if (backend == CORM_BACKEND_SQLITE) {
            if ((f->flags & CORM_FLAG_PRIMARY) && pk_count == 1) {
                return corm_strbuf_appendf(sql, " %s", corm_dialect_autoinc(backend));
            }
            /* SQLite only natively auto-increments a single INTEGER PRIMARY KEY.
       * For composite PK (or non-PK) autoinc columns, declare INTEGER and
       * backfill missing/zero values from rowid via an AFTER INSERT trigger. */
            if (*sqlite_autoinc_col != NULL) {
                return CORM_ERR_UNSUPPORTED;
            }
            *sqlite_autoinc_col = f->name;
            sb_err = corm_strbuf_append(sql, " INTEGER");
            if (sb_err != CORM_OK) {
                return sb_err;
            }
        } else {
            return corm_strbuf_appendf(sql, " %s", corm_dialect_autoinc(backend));
        }
    } else {
        char type_buf[64];
        corm_dialect_type_name_str(backend, f->type, f->size, type_buf, sizeof(type_buf));
        sb_err = corm_strbuf_appendf(sql, " %s", type_buf);
        if (sb_err != CORM_OK) {
            return sb_err;
        }
    }

    /* Constraints */
    if (f->flags & CORM_FLAG_NOT_NULL) {
        sb_err = corm_strbuf_append(sql, " NOT NULL");
        if (sb_err != CORM_OK) {
            return sb_err;
        }
    }
    if (f->flags & CORM_FLAG_UNIQUE) {
        sb_err = corm_strbuf_append(sql, " UNIQUE");
        if (sb_err != CORM_OK) {
            return sb_err;
        }
    }
    if (f->default_value && f->default_value[0]) {
        if (!corm_is_valid_default_value(f->default_value)) {
            return CORM_ERR_TYPE;
        }
        sb_err = corm_strbuf_appendf(sql, " DEFAULT %s", f->default_value);
        if (sb_err != CORM_OK) {
            return sb_err;
        }
    } else if (backend == CORM_BACKEND_SQLITE && (f->flags & CORM_FLAG_AUTOINC)) {
        /* Allows INSERT to omit the autoinc column even with NOT NULL before
     * trigger runs. */
        sb_err = corm_strbuf_append(sql, " DEFAULT 0");
        if (sb_err != CORM_OK) {
            return sb_err;
        }
    }

    /* Primary key constraint — inline for single PK */
    if ((f->flags & CORM_FLAG_PRIMARY) && pk_count == 1) {
        sb_err = corm_strbuf_append(sql, " PRIMARY KEY");
        if (sb_err != CORM_OK) {
            return sb_err;
        }
    }

    /* Foreign key reference — format: "referenced_table.referenced_column" */
    if (f->fk_ref) {
        if (!corm_is_valid_fk_ref(f->fk_ref)) {
            return CORM_ERR_TYPE;
        }
        sb_err = corm_strbuf_append(sql, " REFERENCES ");
        if (sb_err != CORM_OK) {
            return sb_err;
        }
        const char* dot = strchr(f->fk_ref, '.');
        if (dot) {
            size_t tlen = (size_t)(dot - f->fk_ref);
            char   ref_tbl[128];
            if (tlen >= sizeof(ref_tbl)) {
                return CORM_ERR_BOUNDS;
            }
            memcpy(ref_tbl, f->fk_ref, tlen);
            ref_tbl[tlen] = '\0';
            sb_err = corm_append_quoted_ident(sql, backend, ref_tbl);
        } else {
            sb_err = corm_append_quoted_ident(sql, backend, f->fk_ref);
        }
        if (sb_err != CORM_OK) {
            return sb_err;
        }
        sb_err = corm_strbuf_append(sql, "(");
        if (sb_err != CORM_OK) {
            return sb_err;
        }
        if (dot) {
            sb_err = corm_append_quoted_ident(sql, backend, dot + 1);
        } else {
            sb_err = corm_append_quoted_ident(sql, backend, "id");
        }
        if (sb_err != CORM_OK) {
            return sb_err;
        }
        sb_err = corm_strbuf_append(sql, ")");
    }
    return sb_err;
}

static corm_err_t
create_table(corm_t* db, corm_backend_type_t backend, corm_model_t* model)
{
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_err_t sb_err = CORM_OK;

    sb_acc(&sb_err,
           corm_strbuf_appendf(&sql, "CREATE TABLE %s ", corm_dialect_if_not_exists(backend)));
    sb_acc(&sb_err, corm_append_quoted_ident(&sql, backend, model->table_name));
    sb_acc(&sb_err, corm_strbuf_append(&sql, " ("));
    if (sb_err != CORM_OK) {
        corm_strbuf_free(&sql);
        return sb_err;
    }

    int pk_count = 0;
    for (int i = 0; i < model->field_count; i++) {
        if (model->fields[i].flags & CORM_FLAG_PRIMARY) {
            pk_count++;
        }
    }
    const char* sqlite_autoinc_col = NULL;

    for (int i = 0; i < model->field_count && sb_err == CORM_OK; i++) {
        if (i > 0) {
            sb_acc(&sb_err, corm_strbuf_append(&sql, ", "));
        }
        sb_acc(&sb_err,
               build_column_def(&sql, backend, pk_count, &model->fields[i], &sqlite_autoinc_col));
    }

    /* Composite primary key if multiple PK fields defined */
    if (pk_count > 1 && sb_err == CORM_OK) {
        sb_acc(&sb_err, corm_strbuf_append(&sql, ", PRIMARY KEY ("));
        int added = 0;
        for (int i = 0; i < model->field_count; i++) {
            corm_field_t* f = &model->fields[i];
            if (f->flags & CORM_FLAG_PRIMARY) {
                if (added > 0) {
                    sb_acc(&sb_err, corm_strbuf_append(&sql, ", "));
                }
                sb_acc(&sb_err, corm_append_quoted_ident(&sql, backend, f->name));
                added++;
            }
        }
        sb_acc(&sb_err, corm_strbuf_append(&sql, ")"));
    }

    sb_acc(&sb_err, corm_strbuf_append(&sql, ")"));

    corm_strbuf_t trig_sql;
    corm_strbuf_init(&trig_sql);
    if (sb_err == CORM_OK && sqlite_autoinc_col != NULL) {
        const char* rowid_kw = sqlite_pick_rowid_alias(model);
        if (!rowid_kw) {
            corm_strbuf_free(&sql);
            corm_strbuf_free(&trig_sql);
            return CORM_ERR_UNSUPPORTED;
        }
        corm_strbuf_t trig_name;
        corm_strbuf_init(&trig_name);
        sb_acc(&sb_err,
               corm_strbuf_appendf(
                   &trig_name, "_corm_autoinc_%s_%s", model->table_name, sqlite_autoinc_col));
        sb_acc(&sb_err, corm_strbuf_append(&trig_sql, "CREATE TRIGGER IF NOT EXISTS "));
        sb_acc(&sb_err, corm_append_quoted_ident(&trig_sql, backend, corm_strbuf_cstr(&trig_name)));
        sb_acc(&sb_err, corm_strbuf_append(&trig_sql, " AFTER INSERT ON "));
        sb_acc(&sb_err, corm_append_quoted_ident(&trig_sql, backend, model->table_name));
        sb_acc(&sb_err, corm_strbuf_append(&trig_sql, " WHEN NEW."));
        sb_acc(&sb_err, corm_append_quoted_ident(&trig_sql, backend, sqlite_autoinc_col));
        sb_acc(&sb_err, corm_strbuf_append(&trig_sql, " IS NULL OR NEW."));
        sb_acc(&sb_err, corm_append_quoted_ident(&trig_sql, backend, sqlite_autoinc_col));
        sb_acc(&sb_err, corm_strbuf_append(&trig_sql, " = 0 BEGIN UPDATE "));
        sb_acc(&sb_err, corm_append_quoted_ident(&trig_sql, backend, model->table_name));
        sb_acc(&sb_err, corm_strbuf_append(&trig_sql, " SET "));
        sb_acc(&sb_err, corm_append_quoted_ident(&trig_sql, backend, sqlite_autoinc_col));
        sb_acc(&sb_err,
               corm_strbuf_appendf(
                   &trig_sql, " = NEW.%s WHERE %s = NEW.%s; END", rowid_kw, rowid_kw, rowid_kw));
        corm_strbuf_free(&trig_name);
    }

    if (sb_err != CORM_OK) {
        corm_strbuf_free(&sql);
        corm_strbuf_free(&trig_sql);
        return sb_err;
    }

    corm_err_t err = corm_exec(db, corm_strbuf_cstr(&sql));
    corm_strbuf_free(&sql);
    if (err == CORM_OK && sqlite_autoinc_col != NULL) {
        err = corm_exec(db, corm_strbuf_cstr(&trig_sql));
    }
    corm_strbuf_free(&trig_sql);
    return err;
}

static corm_err_t
drop_index_on_table(corm_t* db, const char* table, const char* name)
{
    if (!db || !name) {
        return CORM_ERR_NULL;
    }
    if (!corm_is_simple_identifier(name) || (table && !corm_is_simple_identifier(table))) {
        return CORM_ERR_TYPE;
    }

    if (db->backend->drop_index != NULL) {
        return db->backend->drop_index(db, table, name);
    }

    corm_backend_type_t bt = db->backend->type;

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_err_t sb_err = CORM_OK;
    if (bt == CORM_BACKEND_MYSQL && table) {
        sb_acc(&sb_err, corm_strbuf_append(&sql, "DROP INDEX "));
        sb_acc(&sb_err, corm_append_quoted_ident(&sql, bt, name));
        sb_acc(&sb_err, corm_strbuf_append(&sql, " ON "));
        sb_acc(&sb_err, corm_append_quoted_ident(&sql, bt, table));
    } else {
        sb_acc(&sb_err, corm_strbuf_append(&sql, "DROP INDEX IF EXISTS "));
        sb_acc(&sb_err, corm_append_quoted_ident(&sql, bt, name));
    }
    if (sb_err != CORM_OK) {
        corm_strbuf_free(&sql);
        return sb_err;
    }

    corm_err_t err = corm_exec(db, corm_strbuf_cstr(&sql));
    corm_strbuf_free(&sql);
    return err;
}

corm_err_t
corm_auto_migrate(corm_t* db, corm_model_t* models[], int model_count)
{
    if (!db || !models) {
        return CORM_ERR_NULL;
    }
    if (model_count < 0) {
        return CORM_ERR_BOUNDS;
    }
    corm_backend_type_t backend = db->backend->type;

    for (int i = 0; i < model_count; i++) {
        corm_model_t* m = models[i];
        if (!m) {
            return CORM_ERR_NULL;
        }
        if (db->backend->ensure_model != NULL) {
            corm_err_t em_err = db->backend->ensure_model(db, m);
            if (em_err != CORM_OK) {
                return em_err;
            }
            (void)corm_cache_on_table_write(db, m->table_name);
            continue;
        }
        corm_err_t ct_err = create_table(db, backend, m);
        if (ct_err != CORM_OK) {
            return ct_err;
        }

        /* Introspect existing columns for smart diff (fail closed if describe
     * fails) */
        corm_column_info_t* existing = NULL;
        int                 existing_count = 0;
        if (db->backend->describe_table) {
            corm_err_t desc_err =
                db->backend->describe_table(db, m->table_name, &existing, &existing_count);
            if (desc_err != CORM_OK) {
                corm_column_info_free(existing, existing_count);
                return desc_err;
            }
        }

        /* Incremental column additions — skip columns that already exist */
        for (int j = 0; j < m->field_count; j++) {
            corm_field_t* f = &m->fields[j];
            if (f->flags & CORM_FLAG_PRIMARY) {
                continue;
            }

            /* Skip if column already exists in the table */
            if (existing) {
                int found = 0;
                for (int k = 0; k < existing_count; k++) {
                    if (existing[k].name && strcmp(existing[k].name, f->name) == 0) {
                        found = 1;
                        break;
                    }
                }
                if (found) {
                    continue;
                }
            }

            char type_buf[64];
            corm_dialect_type_name_str(backend, f->type, f->size, type_buf, sizeof(type_buf));

            corm_strbuf_t alter_buf;
            corm_strbuf_init(&alter_buf);
            corm_err_t sb_err = CORM_OK;
            sb_acc(&sb_err, corm_strbuf_append(&alter_buf, "ALTER TABLE "));
            sb_acc(&sb_err, corm_append_quoted_ident(&alter_buf, backend, m->table_name));
            sb_acc(&sb_err, corm_strbuf_append(&alter_buf, " ADD COLUMN "));
            sb_acc(&sb_err, corm_append_quoted_ident(&alter_buf, backend, f->name));
            sb_acc(&sb_err, corm_strbuf_appendf(&alter_buf, " %s", type_buf));

            if (f->flags & CORM_FLAG_NOT_NULL) {
                sb_acc(&sb_err, corm_strbuf_append(&alter_buf, " NOT NULL"));
            }
            if (f->flags & CORM_FLAG_UNIQUE) {
                sb_acc(&sb_err, corm_strbuf_append(&alter_buf, " UNIQUE"));
            }
            if (f->default_value && f->default_value[0]) {
                if (!corm_is_valid_default_value(f->default_value)) {
                    corm_strbuf_free(&alter_buf);
                    corm_column_info_free(existing, existing_count);
                    return CORM_ERR_TYPE;
                }
                sb_acc(&sb_err, corm_strbuf_appendf(&alter_buf, " DEFAULT %s", f->default_value));
            }

            sb_acc(&sb_err, corm_strbuf_append(&alter_buf, ";"));
            if (sb_err != CORM_OK) {
                corm_strbuf_free(&alter_buf);
                corm_column_info_free(existing, existing_count);
                return sb_err;
            }
            corm_err_t alter_err = corm_exec(db, corm_strbuf_cstr(&alter_buf));
            corm_strbuf_free(&alter_buf);
            if (alter_err != CORM_OK) {
                corm_column_info_free(existing, existing_count);
                return alter_err;
            }
        }

        corm_column_info_free(existing, existing_count);

        /* ── Index management: describe → diff → create/drop ── */
        if (db->backend->describe_indexes) {
            corm_index_info_t* existing_idxs = NULL;
            int                existing_idx_count = 0;
            corm_err_t         di_err = db->backend->describe_indexes(
                db, m->table_name, &existing_idxs, &existing_idx_count);
            if (di_err != CORM_OK) {
                corm_index_info_free(existing_idxs, existing_idx_count);
                return di_err;
            }

            /* Create missing indexes */
            for (int j = 0; j < m->field_count; j++) {
                corm_field_t* f = &m->fields[j];
                if (!(f->flags & CORM_FLAG_INDEX)) {
                    continue;
                }

                const char* prefix = (f->flags & CORM_FLAG_UNIQUE) ? "uidx" : "idx";
                char        exp_name[256];
                int         n = snprintf(
                    exp_name, sizeof(exp_name), "%s_%s_%s", prefix, m->table_name, f->name);
                if (n < 0 || (size_t)n >= sizeof(exp_name)) {
                    corm_index_info_free(existing_idxs, existing_idx_count);
                    return CORM_ERR_BOUNDS;
                }

                int found = 0;
                for (int k = 0; k < existing_idx_count; k++) {
                    if (existing_idxs[k].name && strcmp(existing_idxs[k].name, exp_name) == 0) {
                        found = 1;
                        break;
                    }
                }
                if (!found) {
                    corm_err_t ci_err =
                        corm_create_index(db, m->table_name, f->name, NULL, f->flags);
                    if (ci_err != CORM_OK) {
                        corm_index_info_free(existing_idxs, existing_idx_count);
                        return ci_err;
                    }
                }
            }

            /* Drop auto-managed indexes no longer in model */
            for (int k = 0; k < existing_idx_count; k++) {
                if (!existing_idxs[k].name) {
                    continue;
                }
                if (strncmp(existing_idxs[k].name, "idx_", 4) != 0 &&
                    strncmp(existing_idxs[k].name, "uidx_", 5) != 0) {
                    continue;
                }

                int found = 0;
                for (int j = 0; j < m->field_count; j++) {
                    corm_field_t* f = &m->fields[j];
                    if (!(f->flags & CORM_FLAG_INDEX)) {
                        continue;
                    }
                    const char* prefix = (f->flags & CORM_FLAG_UNIQUE) ? "uidx" : "idx";
                    char        exp_name[256];
                    int         n = snprintf(
                        exp_name, sizeof(exp_name), "%s_%s_%s", prefix, m->table_name, f->name);
                    if (n < 0 || (size_t)n >= sizeof(exp_name)) {
                        corm_index_info_free(existing_idxs, existing_idx_count);
                        return CORM_ERR_BOUNDS;
                    }
                    if (strcmp(existing_idxs[k].name, exp_name) == 0) {
                        found = 1;
                        break;
                    }
                }
                if (!found) {
                    corm_err_t dr_err =
                        drop_index_on_table(db, m->table_name, existing_idxs[k].name);
                    if (dr_err != CORM_OK) {
                        corm_index_info_free(existing_idxs, existing_idx_count);
                        return dr_err;
                    }
                }
            }

            corm_index_info_free(existing_idxs, existing_idx_count);
        } else {
            /* Fallback: old-style index creation for backends without describe */
            for (int j = 0; j < m->field_count; j++) {
                corm_field_t* f = &m->fields[j];
                if (!(f->flags & CORM_FLAG_INDEX)) {
                    continue;
                }

                corm_err_t ci_err = corm_create_index(db, m->table_name, f->name, NULL, f->flags);
                if (ci_err != CORM_OK) {
                    return ci_err;
                }
            }
        }
        (void)corm_cache_on_table_write(db, m->table_name);
    }

    return CORM_OK;
}

corm_err_t
corm_create_index(
    corm_t* db, const char* table, const char* column, const char* name, unsigned int flags)
{
    if (!db || !table || !column) {
        return CORM_ERR_NULL;
    }
    if (!corm_is_simple_identifier(table) || !corm_is_simple_identifier(column)) {
        return CORM_ERR_TYPE;
    }
    if (name && !corm_is_simple_identifier(name)) {
        return CORM_ERR_TYPE;
    }

    corm_backend_type_t bt = db->backend->type;

    /* Generate name if NULL */
    char name_buf[256];
    if (!name) {
        const char* prefix = (flags & CORM_FLAG_UNIQUE) ? "uidx" : "idx";
        int         n = snprintf(name_buf, sizeof(name_buf), "%s_%s_%s", prefix, table, column);
        if (n < 0 || (size_t)n >= sizeof(name_buf)) {
            return CORM_ERR_BOUNDS;
        }
        name = name_buf;
    }

    if (db->backend->create_index != NULL) {
        corm_err_t err = db->backend->create_index(db, table, column, name, flags);
        if (err == CORM_OK) {
            (void)corm_cache_on_table_write(db, table);
        }
        return err;
    }

    const char* unique_str = (flags & CORM_FLAG_UNIQUE) ? "UNIQUE " : "";
    const char* ifne_str = (bt == CORM_BACKEND_MYSQL) ? "" : "IF NOT EXISTS ";

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_err_t sb_err = CORM_OK;
    sb_acc(&sb_err, corm_strbuf_appendf(&sql, "CREATE %sINDEX %s", unique_str, ifne_str));
    sb_acc(&sb_err, corm_append_quoted_ident(&sql, bt, name));
    sb_acc(&sb_err, corm_strbuf_append(&sql, " ON "));
    sb_acc(&sb_err, corm_append_quoted_ident(&sql, bt, table));
    sb_acc(&sb_err, corm_strbuf_append(&sql, "("));
    sb_acc(&sb_err, corm_append_quoted_ident(&sql, bt, column));
    sb_acc(&sb_err, corm_strbuf_append(&sql, ")"));
    if (sb_err != CORM_OK) {
        corm_strbuf_free(&sql);
        return sb_err;
    }

    corm_err_t err = corm_exec(db, corm_strbuf_cstr(&sql));
    corm_strbuf_free(&sql);
    if (err == CORM_OK) {
        (void)corm_cache_on_table_write(db, table);
    }
    return err;
}

corm_err_t
corm_drop_index(corm_t* db, const char* name)
{
    if (!db || !name) {
        return CORM_ERR_NULL;
    }
    if (!corm_is_simple_identifier(name)) {
        return CORM_ERR_TYPE;
    }

    if (db->backend->drop_index != NULL) {
        corm_err_t err = db->backend->drop_index(db, NULL, name);
        if (err == CORM_OK) {
            (void)corm_cache_invalidate_all_registered(db);
        }
        return err;
    }

    if (db->backend->type == CORM_BACKEND_MYSQL) {
        /* MySQL requires DROP INDEX <name> ON <table> without IF EXISTS.
     * Look up owning table cleanly via information_schema.STATISTICS. */
        corm_value_t   param = {.type = CORM_STRING, .is_null = false, .v.s = (char*)name};
        corm_result_t* res = NULL;
        corm_err_t     qerr =
            corm_raw_params(db,
                            "SELECT TABLE_NAME FROM information_schema.STATISTICS "
                            "WHERE TABLE_SCHEMA = DATABASE() AND INDEX_NAME = ? LIMIT 1",
                            &param,
                            1,
                            &res);
        if (qerr != CORM_OK) {
            corm_result_release(res);
            return qerr;
        }
        if (!res || res->row_count == 0) {
            corm_result_release(res);
            return CORM_ERR_NOTFOUND;
        }
        const char* tbl_s = corm_result_string(res, 0, 0);
        char*       tbl_copy = tbl_s ? corm_strdup(tbl_s) : NULL;
        corm_result_release(res);
        if (!tbl_copy) {
            return CORM_ERR_NOMEM;
        }
        corm_err_t err = drop_index_on_table(db, tbl_copy, name);
        corm_free(tbl_copy);
        if (err == CORM_OK) {
            (void)corm_cache_invalidate_all_registered(db);
        }
        return err;
    }

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_err_t sb_err = CORM_OK;
    sb_acc(&sb_err, corm_strbuf_append(&sql, "DROP INDEX IF EXISTS "));
    sb_acc(&sb_err, corm_append_quoted_ident(&sql, db->backend->type, name));
    if (sb_err != CORM_OK) {
        corm_strbuf_free(&sql);
        return sb_err;
    }

    corm_err_t err = corm_exec(db, corm_strbuf_cstr(&sql));
    corm_strbuf_free(&sql);
    if (err == CORM_OK) {
        (void)corm_cache_invalidate_all_registered(db);
    }
    return err;
}
