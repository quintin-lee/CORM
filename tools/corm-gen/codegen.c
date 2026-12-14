/**
 * @file codegen.c
 * @brief Model header (.h) and source (.c) emitter for the corm-gen CLI tool.
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "corm/model.h"
#include "corm_gen.h"

/* ── Code generators ──────────────────────────────────────────────── */

static int
is_safe_c_ident(const char* s)
{
    if (!s || !s[0]) {
        return 0;
    }
    if (!isalpha((unsigned char)s[0]) && s[0] != '_') {
        return 0;
    }
    size_t len = 1;
    for (const char* p = s + 1; *p; p++, len++) {
        if (len >= 128) {
            return 0;
        }
        if (!isalnum((unsigned char)*p) && *p != '_') {
            return 0;
        }
    }
    return 1;
}

static void
emit_c_escaped_str(FILE* f, const char* s)
{
    fputc('"', f);
    for (const unsigned char* p = (const unsigned char*)s; p && *p; p++) {
        unsigned char ch = *p;
        if (ch == '\\') {
            fputs("\\\\", f);
        } else if (ch == '"') {
            fputs("\\\"", f);
        } else if (ch == '\n') {
            fputs("\\n", f);
        } else if (ch == '\r') {
            fputs("\\r", f);
        } else if (ch == '\t') {
            fputs("\\t", f);
        } else if (ch < 0x20 || ch == 0x7f) {
            /* 3-digit octal prevents greedy hex digit absorption across adjacent literals */
            fprintf(f, "\\%03o", ch);
        } else {
            fputc((int)ch, f);
        }
    }
    fputc('"', f);
}

