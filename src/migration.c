#include "internal/corm_internal.h"
#include <stdio.h>
#include <string.h>

/* ── Auto-migration: create/alter tables from model definitions ── */

static corm_err_t
create_table(corm_t* db, corm_backend_type_t backend, corm_model_t* model)
{
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);

    corm_strbuf_appendf(&sql, "CREATE TABLE %s ", corm_dialect_if_not_exists(backend));
    corm_append_quoted_ident(&sql, backend, model->table_name);
    corm_strbuf_append(&sql, " (");

    int pk_count = 0;
    for (int i = 0; i < model->field_count; i++) {
        if (model->fields[i].flags & CORM_FLAG_PRIMARY) {
            pk_count++;
        }
    }

    for (int i = 0; i < model->field_count; i++) {
        corm_field_t* f = &model->fields[i];

        if (i > 0) {
            corm_strbuf_append(&sql, ", ");
        }

        /* Column name */
        corm_append_quoted_ident(&sql, backend, f->name);

        /* Column type */
        if (f->flags & CORM_FLAG_AUTOINC) {
            if (backend == CORM_BACKEND_MYSQL) {
                /* MySQL needs type before AUTO_INCREMENT, e.g. "INTEGER AUTO_INCREMENT"
         */
                char type_buf[64];
                corm_dialect_type_name_str(backend, f->type, f->size, type_buf, sizeof(type_buf));
                corm_strbuf_appendf(&sql, " %s AUTO_INCREMENT", type_buf);
            } else {
                corm_strbuf_appendf(&sql, " %s", corm_dialect_autoinc(backend));
                continue; /* autoinc dialect already defines the full column */
            }
        } else {
            char type_buf[64];
            corm_dialect_type_name_str(backend, f->type, f->size, type_buf, sizeof(type_buf));
            corm_strbuf_appendf(&sql, " %s", type_buf);
        }

        /* Constraints */
        if (f->flags & CORM_FLAG_NOT_NULL) {
            corm_strbuf_append(&sql, " NOT NULL");
        }
        if (f->flags & CORM_FLAG_UNIQUE) {
            corm_strbuf_append(&sql, " UNIQUE");
        }
        if (f->default_value && f->default_value[0]) {
            if (!corm_is_valid_default_value(f->default_value)) {
                corm_strbuf_free(&sql);
                return CORM_ERR_TYPE;
            }
            corm_strbuf_appendf(&sql, " DEFAULT %s", f->default_value);
        }

        /* Primary key constraint — inline for single PK */
        if ((f->flags & CORM_FLAG_PRIMARY) && pk_count == 1) {
            corm_strbuf_append(&sql, " PRIMARY KEY");
        }

        /* Foreign key reference — format: "referenced_table.referenced_column" */
        if (f->fk_ref) {
            if (!corm_is_valid_fk_ref(f->fk_ref)) {
                corm_strbuf_free(&sql);
                return CORM_ERR_TYPE;
            }
            corm_strbuf_append(&sql, " REFERENCES ");
            const char* dot = strchr(f->fk_ref, '.');
            if (dot) {
                size_t tlen = (size_t)(dot - f->fk_ref);
                char   ref_tbl[128];
                memcpy(ref_tbl, f->fk_ref, tlen);
                ref_tbl[tlen] = '\0';
                corm_append_quoted_ident(&sql, backend, ref_tbl);
                corm_strbuf_append(&sql, "(");
                corm_append_quoted_ident(&sql, backend, dot + 1);
                corm_strbuf_append(&sql, ")");
            } else {
                corm_append_quoted_ident(&sql, backend, f->fk_ref);
                corm_strbuf_append(&sql, "(");
                corm_append_quoted_ident(&sql, backend, "id");
                corm_strbuf_append(&sql, ")");
            }
        }
    }

    /* Composite primary key if multiple PK fields defined */
    if (pk_count > 1) {
        corm_strbuf_append(&sql, ", PRIMARY KEY (");
        int added = 0;
        for (int i = 0; i < model->field_count; i++) {
            corm_field_t* f = &model->fields[i];
            if (f->flags & CORM_FLAG_PRIMARY) {
                if (added > 0) {
                    corm_strbuf_append(&sql, ", ");
                }
                corm_append_quoted_ident(&sql, backend, f->name);
                added++;
            }
        }
        corm_strbuf_append(&sql, ")");
    }

    corm_strbuf_append(&sql, ")");

    corm_err_t err = corm_exec(db, corm_strbuf_cstr(&sql));
    corm_strbuf_free(&sql);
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

    corm_backend_type_t bt = db->backend->type;

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    if (bt == CORM_BACKEND_MYSQL && table) {
        corm_strbuf_append(&sql, "DROP INDEX ");
        corm_append_quoted_ident(&sql, bt, name);
        corm_strbuf_append(&sql, " ON ");
        corm_append_quoted_ident(&sql, bt, table);
    } else {
        corm_strbuf_append(&sql, "DROP INDEX IF EXISTS ");
        corm_append_quoted_ident(&sql, bt, name);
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

        /* Introspect existing columns for smart diff */
        corm_column_info_t* existing = NULL;
        int                 existing_count = 0;
        corm_err_t          desc_err = CORM_ERR_GENERIC;
        if (db->backend->describe_table) {
            desc_err = db->backend->describe_table(db, m->table_name, &existing, &existing_count);
        }

        /* Incremental column additions — skip columns that already exist */
        for (int j = 0; j < m->field_count; j++) {
            corm_field_t* f = &m->fields[j];
            if (f->flags & CORM_FLAG_PRIMARY) {
                continue;
            }

            /* Skip if column already exists in the table */
            if (desc_err == CORM_OK && existing) {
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
            corm_strbuf_append(&alter_buf, "ALTER TABLE ");
            corm_append_quoted_ident(&alter_buf, backend, m->table_name);
            corm_strbuf_append(&alter_buf, " ADD COLUMN ");
            corm_append_quoted_ident(&alter_buf, backend, f->name);
            corm_strbuf_appendf(&alter_buf, " %s", type_buf);

            if (f->flags & CORM_FLAG_NOT_NULL) {
                corm_strbuf_append(&alter_buf, " NOT NULL");
            }
            if (f->flags & CORM_FLAG_UNIQUE) {
                corm_strbuf_append(&alter_buf, " UNIQUE");
            }
            if (f->default_value && f->default_value[0]) {
                if (!corm_is_valid_default_value(f->default_value)) {
                    corm_strbuf_free(&alter_buf);
                    corm_column_info_free(existing, existing_count);
                    return CORM_ERR_TYPE;
                }
                corm_strbuf_appendf(&alter_buf, " DEFAULT %s", f->default_value);
            }

            corm_strbuf_append(&alter_buf, ";");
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

            if (di_err == CORM_OK) {
                /* Create missing indexes */
                for (int j = 0; j < m->field_count; j++) {
                    corm_field_t* f = &m->fields[j];
                    if (!(f->flags & CORM_FLAG_INDEX)) {
                        continue;
                    }

                    const char* prefix = (f->flags & CORM_FLAG_UNIQUE) ? "uidx" : "idx";
                    char        exp_name[256];
                    snprintf(
                        exp_name, sizeof(exp_name), "%s_%s_%s", prefix, m->table_name, f->name);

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
                        snprintf(
                            exp_name, sizeof(exp_name), "%s_%s_%s", prefix, m->table_name, f->name);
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
        snprintf(name_buf, sizeof(name_buf), "%s_%s_%s", prefix, table, column);
        name = name_buf;
    }

    const char* unique_str = (flags & CORM_FLAG_UNIQUE) ? "UNIQUE " : "";
    const char* ifne_str = (bt == CORM_BACKEND_MYSQL) ? "" : "IF NOT EXISTS ";

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_strbuf_appendf(&sql, "CREATE %sINDEX %s", unique_str, ifne_str);
    corm_append_quoted_ident(&sql, bt, name);
    corm_strbuf_append(&sql, " ON ");
    corm_append_quoted_ident(&sql, bt, table);
    corm_strbuf_append(&sql, "(");
    corm_append_quoted_ident(&sql, bt, column);
    corm_strbuf_append(&sql, ")");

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

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_strbuf_append(&sql, "DROP INDEX IF EXISTS ");
    corm_append_quoted_ident(&sql, db->backend->type, name);

    corm_err_t err = corm_exec(db, corm_strbuf_cstr(&sql));
    corm_strbuf_free(&sql);
    if (err == CORM_OK) {
        (void)corm_cache_invalidate_all_registered(db);
    }
    return err;
}
