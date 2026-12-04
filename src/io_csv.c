#define _POSIX_C_SOURCE 200809L
#include "plan_internal.h"
#include "crunch/io.h"
#include "crunch/thread_pool.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#if (defined(__x86_64__) || defined(_M_X64)) && \
    (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define CR_CSV_X86_SIMD 1
#else
#define CR_CSV_X86_SIMD 0
#endif

static _Thread_local CrError g_last_io_err;

const CrError *cr_last_error(void) { return &g_last_io_err; }

void cr_set_last_error(CrStatus code, const char *fmt, ...) {
    g_last_io_err.code = code;
    if (!fmt) {
        g_last_io_err.message[0] = '\0';
        return;
    }
    va_list args;
    va_start(args, fmt);
    vsnprintf(g_last_io_err.message, sizeof(g_last_io_err.message), fmt, args);
    va_end(args);
}

static void normalize_csv_opts(CrCsvOpts *o) {
    if (o->sep == 0) o->sep = ',';
    if (o->quote == 0) o->quote = '"';
    if (o->escape == 0) o->escape = '"';
    if (!o->na_string) o->na_string = "NA";
    if (o->sample_rows == 0) o->sample_rows = 1024u;
}

typedef struct CsvMappedFile {
    const char *data;
    size_t size;
    bool is_mmap;
} CsvMappedFile;

static bool map_file_ro(const char *path, CsvMappedFile *mf, CrError *err) {
    memset(mf, 0, sizeof(*mf));
#ifdef _WIN32
    HANDLE hFile = CreateFileA(
        path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (hFile == INVALID_HANDLE_VALUE) {
        cr_error_set(err, CR_ERR_IO, "Failed to open '%s' (Win32 error %lu)",
                     path, (unsigned long)GetLastError());
        return false;
    }
    LARGE_INTEGER file_size;
    if (!GetFileSizeEx(hFile, &file_size)) {
        DWORD e = GetLastError();
        CloseHandle(hFile);
        cr_error_set(err, CR_ERR_IO, "GetFileSizeEx failed on '%s' (Win32 error %lu)",
                     path, (unsigned long)e);
        return false;
    }
    if (file_size.QuadPart == 0) {
        CloseHandle(hFile);
        mf->data = "";
        mf->size = 0;
        mf->is_mmap = false;
        return true;
    }
    HANDLE hMap = CreateFileMappingA(hFile, NULL, PAGE_READONLY, 0, 0, NULL);
    if (!hMap) {
        DWORD e = GetLastError();
        CloseHandle(hFile);
        cr_error_set(err, CR_ERR_IO,
                     "CreateFileMapping failed on '%s' (Win32 error %lu)",
                     path, (unsigned long)e);
        return false;
    }
    void *p = MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, 0);
    DWORD map_err = p ? 0u : GetLastError();
    CloseHandle(hMap);
    CloseHandle(hFile);
    if (!p) {
        cr_error_set(err, CR_ERR_IO,
                     "MapViewOfFile failed on '%s' (Win32 error %lu)",
                     path, (unsigned long)map_err);
        return false;
    }
    mf->data = (const char *)p;
    mf->size = (size_t)file_size.QuadPart;
    mf->is_mmap = true;
    return true;
#else
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        cr_error_set(err, CR_ERR_IO, "Failed to open '%s': %s", path,
                     strerror(errno));
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        cr_error_set(err, CR_ERR_IO, "fstat failed on '%s': %s", path,
                     strerror(errno));
        close(fd);
        return false;
    }
    if (st.st_size == 0) {
        close(fd);
        mf->data = "";
        mf->size = 0;
        mf->is_mmap = false;
        return true;
    }
    void *p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (p == MAP_FAILED) {
        cr_error_set(err, CR_ERR_IO, "mmap failed on '%s': %s", path,
                     strerror(errno));
        return false;
    }
#ifdef MADV_SEQUENTIAL
    madvise(p, (size_t)st.st_size, MADV_SEQUENTIAL);
#endif
    mf->data = (const char *)p;
    mf->size = (size_t)st.st_size;
    mf->is_mmap = true;
    return true;
#endif
}

static void unmap_file(CsvMappedFile *mf) {
    if (mf->is_mmap && mf->data) {
#ifdef _WIN32
        UnmapViewOfFile(mf->data);
#else
        munmap((void *)mf->data, mf->size);
#endif
    }
    memset(mf, 0, sizeof(*mf));
}

typedef struct CsvChunkInfo {
    size_t byte_start;
    size_t byte_end;
    size_t cnt[2];
    size_t first[2];
    uint8_t end_p0;
    size_t start_row;
    size_t n_rows;
    size_t first_row_off;
} CsvChunkInfo;

