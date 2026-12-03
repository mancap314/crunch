#ifndef CRUNCH_IO_H
#define CRUNCH_IO_H

#include "crunch/column.h"
#include "crunch/core.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Thread-local last I/O error helper ---- */
const CrError *cr_last_error(void);
void cr_set_last_error(CrStatus code, const char *fmt, ...);

/* ---- CSV ---- */
typedef struct CrCsvOpts {
    char sep;              /* 0 => ',' */
    char quote;            /* 0 => '"' */
    char escape;           /* 0 => '"' */
    bool no_header;        /* false => first row is header */
    bool no_quote;         /* true => disable quote parsing */
    size_t skip_rows;      /* leading lines to skip before header/data */
    const char *na_string; /* NULL => "NA" (empty also NA for numerics) */
    size_t sample_rows;    /* 0 => 1024 rows for type inference */
    /* Optional explicit schema override */
    size_t n_schema_cols;
    const char *const *schema_names;
    const CrDType *schema_types;
} CrCsvOpts;

#define cr_csv_opts(...) ((CrCsvOpts){__VA_ARGS__})

CrTable *cr_io_read_csv(const char *path, CrCsvOpts opts, CrError *err);
CrStatus cr_io_write_csv(const CrTable *tbl, const char *path, CrCsvOpts opts,
                         CrError *err);

/* ---- Parquet (100% pure C11 codec with ZSTD / GZIP / Uncompressed) ---- */
typedef enum CrParquetCompression {
    CR_PARQUET_ZSTD = 0,
    CR_PARQUET_UNCOMPRESSED = 1,
    CR_PARQUET_GZIP = 2
} CrParquetCompression;

struct CrExpr;

typedef struct CrParquetReadOpts {
    bool no_mmap;
    size_t n_proj_cols;
    const char *const *proj_cols;
    const struct CrExpr *pushdown_pred;
} CrParquetReadOpts;

typedef struct CrParquetWriteOpts {
    CrParquetCompression compression;
    size_t row_group_size; /* 0 => 65536 */
} CrParquetWriteOpts;

#define cr_parquet_read_opts(...) ((CrParquetReadOpts){__VA_ARGS__})
#define cr_parquet_write_opts(...) ((CrParquetWriteOpts){__VA_ARGS__})

CrTable *cr_io_read_parquet(const char *path, CrParquetReadOpts opts,
                            CrError *err);
CrStatus cr_io_write_parquet(const CrTable *tbl, const char *path,
                             CrParquetWriteOpts opts, CrError *err);

/* ---- SQLite (libsqlite3) ---- */
CrTable *cr_io_read_sqlite(const char *db_path, const char *query_or_table,
                           CrError *err);
CrStatus cr_io_write_sqlite(const CrTable *tbl, const char *db_path,
                            const char *table_name, bool replace, CrError *err);

/* ---- PostgreSQL (COPY BINARY format + libpq when available) ---- */
CrStatus cr_pg_copy_bin_encode(const CrTable *tbl, uint8_t **out_buf,
                               size_t *out_len, CrError *err);
CrTable *cr_pg_copy_bin_decode(const uint8_t *buf, size_t len,
                               size_t n_cols, const char *const *col_names,
                               const CrDType *col_types, CrError *err);

CrTable *cr_io_read_postgres(const char *conninfo, const char *query_or_table,
                             CrError *err);
CrStatus cr_io_write_postgres(const CrTable *tbl, const char *conninfo,
                              const char *table_name, bool truncate_first,
                              CrError *err);

/* ---- Excel (.xlsx via pure C minizip + expat SAX + zlib) ---- */
CrTable *cr_io_read_xlsx(const char *path, const char *sheet_name,
                         bool no_header, CrError *err);
CrStatus cr_io_write_xlsx(const CrTable *tbl, const char *path,
                          const char *sheet_name, CrError *err);

#ifdef __cplusplus
}
#endif

#endif /* CRUNCH_IO_H */
