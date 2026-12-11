/**
 * @file corm_gen.h
 * @brief Shared schema structures and parser/codegen declarations for the corm-gen CLI tool.
 */
#ifndef CORM_GEN_H
#define CORM_GEN_H

#include <stdio.h>

#define SQLITE_MAX_COLUMNS 64
#define SQLITE_MAX_NAME 256
#define SQL_MAX_FILE_BYTES (16u * 1024u * 1024u)

typedef enum {
    TYPE_INT,
    TYPE_INT64,
    TYPE_FLOAT,
    TYPE_DOUBLE,
    TYPE_STRING,
    TYPE_TEXT,
    TYPE_BLOB,
    TYPE_BOOL,
    TYPE_DATETIME,
    TYPE_JSON,
    TYPE_JSONB
} corm_type_t;

typedef struct {
    char         name[SQLITE_MAX_NAME];
    char         sql_type[64];
    unsigned int not_null : 1;
    unsigned int pk : 1;
    unsigned int autoinc : 1;
    unsigned int unique : 1;
    char         default_val[256];
    unsigned int has_default : 1;
    unsigned int is_str_default : 1; /* 1 if default is a quoted string literal */
} col_t;

typedef struct {
    char  name[SQLITE_MAX_NAME];
    col_t cols[SQLITE_MAX_COLUMNS];
    int   col_count;
} tbl_t;

FILE* fopen_nofollow_write(const char* path);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 1, 2)))
#endif
void
die_fmt(const char* fmt, ...);

int         parse_positive_int_strict(const char* s, int max_val);
corm_type_t sql_type_to_corm(const char* type_str);
void        read_schema_from_sql(const char* path, tbl_t** out_tables, int* out_count);
void        emit_header(tbl_t* tbl, const char* output_dir, const char* prefix, int verbose);

#endif /* CORM_GEN_H */