static void scan_chunk_scalar(const char *buf, size_t start, size_t end,
                              char quote, bool no_quote, CsvChunkInfo *ci) {
    uint8_t p = 0;
    size_t cnt0 = 0, cnt1 = 0;
    size_t first0 = SIZE_MAX, first1 = SIZE_MAX;
    for (size_t i = start; i < end; i++) {
        char c = buf[i];
        if (!no_quote && c == quote) {
            p ^= 1u;
        } else if (c == '\n') {
            if (p == 0u) {
                cnt0++;
                if (first0 == SIZE_MAX) first0 = i + 1u;
            } else {
                cnt1++;
                if (first1 == SIZE_MAX) first1 = i + 1u;
            }
        }
    }
    ci->cnt[0] = cnt0;
    ci->cnt[1] = cnt1;
    ci->first[0] = first0;
    ci->first[1] = first1;
    ci->end_p0 = p;
}

#if CR_CSV_X86_SIMD
__attribute__((target("avx2"))) static void
scan_chunk_avx2(const char *buf, size_t start, size_t end, char quote,
                bool no_quote, CsvChunkInfo *ci) {
    __m256i vnl = _mm256_set1_epi8('\n');
    __m256i vq = _mm256_set1_epi8(quote);
    uint8_t p = 0;
    size_t cnt[2] = {0, 0};
    size_t first[2] = {SIZE_MAX, SIZE_MAX};
    size_t i = start;

    while (i + 32u <= end) {
        __m256i chunk = _mm256_loadu_si256((const __m256i *)(buf + i));
        uint32_t nl_mask =
            (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, vnl));
        uint32_t q_mask =
            no_quote
                ? 0u
                : (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, vq));

        if (q_mask == 0u) {
            if (nl_mask) {
                cnt[p] += (size_t)__builtin_popcount(nl_mask);
                if (first[p] == SIZE_MAX) {
                    first[p] = i + (unsigned)__builtin_ctz(nl_mask) + 1u;
                }
            }
            i += 32u;
            continue;
        }

        uint32_t combined = nl_mask | q_mask;
        while (combined) {
            unsigned bit = (unsigned)__builtin_ctz(combined);
            char c = buf[i + bit];
            if (!no_quote && c == quote) {
                p ^= 1u;
            } else if (c == '\n') {
                cnt[p]++;
                if (first[p] == SIZE_MAX) first[p] = i + bit + 1u;
            }
            combined &= combined - 1u;
        }
        i += 32u;
    }

    for (; i < end; i++) {
        char c = buf[i];
        if (!no_quote && c == quote) {
            p ^= 1u;
        } else if (c == '\n') {
            cnt[p]++;
            if (first[p] == SIZE_MAX) first[p] = i + 1u;
        }
    }

    ci->cnt[0] = cnt[0];
    ci->cnt[1] = cnt[1];
    ci->first[0] = first[0];
    ci->first[1] = first[1];
    ci->end_p0 = p;
}
#endif

typedef struct CsvCountTask {
    const char *buf;
    size_t scan_limit;
    char quote;
    bool no_quote;
    bool use_avx2;
    CsvChunkInfo *chunks;
} CsvCountTask;

static void csv_count_worker(size_t sc, size_t ec, size_t wid, void *ctx) {
    (void)wid;
    CsvCountTask *t = (CsvCountTask *)ctx;
    for (size_t c = sc; c < ec; c++) {
        CsvChunkInfo *ci = &t->chunks[c];
        size_t s = ci->byte_start;
        size_t e = ci->byte_end;
        if (e > t->scan_limit) e = t->scan_limit;
        if (s >= e) {
            ci->cnt[0] = ci->cnt[1] = 0;
            ci->first[0] = ci->first[1] = SIZE_MAX;
            ci->end_p0 = 0;
            continue;
        }
#if CR_CSV_X86_SIMD
        if (t->use_avx2) {
            scan_chunk_avx2(t->buf, s, e, t->quote, t->no_quote, ci);
            continue;
        }
#endif
        scan_chunk_scalar(t->buf, s, e, t->quote, t->no_quote, ci);
    }
}

typedef struct CsvFieldSpan {
    const char *ptr;
    size_t len;
    bool needs_unescape;
} CsvFieldSpan;