static bool
is_c_or_cxx_keyword(const char* s)
{
    static const char* const kws[] = {
        "alignas",  "alignof",   "auto",      "bool",     "break",    "case",     "char",
        "class",    "const",     "constexpr", "continue", "default",  "delete",   "do",
        "double",   "else",      "enum",      "explicit", "export",   "extern",   "false",
        "float",    "for",       "friend",    "goto",     "if",       "inline",   "int",
        "long",     "mutable",   "namespace", "new",      "noexcept", "nullptr",  "operator",
        "private",  "protected", "public",    "register", "restrict", "return",   "short",
        "signed",   "sizeof",    "static",    "struct",   "switch",   "template", "this",
        "throw",    "true",      "try",       "typedef",  "typeid",   "typename", "union",
        "unsigned", "using",     "virtual",   "void",     "volatile", "while",
    };
    for (size_t i = 0; i < sizeof(kws) / sizeof(kws[0]); i++) {
        if (strcmp(s, kws[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool
make_c_member_ident(const char* sql_name, char* out, size_t out_sz)
{
    if (is_c_or_cxx_keyword(sql_name)) {
        int n = snprintf(out, out_sz, "%s_", sql_name);
        if (n < 0 || (size_t)n >= out_sz) {
            die_fmt("Column identifier too long: %s", sql_name);
        }
        return true;
    }
    int n = snprintf(out, out_sz, "%s", sql_name);
    if (n < 0 || (size_t)n >= out_sz) {
        die_fmt("Column identifier too long: %s", sql_name);
    }
    return false;
}

static const char*
corm_type_macro_name(corm_type_t ct)
{
    switch (ct) {
    case TYPE_INT:
        return "CORM_INT";
    case TYPE_INT64:
        return "CORM_INT64";
    case TYPE_FLOAT:
        return "CORM_FLOAT";
    case TYPE_DOUBLE:
        return "CORM_DOUBLE";
    case TYPE_BOOL:
        return "CORM_BOOL";
    case TYPE_DATETIME:
        return "CORM_DATETIME";
    case TYPE_BLOB:
        return "CORM_BLOB";
    case TYPE_JSON:
        return "CORM_JSON";
    case TYPE_JSONB:
        return "CORM_JSONB";
    case TYPE_STRING:
        return "CORM_STRING";
    case TYPE_TEXT:
    default:
        return "CORM_TEXT";
    }
}

static void
format_col_flags(const col_t* c, char* flags_str, size_t sz)
{
    static const struct {
        unsigned int bit;
        const char*  name;
    } map[] = {
        {CORM_FLAG_PRIMARY,  "CORM_FLAG_PRIMARY" },
        {CORM_FLAG_AUTOINC,  "CORM_FLAG_AUTOINC" },
        {CORM_FLAG_NOT_NULL, "CORM_FLAG_NOT_NULL"},
        {CORM_FLAG_UNIQUE,   "CORM_FLAG_UNIQUE"  },
    };
    unsigned int flags = (c->pk ? CORM_FLAG_PRIMARY : 0u) | (c->autoinc ? CORM_FLAG_AUTOINC : 0u) |
                         (c->not_null ? CORM_FLAG_NOT_NULL : 0u) |
                         (c->unique ? CORM_FLAG_UNIQUE : 0u);
    flags_str[0] = '\0';
    size_t pos = 0;
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (flags & map[i].bit) {
            int n = snprintf(flags_str + pos, sz - pos, "%s%s", pos ? " | " : "", map[i].name);
            if (n > 0 && (size_t)n < sz - pos) {
                pos += (size_t)n;
            }
        }
    }
    if (pos == 0 && sz > 1) {
        snprintf(flags_str, sz, "0");
    }
}

static void
emit_sql_default_literal(FILE* fs, const col_t* c)
{
    if (!c->is_str_default) {
        emit_c_escaped_str(fs, c->default_val);
        return;
    }
    char   qbuf[sizeof(c->default_val) * 2 + 4];
    size_t qi = 0;
    qbuf[qi++] = '\'';
    for (const char* dp = c->default_val; *dp && qi + 3 < sizeof(qbuf); dp++) {
        if (*dp == '\'') {
            qbuf[qi++] = '\'';
        }
        qbuf[qi++] = *dp;
    }
    qbuf[qi++] = '\'';
    qbuf[qi] = '\0';
    emit_c_escaped_str(fs, qbuf);
}

/* Emit `<prefix><table>.h` declaring the C model struct and extern field/model symbols. */
static void
emit_header_file(const tbl_t* tbl, const char* hdr_path, const char* struct_name, const char* guard)
{
    FILE* fh = fopen_nofollow_write(hdr_path);
    if (!fh) {
        die_fmt("Cannot write %s", hdr_path);
    }
    fprintf(fh, "/* Auto-generated by corm-gen — do not edit. */\n");
    fprintf(fh, "#ifndef %s\n#define %s\n\n", guard, guard);
    fprintf(fh,
            "#include \"corm/model.h\"\n#include <stdbool.h>\n"
            "#include <stddef.h>\n#include <stdint.h>\n\n"
            "#ifdef __cplusplus\nextern \"C\" {\n#endif\n\n");
    fprintf(fh, "typedef struct {\n");
    for (int i = 0; i < tbl->col_count; i++) {
        const col_t* c = &tbl->cols[i];
        corm_type_t  ct = sql_type_to_corm(c->sql_type);
        char         member_name[SQLITE_MAX_NAME + 4];
        make_c_member_ident(c->name, member_name, sizeof(member_name));
        switch (ct) {
        case TYPE_INT:
            fprintf(fh, "    int%40s%s;\n", "", member_name);
            break;
        case TYPE_INT64:
        case TYPE_DATETIME:
            fprintf(fh, "    int64_t%34s%s;\n", "", member_name);
            break;
        case TYPE_FLOAT:
            fprintf(fh, "    float%40s%s;\n", "", member_name);
            break;
        case TYPE_DOUBLE:
            fprintf(fh, "    double%38s%s;\n", "", member_name);
            break;
        case TYPE_BOOL:
            fprintf(fh, "    bool%43s%s;\n", "", member_name);
            break;
        case TYPE_BLOB:
            fprintf(fh, "    uint8_t%34s%s[256];\n", "", member_name);
            break;
        case TYPE_JSON:
        case TYPE_JSONB:
        case TYPE_TEXT:
            fprintf(fh, "    char*%37s%s;\n", "", member_name);
            break;
        case TYPE_STRING: {
            int arr_size = 256;
            if (strcasecmp(c->sql_type, "uuid") == 0) {
                arr_size = 37;
            } else if (strstr(c->sql_type, "(") != NULL) {
                char tmp[64];
                strncpy(tmp, c->sql_type, sizeof(tmp) - 1);
                tmp[sizeof(tmp) - 1] = '\0';
                char* sep = strchr(tmp, '(');
                char* eop = strchr(sep, ')');
                if (eop) {
                    *eop = '\0';
                    int sz = parse_positive_int_strict(sep + 1, 65535);
                    if (sz > 0) {
                        arr_size = sz;
                    }
                }
            }
            fprintf(fh, "    char%38s%s[%d];\n", "", member_name, arr_size);
            break;
        }
        default:
            fprintf(fh, "    char%40s%s[%d];\n", "", member_name, 256);
            break;
        }
    }
    fprintf(fh,
            "} %s;\n\nextern corm_field_t %s_fields[];\nextern corm_model_t %s_model;\n",
            struct_name,
            struct_name,
            struct_name);
    fprintf(fh, "\n#ifdef __cplusplus\n}\n#endif\n\n#endif /* %s */\n", guard);
    if (ferror(fh) || fclose(fh) != 0) {
        die_fmt("failed writing %s", hdr_path);
    }
}

/* Emit `<prefix><table>.c` defining the `corm_field_t[]` descriptor table and `corm_model_t`. */
static void
emit_source_file(const tbl_t* tbl, const char* src_path, const char* pfx, const char* struct_name)
{
    FILE* fs = fopen_nofollow_write(src_path);
    if (!fs) {
        die_fmt("Cannot write %s", src_path);
    }
    fprintf(fs, "/* Auto-generated by corm-gen — do not edit. */\n");
    fprintf(fs, "#include \"%s%s.h\"\n\n", pfx, tbl->name);
    fprintf(fs, "corm_field_t %s_fields[] = {\n", struct_name);
    for (int i = 0; i < tbl->col_count; i++) {
        const col_t* c = &tbl->cols[i];
        char         member_name[SQLITE_MAX_NAME + 4];
        bool         is_kw = make_c_member_ident(c->name, member_name, sizeof(member_name));
        const char*  type_str = corm_type_macro_name(sql_type_to_corm(c->sql_type));
        char         flags_str[128];
        format_col_flags(c, flags_str, sizeof(flags_str));

        if (is_kw) {
            fprintf(fs,
                    "    {.name = \"%s\", .type = %s, .offset = offsetof(%s, %s), "
                    ".size = sizeof(((%s*)0)->%s), .flags = %s, .default_value = ",
                    c->name,
                    type_str,
                    struct_name,
                    member_name,
                    struct_name,
                    member_name,
                    flags_str);
            if (c->has_default) {
                emit_sql_default_literal(fs, c);
            } else {
                fputs("NULL", fs);
            }
            fprintf(fs, "},\n");
        } else if (c->has_default) {
            fprintf(
                fs, "    CORM_FIELD(%s, %s, %s, %s, ", struct_name, c->name, type_str, flags_str);
            emit_sql_default_literal(fs, c);
            fprintf(fs, "),\n");
        } else {
            fprintf(fs,
                    "    CORM_FIELD(%s, %s, %s, %s, NULL),\n",
                    struct_name,
                    c->name,
                    type_str,
                    flags_str);
        }
    }
    fprintf(fs, "};\n\n");

    int pk_count = 0;
    for (int i = 0; i < tbl->col_count; i++) {
        if (tbl->cols[i].pk) {
            pk_count++;
        }
    }
    if (pk_count > 1) {
        fprintf(fs, "static corm_field_t* %s_pks[] = {\n", struct_name);
        for (int i = 0; i < tbl->col_count; i++) {
            if (tbl->cols[i].pk) {
                fprintf(fs, "    &%s_fields[%d],\n", struct_name, i);
            }
        }
        fprintf(fs, "};\n\n");
    }

    fprintf(fs,
            "corm_model_t %s_model = {\n    .table_name = \"%s\",\n"
            "    .struct_size = sizeof(%s),\n    .fields = %s_fields,\n"
            "    .field_count = %d,\n",
            struct_name,
            tbl->name,
            struct_name,
            struct_name,
            tbl->col_count);
    for (int i = 0; i < tbl->col_count; i++) {
        if (tbl->cols[i].pk) {
            fprintf(fs, "    .primary_key = &%s_fields[%d],\n", struct_name, i);
            break;
        }
    }
    fprintf(fs,
            "    .before_create = NULL,\n    .after_create  = NULL,\n"
            "    .before_update = NULL,\n    .after_update  = NULL,\n"
            "    .before_delete = NULL,\n    .after_delete  = NULL,\n"
            "    .relations     = NULL,\n    .relation_count = 0,\n");
    if (pk_count > 1) {
        fprintf(fs,
                "    .primary_keys   = %s_pks,\n    .primary_key_count = %d,\n};\n",
                struct_name,
                pk_count);
    } else {
        fprintf(fs, "    .primary_keys   = NULL,\n    .primary_key_count = 0,\n};\n");
    }
    if (ferror(fs) || fclose(fs) != 0) {
        die_fmt("failed writing %s", src_path);
    }
}

/* Generate both `.h` and `.c` model binding files for `tbl` in `output_dir`. */
void
emit_header(tbl_t* tbl, const char* output_dir, const char* prefix, int verbose)
{
    const char* pfx = prefix ? prefix : "";
    if (!is_safe_c_ident(tbl->name)) {
        die_fmt("Unsafe table identifier: %s", tbl->name);
    }
    if (pfx[0] != '\0' && !is_safe_c_ident(pfx)) {
        die_fmt("Unsafe prefix identifier: %s", pfx);
    }
    for (int i = 0; i < tbl->col_count; i++) {
        if (!is_safe_c_ident(tbl->cols[i].name)) {
            die_fmt("Unsafe column identifier: %s", tbl->cols[i].name);
        }
    }

    char hdr_path[1024];
    char src_path[1024];
    int  hn = snprintf(hdr_path, sizeof(hdr_path), "%s/%s%s.h", output_dir, pfx, tbl->name);
    int  sn = snprintf(src_path, sizeof(src_path), "%s/%s%s.c", output_dir, pfx, tbl->name);
    if (hn < 0 || (size_t)hn >= sizeof(hdr_path) || sn < 0 || (size_t)sn >= sizeof(src_path)) {
        die_fmt("Output file path too long: %s%s", pfx, tbl->name);
    }

    char struct_name[512];
    if (strlen(pfx) + strlen(tbl->name) >= sizeof(struct_name)) {
        die_fmt("Table name too long: %s%s", pfx, tbl->name);
    }
    snprintf(struct_name, sizeof(struct_name), "%s%s", pfx, tbl->name);
    if (struct_name[0] >= 'a' && struct_name[0] <= 'z') {
        struct_name[0] -= 32;
    }

    char guard[sizeof(struct_name) + 16];
    snprintf(guard, sizeof(guard), "CORM_MODEL_%s_H", struct_name);
    for (char* q = guard; *q; q++) {
        if (!isalnum((unsigned char)*q) && *q != '_') {
            *q = '_';
        }
    }

    emit_header_file(tbl, hdr_path, struct_name, guard);
    emit_source_file(tbl, src_path, pfx, struct_name);

    if (verbose) {
        fprintf(stderr, "  generated: %s, %s\n", hdr_path, src_path);
    }
}
