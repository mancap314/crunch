#ifndef CRUNCH_COLUMN_H
#define CRUNCH_COLUMN_H

#include "crunch/core.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CR_MORSEL_SIZE 65536u
#define CR_STR_INLINE_MAX 12u

typedef enum CrDType {
    CR_TYPE_I32 = 0,
    CR_TYPE_I64 = 1,
    CR_TYPE_F64 = 2,
    CR_TYPE_BOOL = 3,
    CR_TYPE_STR = 4,
    CR_TYPE_DATE32 = 5,
    CR_TYPE_TIMESTAMP_US = 6,
    CR_TYPE_DICT = 7 /* int32_t dictionary codes into dict_values (CR_TYPE_STR) */
} CrDType;

const char *cr_dtype_name(CrDType t);
size_t cr_dtype_size(CrDType t);

/*
 * 16-byte Arrow/Umbra-style StringView:
 *   - Strings <= 12 bytes live completely inline (zero heap indirection)
 *   - Longer strings store a 4-byte prefix + pointer into column's string arena
 */
typedef struct CrStringView {
    uint32_t len;
    char prefix[4];
    union {
        char inline_tail[8];
        const char *ptr;
    } data;
} CrStringView;

CR_INLINE const char *cr_sv_ptr(const CrStringView *sv) {
    if (sv->len <= CR_STR_INLINE_MAX) {
        return sv->prefix;
    }
    return sv->data.ptr;
}

typedef struct CrColumnStorage {
    atomic_int refs;
    CrDType dtype;
    size_t len;
    size_t capacity;
    void *data;         /* 64-byte aligned contiguous buffer */
    uint64_t *validity; /* NULL => no nulls; otherwise 1 bit/row (LSB-first) */
    CrArena str_arena;
    struct CrColumnStorage *dict_values; /* CR_TYPE_STR dictionary for CR_TYPE_DICT */
} CrColumnStorage;

typedef struct CrColumn {
    char *name;
    CrDType dtype;
    size_t len;
    size_t capacity;
    void *data;
    uint64_t *validity;
    CrColumnStorage *storage;
} CrColumn;

typedef struct CrSelectionVector {
    uint32_t *indices;
    size_t len;
} CrSelectionVector;

CrStatus cr_column_init(CrColumn *col, const char *name, CrDType dtype,
                        size_t capacity);
CrStatus cr_column_share(CrColumn *dst, const CrColumn *src,
                         const char *new_name);
void cr_column_destroy(CrColumn *col);

CrStatus cr_column_ensure_validity(CrColumn *col);
bool cr_column_is_valid(const CrColumn *col, size_t row);
void cr_column_set_null(CrColumn *col, size_t row, bool is_null);

/* Returns string view for either CR_TYPE_STR or CR_TYPE_DICT column. */
CrStringView cr_column_get_sv(const CrColumn *col, size_t row);

/* Copies a slice/selection of rows (or shares zero-copy if sel == NULL & full). */
CrStatus cr_column_take(const CrColumn *src, const uint32_t *sel, size_t n_rows,
                        CrColumn *dst);

/* Converts a CR_TYPE_STR column into dictionary-encoded CR_TYPE_DICT. */
CrStatus cr_column_to_dict(const CrColumn *src, CrColumn *dst);

/*
 * Immutable/CoW columnar table with atomic refcounting for zero-copy sharing
 * across retained DataFrame chains.
 */
typedef struct CrTable {
    atomic_int refs;
    size_t n_cols;
    size_t n_rows;
    size_t cap_cols;
    CrColumn *cols;
} CrTable;

CrTable *cr_table_create(size_t initial_col_cap);
CrTable *cr_table_retain(CrTable *tbl);
void cr_table_release(CrTable *tbl);

ptrdiff_t cr_table_find_col(const CrTable *tbl, const char *name);
CrStatus cr_table_add_i32(CrTable *tbl, const char *name, const int32_t *vals,
                          size_t n_rows);
CrStatus cr_table_add_i64(CrTable *tbl, const char *name, const int64_t *vals,
                          size_t n_rows);
CrStatus cr_table_add_f64(CrTable *tbl, const char *name, const double *vals,
                          size_t n_rows);
CrStatus cr_table_add_bool(CrTable *tbl, const char *name, const uint8_t *vals,
                           size_t n_rows);
CrStatus cr_table_add_str(CrTable *tbl, const char *name,
                          const char *const *vals, size_t n_rows);
CrStatus cr_table_add_dict(CrTable *tbl, const char *name,
                           const char *const *vals, size_t n_rows);
CrStatus cr_table_add_column_move(CrTable *tbl, CrColumn *col);

/* Zero-copy shallow clone of table metadata (shares all column storage). */
CrTable *cr_table_shallow_clone(const CrTable *tbl);

void cr_table_print(const CrTable *tbl, size_t max_rows);

#ifdef __cplusplus
}
#endif

#endif /* CRUNCH_COLUMN_H */