static size_t parse_csv_row(const char *line, size_t line_len, CrCsvOpts opts,
                            CsvFieldSpan *out_fields, size_t max_fields) {
    /* Strip trailing \r\n or \n */
    while (line_len > 0 &&
           (line[line_len - 1u] == '\n' || line[line_len - 1u] == '\r')) {
        line_len--;
    }

    size_t n_fields = 0;
    size_t pos = 0;
    for (;;) {
        if (n_fields >= max_fields) break;
        if (!opts.no_quote && pos < line_len && line[pos] == opts.quote) {
            pos++;
            size_t start = pos;
            bool unesc = false;
            while (pos < line_len) {
                if (line[pos] == opts.escape && pos + 1u < line_len &&
                    line[pos + 1u] == opts.quote) {
                    unesc = true;
                    pos += 2u;
                    continue;
                }
                if (line[pos] == opts.quote) {
                    break;
                }
                pos++;
            }
            out_fields[n_fields].ptr = line + start;
            out_fields[n_fields].len = pos - start;
            out_fields[n_fields].needs_unescape = unesc;
            n_fields++;
            if (pos < line_len && line[pos] == opts.quote) pos++;
            while (pos < line_len && line[pos] != opts.sep) pos++;
            if (pos < line_len && line[pos] == opts.sep) {
                pos++;
                continue;
            }
            break;
        } else {
            size_t start = pos;
            while (pos < line_len && line[pos] != opts.sep) pos++;
            out_fields[n_fields].ptr = line + start;
            out_fields[n_fields].len = pos - start;
            out_fields[n_fields].needs_unescape = false;
            n_fields++;
            if (pos < line_len && line[pos] == opts.sep) {
                pos++;
                continue;
            }
            break;
        }
    }
    return n_fields;
}

static size_t parse_csv_row_next(const char *buf, size_t *pos_io,
                                 size_t file_size, CrCsvOpts opts,
                                 CsvFieldSpan *out_fields, size_t max_fields) {
    size_t pos = *pos_io;
    size_t n_fields = 0;
    for (;;) {
        if (n_fields >= max_fields) {
            bool in_q = false;
            while (pos < file_size) {
                char ch = buf[pos++];
                if (!opts.no_quote && ch == opts.quote) in_q = !in_q;
                else if (ch == '\n' && !in_q) break;
            }
            break;
        }
        if (!opts.no_quote && pos < file_size && buf[pos] == opts.quote) {
            pos++;
            size_t start = pos;
            bool unesc = false;
            while (pos < file_size) {
                if (buf[pos] == opts.escape && pos + 1u < file_size &&
                    buf[pos + 1u] == opts.quote) {
                    unesc = true;
                    pos += 2u;
                    continue;
                }
                if (buf[pos] == opts.quote) {
                    break;
                }
                pos++;
            }
            out_fields[n_fields].ptr = buf + start;
            out_fields[n_fields].len = pos - start;
            out_fields[n_fields].needs_unescape = unesc;
            n_fields++;
            if (pos < file_size && buf[pos] == opts.quote) pos++;
            while (pos < file_size && buf[pos] != opts.sep &&
                   buf[pos] != '\n') {
                pos++;
            }
            if (pos < file_size && buf[pos] == opts.sep) {
                pos++;
                continue;
            }
            if (pos < file_size && buf[pos] == '\n') pos++;
            break;
        } else {
            size_t start = pos;
            while (pos < file_size && buf[pos] != opts.sep &&
                   buf[pos] != '\n') {
                pos++;
            }
            size_t fend = pos;
            if (fend > start && buf[fend - 1u] == '\r' &&
                (pos == file_size || buf[pos] == '\n')) {
                fend--;
            }
            out_fields[n_fields].ptr = buf + start;
            out_fields[n_fields].len = fend - start;
            out_fields[n_fields].needs_unescape = false;
            n_fields++;
            if (pos < file_size && buf[pos] == opts.sep) {
                pos++;
                continue;
            }
            if (pos < file_size && buf[pos] == '\n') pos++;
            break;
        }
    }
    *pos_io = pos;
    return n_fields;
}

static bool try_parse_i64(const char *s, size_t len, int64_t *out) {
    if (len == 0) return false;
    size_t i = 0;
    while (i < len && (s[i] == ' ' || s[i] == '\t')) i++;
    while (len > i && (s[len - 1u] == ' ' || s[len - 1u] == '\t')) len--;
    if (i >= len) return false;

    bool neg = false;
    if (s[i] == '-') {
        neg = true;
        i++;
    } else if (s[i] == '+') {
        i++;
    }
    if (i >= len) return false;

    uint64_t acc = 0;
    for (; i < len; i++) {
        unsigned d = (unsigned)(s[i] - '0');
        if (d > 9u) return false;
        if (acc > (UINT64_MAX - d) / 10u) return false;
        acc = acc * 10u + d;
    }
    if (neg) {
        if (acc > (uint64_t)INT64_MAX + 1u) return false;
        *out = (acc == (uint64_t)INT64_MAX + 1u) ? INT64_MIN : -(int64_t)acc;
    } else {
        if (acc > (uint64_t)INT64_MAX) return false;
        *out = (int64_t)acc;
    }
    return true;
}

static bool try_parse_f64(const char *s, size_t len, double *out) {
    if (len == 0 || len >= 128u) return false;
    size_t i = 0;
    while (i < len && (s[i] == ' ' || s[i] == '\t')) i++;
    if (i == len) return false;
    bool neg = false;
    if (s[i] == '-') {
        neg = true;
        i++;
    } else if (s[i] == '+') {
        i++;
    }
    if (i < len && (uint8_t)(s[i] - '0') <= 9u) {
        uint64_t mant = 0;
        int sig_digits = 0;
        size_t j = i;
        while (j < len && (uint8_t)(s[j] - '0') <= 9u) {
            uint64_t d = (uint64_t)(s[j] - '0');
            if (mant != 0 || d != 0) sig_digits++;
            if (sig_digits > 15) goto fallback;
            mant = mant * 10u + d;
            j++;
        }
        int frac_digits = 0;
        if (j < len && s[j] == '.') {
            j++;
            size_t frac_start = j;
            while (j < len && (uint8_t)(s[j] - '0') <= 9u) {
                uint64_t d = (uint64_t)(s[j] - '0');
                if (mant != 0 || d != 0) sig_digits++;
                if (sig_digits > 15) goto fallback;
                mant = mant * 10u + d;
                j++;
            }
            frac_digits = (int)(j - frac_start);
            if (frac_start - 1u == i && frac_digits == 0) return false;
        }
        if (j < len && (s[j] == 'e' || s[j] == 'E')) goto fallback;
        while (j < len && (s[j] == ' ' || s[j] == '\t')) j++;
        if (j == len && frac_digits <= 22) {
            static const double pow10_tbl[23] = {
                1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,
                1e8,  1e9,  1e10, 1e11, 1e12, 1e13, 1e14, 1e15,
                1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
            double v = (double)mant;
            if (frac_digits > 0) v /= pow10_tbl[frac_digits];
            *out = neg ? -v : v;
            return true;
        }
        if (j < len) return false;
    }
fallback:;
    char tmp[128];
    memcpy(tmp, s, len);
    tmp[len] = '\0';
    char *endp = NULL;
    double v = strtod(tmp, &endp);
    if (endp == tmp) return false;
    while (*endp == ' ' || *endp == '\t') endp++;
    if (*endp != '\0') return false;
    *out = v;
    return true;
}

static bool try_parse_bool(const char *s, size_t len, uint8_t *out) {
    if (len == 4u && (memcmp(s, "true", 4u) == 0 || memcmp(s, "TRUE", 4u) == 0)) {
        *out = 1u;
        return true;
    }
    if (len == 5u &&
        (memcmp(s, "false", 5u) == 0 || memcmp(s, "FALSE", 5u) == 0)) {
        *out = 0u;
        return true;
    }
    return false;
}

static bool is_na_field(const char *s, size_t len, const char *na_str) {
    if (len == 0) return true;
    size_t nl = strlen(na_str);
    return len == nl && memcmp(s, na_str, nl) == 0;
}

typedef struct CsvNullVec {
    uint32_t *rows;
    size_t len;
    size_t cap;
} CsvNullVec;

static void record_csv_null(CsvNullVec *nv, uint32_t row) {
    if (nv->len == nv->cap) {
        size_t nc = nv->cap ? (nv->cap * 2u) : 64u;
        uint32_t *nr = (uint32_t *)realloc(nv->rows, nc * sizeof(uint32_t));
        if (!nr) return;
        nv->rows = nr;
        nv->cap = nc;
    }
    nv->rows[nv->len++] = row;
}

typedef struct CsvParseTask {
    const char *buf;
    size_t file_size;
    const CsvChunkInfo *chunks;
    CrCsvOpts opts;
    CrTable *tbl;
    CrArena *worker_col_arenas;
    CsvNullVec *worker_nulls;
} CsvParseTask;

static void csv_parse_chunk_worker(size_t start_c, size_t end_c,
                                   size_t worker_id, void *ctx) {
    CsvParseTask *t = (CsvParseTask *)ctx;
    size_t n_cols = t->tbl->n_cols;
    CsvFieldSpan *fields =
        (CsvFieldSpan *)malloc(n_cols * sizeof(CsvFieldSpan));
    if (!fields) return;
    CrArena *col_arenas = &t->worker_col_arenas[worker_id * n_cols];
    CsvNullVec *null_vecs = &t->worker_nulls[worker_id * n_cols];
    size_t na_len = strlen(t->opts.na_string);
    char stack_tmp[256];

    for (size_t cidx = start_c; cidx < end_c; cidx++) {
        const CsvChunkInfo *ci = &t->chunks[cidx];
        if (ci->n_rows == 0) continue;
        size_t pos = ci->first_row_off;
        size_t r_end = ci->start_row + ci->n_rows;

        for (size_t r = ci->start_row; r < r_end; r++) {
            size_t nf = parse_csv_row_next(t->buf, &pos, t->file_size, t->opts,
                                           fields, n_cols);

            for (size_t c = 0; c < n_cols; c++) {
                CrColumn *col = &t->tbl->cols[c];
                if (c >= nf) {
                    record_csv_null(&null_vecs[c], (uint32_t)r);
                    continue;
                }
                const char *fp = fields[c].ptr;
                size_t fl = fields[c].len;

                if (col->dtype != CR_TYPE_STR &&
                    is_na_field(fp, fl, t->opts.na_string)) {
                    record_csv_null(&null_vecs[c], (uint32_t)r);
                    continue;
                }
                if (col->dtype == CR_TYPE_STR && fl == na_len &&
                    memcmp(fp, t->opts.na_string, fl) == 0) {
                    record_csv_null(&null_vecs[c], (uint32_t)r);
                    continue;
                }

                if (col->dtype == CR_TYPE_I64) {
                    int64_t iv = 0;
                    if (try_parse_i64(fp, fl, &iv)) {
                        ((int64_t *)col->data)[r] = iv;
                    } else {
                        record_csv_null(&null_vecs[c], (uint32_t)r);
                    }
                } else if (col->dtype == CR_TYPE_F64) {
                    double dv = 0.0;
                    if (try_parse_f64(fp, fl, &dv)) {
                        ((double *)col->data)[r] = dv;
                    } else {
                        record_csv_null(&null_vecs[c], (uint32_t)r);
                    }
                } else if (col->dtype == CR_TYPE_BOOL) {
                    uint8_t bv = 0;
                    if (try_parse_bool(fp, fl, &bv)) {
                        ((uint8_t *)col->data)[r] = bv;
                    } else {
                        record_csv_null(&null_vecs[c], (uint32_t)r);
                    }
                } else if (col->dtype == CR_TYPE_STR) {
                    CrStringView sv = {0};
                    if (!fields[c].needs_unescape) {
                        sv.len = (uint32_t)fl;
                        if (fl <= CR_STR_INLINE_MAX) {
                            memcpy(sv.prefix, fp, fl);
                        } else {
                            memcpy(sv.prefix, fp, 4u);
                            sv.data.ptr = cr_arena_strdup(&col_arenas[c], fp, fl);
                        }
                    } else {
                        char *tmp = (fl < sizeof(stack_tmp))
                                        ? stack_tmp
                                        : (char *)malloc(fl + 1u);
                        if (!tmp) {
                            record_csv_null(&null_vecs[c], (uint32_t)r);
                            continue;
                        }
                        size_t out_l = 0;
                        for (size_t k = 0; k < fl; k++) {
                            if (fp[k] == t->opts.escape && k + 1u < fl &&
                                fp[k + 1u] == t->opts.quote) {
                                tmp[out_l++] = t->opts.quote;
                                k++;
                            } else {
                                tmp[out_l++] = fp[k];
                            }
                        }
                        tmp[out_l] = '\0';
                        sv.len = (uint32_t)out_l;
                        if (out_l <= CR_STR_INLINE_MAX) {
                            memcpy(sv.prefix, tmp, out_l);
                        } else {
                            memcpy(sv.prefix, tmp, 4u);
                            sv.data.ptr =
                                cr_arena_strdup(&col_arenas[c], tmp, out_l);
                        }
                        if (tmp != stack_tmp) free(tmp);
                    }
                    ((CrStringView *)col->data)[r] = sv;
                }
            }
        }
    }
    free(fields);
}

CrTable *cr_io_read_csv(const char *path, CrCsvOpts opts, CrError *err) {
    if (!path) {
        cr_error_set(err, CR_ERR_INVALID_ARG, "CSV path cannot be NULL");
        return NULL;
    }
    normalize_csv_opts(&opts);

    CsvMappedFile mf;
    if (!map_file_ro(path, &mf, err)) return NULL;

    size_t start_off = 0;
    for (size_t s = 0; s < opts.skip_rows && start_off < mf.size; s++) {
        while (start_off < mf.size && mf.data[start_off] != '\n') start_off++;
        if (start_off < mf.size) start_off++;
    }

    if (start_off >= mf.size) {
        unmap_file(&mf);
        return cr_table_create(4u);
    }

    /* Scan only up to header + sample_rows lines upfront for schema inference */
    size_t max_sample_lines = (opts.no_header ? 0u : 1u) + opts.sample_rows;
    if (max_sample_lines == 0) max_sample_lines = 1u;
    size_t *sample_starts =
        (size_t *)malloc((max_sample_lines + 1u) * sizeof(size_t));
    if (!sample_starts) {
        unmap_file(&mf);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }
    size_t n_sample_lines = 0;
    {
        bool in_q = false;
        size_t pos = start_off;
        sample_starts[n_sample_lines++] = pos;
        while (pos < mf.size) {
            char c = mf.data[pos++];
            if (!opts.no_quote && c == opts.quote) {
                in_q = !in_q;
            } else if (c == '\n' && !in_q) {
                if (pos < mf.size) {
                    if (n_sample_lines >= max_sample_lines) {
                        sample_starts[n_sample_lines] = pos;
                        break;
                    }
                    sample_starts[n_sample_lines++] = pos;
                } else {
                    break;
                }
            }
        }
        if (pos == mf.size) {
            sample_starts[n_sample_lines] = mf.size;
        }
    }

    if (n_sample_lines == 0) {
        free(sample_starts);
        unmap_file(&mf);
        return cr_table_create(4u);
    }

    size_t first_end = sample_starts[1];
    size_t max_probe = 1024u;
    CsvFieldSpan *probe =
        (CsvFieldSpan *)malloc(max_probe * sizeof(CsvFieldSpan));
    if (!probe) {
        free(sample_starts);
        unmap_file(&mf);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }
    size_t n_cols = parse_csv_row(mf.data + sample_starts[0],
                                  first_end - sample_starts[0], opts, probe,
                                  max_probe);
    if (opts.n_schema_cols > 0) {
        n_cols = opts.n_schema_cols;
    }

    char **col_names = (char **)calloc(n_cols, sizeof(char *));
    CrDType *col_types = (CrDType *)calloc(n_cols, sizeof(CrDType));
    if (!col_names || !col_types) {
        free(col_names);
        free(col_types);
        free(probe);
        free(sample_starts);
        unmap_file(&mf);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }

    size_t data_row_offset = opts.no_header ? 0u : 1u;
    size_t data_start_off =
        (n_sample_lines > data_row_offset) ? sample_starts[data_row_offset]
                                           : mf.size;
    size_t n_sample_data = (n_sample_lines > data_row_offset)
                               ? (n_sample_lines - data_row_offset)
                               : 0u;

    for (size_t c = 0; c < n_cols; c++) {
        if (opts.schema_names && c < opts.n_schema_cols &&
            opts.schema_names[c]) {
            size_t nl = strlen(opts.schema_names[c]);
            col_names[c] = (char *)malloc(nl + 1u);
            memcpy(col_names[c], opts.schema_names[c], nl + 1u);
        } else if (!opts.no_header && c < n_cols) {
            size_t fl = probe[c].len;
            col_names[c] = (char *)malloc(fl + 1u);
            memcpy(col_names[c], probe[c].ptr, fl);
            col_names[c][fl] = '\0';
        } else {
            char buf[32];
            snprintf(buf, sizeof(buf), "V%zu", c + 1u);
            col_names[c] = (char *)malloc(strlen(buf) + 1u);
            strcpy(col_names[c], buf);
        }
    }

    /* Infer column types on sampled prefix rows */
    if (opts.schema_types && opts.n_schema_cols == n_cols) {
        memcpy(col_types, opts.schema_types, n_cols * sizeof(CrDType));
    } else {
        bool *can_i64 = (bool *)malloc(n_cols * sizeof(bool));
        bool *can_f64 = (bool *)malloc(n_cols * sizeof(bool));
        bool *can_bool = (bool *)malloc(n_cols * sizeof(bool));
        bool *saw_val = (bool *)calloc(n_cols, sizeof(bool));
        for (size_t c = 0; c < n_cols; c++) {
            can_i64[c] = true;
            can_f64[c] = true;
            can_bool[c] = true;
        }
        size_t lim =
            n_sample_data < opts.sample_rows ? n_sample_data : opts.sample_rows;
        for (size_t r = 0; r < lim; r++) {
            size_t idx = data_row_offset + r;
            size_t s = sample_starts[idx];
            size_t e = sample_starts[idx + 1u];
            size_t nf =
                parse_csv_row(mf.data + s, e - s, opts, probe, n_cols);
            for (size_t c = 0; c < nf; c++) {
                if (is_na_field(probe[c].ptr, probe[c].len, opts.na_string)) {
                    continue;
                }
                saw_val[c] = true;
                int64_t iv;
                double dv;
                uint8_t bv;
                if (can_i64[c] && !try_parse_i64(probe[c].ptr, probe[c].len, &iv)) {
                    can_i64[c] = false;
                }
                if (can_f64[c] && !try_parse_f64(probe[c].ptr, probe[c].len, &dv)) {
                    can_f64[c] = false;
                }
                if (can_bool[c] &&
                    !try_parse_bool(probe[c].ptr, probe[c].len, &bv)) {
                    can_bool[c] = false;
                }
            }
        }
        for (size_t c = 0; c < n_cols; c++) {
            if (!saw_val[c]) col_types[c] = CR_TYPE_STR;
            else if (can_bool[c]) col_types[c] = CR_TYPE_BOOL;
            else if (can_i64[c]) col_types[c] = CR_TYPE_I64;
            else if (can_f64[c]) col_types[c] = CR_TYPE_F64;
            else col_types[c] = CR_TYPE_STR;
        }
        free(can_i64);
        free(can_f64);
        free(can_bool);
        free(saw_val);
    }
    free(probe);
    free(sample_starts);

    /* Parallel byte-chunk newline counting (no 40 MB row_starts array!) */
    CrThreadPool *pool = cr_pool_global();
    size_t n_threads = cr_pool_num_threads(pool);
    if (n_threads == 0) n_threads = 1u;
    size_t data_bytes = (mf.size > data_start_off) ? (mf.size - data_start_off)
                                                   : 0u;
    size_t n_chunks = 0;
    CsvChunkInfo *chunks = NULL;
    size_t n_data_rows = 0;

    if (data_bytes > 0) {
        n_chunks = (data_bytes >= 262144u) ? (n_threads * 4u) : 1u;
        chunks = (CsvChunkInfo *)calloc(n_chunks, sizeof(CsvChunkInfo));
        if (!chunks) {
            for (size_t c = 0; c < n_cols; c++) free(col_names[c]);
            free(col_names);
            free(col_types);
            unmap_file(&mf);
            cr_error_set(err, CR_ERR_OOM, "Out of memory");
            return NULL;
        }
        for (size_t c = 0; c < n_chunks; c++) {
            chunks[c].byte_start = data_start_off + (c * data_bytes) / n_chunks;
            chunks[c].byte_end =
                data_start_off + ((c + 1u) * data_bytes) / n_chunks;
        }
        CsvCountTask ctask = {.buf = mf.data,
                              .scan_limit = mf.size > 0 ? (mf.size - 1u) : 0u,
                              .quote = opts.quote,
                              .no_quote = opts.no_quote,
                              .use_avx2 = cr_cpu_features().avx2,
                              .chunks = chunks};
        cr_pool_parallel_for(pool, n_chunks, 1u, csv_count_worker, &ctask);

        uint8_t cur_q = 0u;
        size_t row_off = 0u;
        for (size_t c = 0; c < n_chunks; c++) {
            CsvChunkInfo *ci = &chunks[c];
            size_t cnt_after = ci->cnt[cur_q];
            if (c == 0u) {
                ci->start_row = 0u;
                ci->first_row_off = data_start_off;
                ci->n_rows = 1u + cnt_after;
            } else {
                ci->start_row = row_off;
                ci->first_row_off = ci->first[cur_q];
                ci->n_rows = cnt_after;
            }
            row_off += ci->n_rows;
            cur_q = cur_q ? (ci->end_p0 ^ 1u) : ci->end_p0;
        }
        n_data_rows = row_off;
    }

    CrTable *tbl = cr_table_create(n_cols);
    if (!tbl) {
        free(chunks);
        for (size_t c = 0; c < n_cols; c++) free(col_names[c]);
        free(col_names);
        free(col_types);
        unmap_file(&mf);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }

    for (size_t c = 0; c < n_cols; c++) {
        CrColumn col;
        CrStatus cst =
            (n_data_rows > 0)
                ? cr_column_init_uninit(&col, col_names[c], col_types[c],
                                        n_data_rows)
                : cr_column_init(&col, col_names[c], col_types[c], 0u);
        if (cst != CR_OK) {
            for (size_t j = c; j < n_cols; j++) free(col_names[j]);
            free(col_names);
            free(col_types);
            free(chunks);
            cr_table_release(tbl);
            unmap_file(&mf);
            cr_error_set(err, CR_ERR_OOM, "Out of memory");
            return NULL;
        }
        col.len = n_data_rows;
        col.storage->len = n_data_rows;
        cr_table_add_column_move(tbl, &col);
        free(col_names[c]);
    }
    free(col_names);
    free(col_types);

    if (n_data_rows > 0 && n_chunks > 0) {
        size_t nc = tbl->n_cols ? tbl->n_cols : 1u;
        CrArena *worker_col_arenas =
            (CrArena *)calloc(n_threads * nc, sizeof(CrArena));
        CsvNullVec *worker_nulls =
            (CsvNullVec *)calloc(n_threads * nc, sizeof(CsvNullVec));
        for (size_t i = 0; i < n_threads * nc; i++) {
            cr_arena_init(&worker_col_arenas[i], 65536u);
        }

        CsvParseTask task = {.buf = mf.data,
                             .file_size = mf.size,
                             .chunks = chunks,
                             .opts = opts,
                             .tbl = tbl,
                             .worker_col_arenas = worker_col_arenas,
                             .worker_nulls = worker_nulls};

        cr_pool_parallel_for(pool, n_chunks, 1u, csv_parse_chunk_worker, &task);

        /* Splice worker string arenas & apply validity bits only for columns with nulls */
        for (size_t c = 0; c < tbl->n_cols; c++) {
            CrColumn *col = &tbl->cols[c];
            size_t total_nulls = 0;
            for (size_t w = 0; w < n_threads; w++) {
                total_nulls += worker_nulls[w * nc + c].len;
                if (col->storage) {
                    cr_arena_splice(&col->storage->str_arena,
                                    &worker_col_arenas[w * nc + c]);
                } else {
                    cr_arena_destroy(&worker_col_arenas[w * nc + c]);
                }
            }
            if (total_nulls > 0 && cr_column_ensure_validity(col) == CR_OK) {
                size_t esz = cr_dtype_size(col->dtype);
                for (size_t w = 0; w < n_threads; w++) {
                    const CsvNullVec *nv = &worker_nulls[w * nc + c];
                    for (size_t i = 0; i < nv->len; i++) {
                        uint32_t nr = nv->rows[i];
                        memset((uint8_t *)col->data + (size_t)nr * esz, 0, esz);
                        cr_column_set_null(col, nr, true);
                    }
                }
            }
            for (size_t w = 0; w < n_threads; w++) {
                free(worker_nulls[w * nc + c].rows);
            }
        }
        free(worker_nulls);
        free(worker_col_arenas);
    }

    free(chunks);
    unmap_file(&mf);
    return tbl;
}

static void write_quoted_str(FILE *f, const char *s, size_t len, CrCsvOpts o) {
    bool need_q = false;
    if (!o.no_quote) {
        for (size_t i = 0; i < len; i++) {
            if (s[i] == o.sep || s[i] == o.quote || s[i] == '\n' ||
                s[i] == '\r') {
                need_q = true;
                break;
            }
        }
    }
    if (!need_q) {
        fwrite(s, 1u, len, f);
        return;
    }
    fputc(o.quote, f);
    for (size_t i = 0; i < len; i++) {
        if (s[i] == o.quote) fputc(o.escape, f);
        fputc(s[i], f);
    }
    fputc(o.quote, f);
}

CrStatus cr_io_write_csv(const CrTable *tbl, const char *path, CrCsvOpts opts,
                         CrError *err) {
    if (!tbl || !path) {
        cr_error_set(err, CR_ERR_INVALID_ARG, "Invalid CSV write arguments");
        return CR_ERR_INVALID_ARG;
    }
    normalize_csv_opts(&opts);

    FILE *f = fopen(path, "wb");
    if (!f) {
        cr_error_set(err, CR_ERR_IO, "Failed to open '%s' for writing: %s",
                     path, strerror(errno));
        return CR_ERR_IO;
    }
    setvbuf(f, NULL, _IOFBF, 1u << 20);

    if (!opts.no_header) {
        for (size_t c = 0; c < tbl->n_cols; c++) {
            if (c > 0) fputc(opts.sep, f);
            write_quoted_str(f, tbl->cols[c].name, strlen(tbl->cols[c].name),
                             opts);
        }
        fputc('\n', f);
    }

    for (size_t r = 0; r < tbl->n_rows; r++) {
        for (size_t c = 0; c < tbl->n_cols; c++) {
            if (c > 0) fputc(opts.sep, f);
            const CrColumn *col = &tbl->cols[c];
            if (!cr_column_is_valid(col, r)) {
                fputs(opts.na_string, f);
                continue;
            }
            switch (col->dtype) {
                case CR_TYPE_I64:
                case CR_TYPE_TIMESTAMP_US:
                    fprintf(f, "%lld",
                            (long long)((const int64_t *)col->data)[r]);
                    break;
                case CR_TYPE_I32:
                case CR_TYPE_DATE32:
                    fprintf(f, "%d", ((const int32_t *)col->data)[r]);
                    break;
                case CR_TYPE_F64:
                    fprintf(f, "%.15g", ((const double *)col->data)[r]);
                    break;
                case CR_TYPE_BOOL:
                    fputs(((const uint8_t *)col->data)[r] ? "TRUE" : "FALSE", f);
                    break;
                case CR_TYPE_STR:
                case CR_TYPE_DICT: {
                    CrStringView sv = cr_column_get_sv(col, r);
                    write_quoted_str(f, cr_sv_ptr(&sv), sv.len, opts);
                    break;
                }
            }
        }
        fputc('\n', f);
    }

    if (fclose(f) != 0) {
        cr_error_set(err, CR_ERR_IO, "Failed closing '%s': %s", path,
                     strerror(errno));
        return CR_ERR_IO;
    }
    return CR_OK;
}
