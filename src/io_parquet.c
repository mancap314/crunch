#define _POSIX_C_SOURCE 200809L
#include "plan_internal.h"
#include "crunch/io.h"
#include "crunch/expr.h"
#include "crunch/thread_pool.h"

#include <errno.h>
#include <pthread.h>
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
#include <zlib.h>
#include <zstd.h>

/* ---- Parquet Specification Constants ---- */

typedef enum PqType {
    PQ_BOOLEAN = 0,
    PQ_INT32 = 1,
    PQ_INT64 = 2,
    PQ_INT96 = 3,
    PQ_FLOAT = 4,
    PQ_DOUBLE = 5,
    PQ_BYTE_ARRAY = 6,
    PQ_FIXED_LEN_BYTE_ARRAY = 7
} PqType;

typedef enum PqEncoding {
    PQ_ENC_PLAIN = 0,
    PQ_ENC_PLAIN_DICTIONARY = 2,
    PQ_ENC_RLE = 3,
    PQ_ENC_BIT_PACKED = 4,
    PQ_ENC_RLE_DICTIONARY = 8
} PqEncoding;

typedef enum PqCodec {
    PQ_CODEC_UNCOMPRESSED = 0,
    PQ_CODEC_SNAPPY = 1,
    PQ_CODEC_GZIP = 2,
    PQ_CODEC_ZSTD = 6
} PqCodec;

typedef enum PqPageType {
    PQ_PAGE_DATA = 0,
    PQ_PAGE_INDEX = 1,
    PQ_PAGE_DICTIONARY = 2,
    PQ_PAGE_DATA_V2 = 3
} PqPageType;

/* ---- Thrift TCompactProtocol Reader & Writer ---- */

enum {
    TC_STOP = 0,
    TC_TRUE = 1,
    TC_FALSE = 2,
    TC_BYTE = 3,
    TC_I16 = 4,
    TC_I32 = 5,
    TC_I64 = 6,
    TC_DOUBLE = 7,
    TC_BINARY = 8,
    TC_LIST = 9,
    TC_SET = 10,
    TC_MAP = 11,
    TC_STRUCT = 12
};

typedef struct TWriter {
    uint8_t *buf;
    size_t len;
    size_t cap;
    int16_t last_field[16];
    int depth;
} TWriter;

static bool tw_ensure(TWriter *w, size_t extra) {
    if (w->len + extra <= w->cap) return true;
    size_t nc = w->cap ? w->cap * 2u : 4096u;
    while (nc < w->len + extra) nc *= 2u;
    uint8_t *nb = (uint8_t *)realloc(w->buf, nc);
    if (!nb) return false;
    w->buf = nb;
    w->cap = nc;
    return true;
}

static bool tw_bytes(TWriter *w, const void *p, size_t n) {
    if (!tw_ensure(w, n)) return false;
    if (n) memcpy(w->buf + w->len, p, n);
    w->len += n;
    return true;
}

static bool tw_u8(TWriter *w, uint8_t v) { return tw_bytes(w, &v, 1u); }

static bool tw_uvarint(TWriter *w, uint64_t v) {
    uint8_t tmp[10];
    size_t n = 0;
    while (v >= 0x80u) {
        tmp[n++] = (uint8_t)((v & 0x7Fu) | 0x80u);
        v >>= 7;
    }
    tmp[n++] = (uint8_t)v;
    return tw_bytes(w, tmp, n);
}

static uint64_t zz_enc64(int64_t n) {
    return ((uint64_t)n << 1) ^ (uint64_t)(n >> 63);
}

static uint32_t zz_enc32(int32_t n) {
    return ((uint32_t)n << 1) ^ (uint32_t)(n >> 31);
}

static void tw_struct_begin(TWriter *w) {
    w->depth++;
    w->last_field[w->depth] = 0;
}

static bool tw_struct_end(TWriter *w) {
    w->depth--;
    return tw_u8(w, TC_STOP);
}

static bool tw_field_hdr(TWriter *w, int16_t field_id, uint8_t type) {
    int16_t delta = field_id - w->last_field[w->depth];
    w->last_field[w->depth] = field_id;
    if (delta > 0 && delta <= 15) {
        return tw_u8(w, (uint8_t)((delta << 4) | type));
    }
    return tw_u8(w, type) && tw_uvarint(w, zz_enc32(field_id));
}

static bool tw_field_i32(TWriter *w, int16_t fid, int32_t v) {
    return tw_field_hdr(w, fid, TC_I32) && tw_uvarint(w, zz_enc32(v));
}

static bool tw_field_i64(TWriter *w, int16_t fid, int64_t v) {
    return tw_field_hdr(w, fid, TC_I64) && tw_uvarint(w, zz_enc64(v));
}

static bool tw_field_bin(TWriter *w, int16_t fid, const void *p, size_t len) {
    return tw_field_hdr(w, fid, TC_BINARY) && tw_uvarint(w, len) &&
           tw_bytes(w, p, len);
}

static bool tw_field_str(TWriter *w, int16_t fid, const char *s) {
    return tw_field_bin(w, fid, s, strlen(s));
}

static bool tw_field_list_hdr(TWriter *w, int16_t fid, uint8_t elem_type,
                              size_t count) {
    if (!tw_field_hdr(w, fid, TC_LIST)) return false;
    if (count < 15u) {
        return tw_u8(w, (uint8_t)((count << 4) | elem_type));
    }
    return tw_u8(w, (uint8_t)(0xF0u | elem_type)) && tw_uvarint(w, count);
}

typedef struct TReader {
    const uint8_t *buf;
    size_t len;
    size_t pos;
    int16_t last_field[16];
    int depth;
} TReader;

static bool tr_u8(TReader *r, uint8_t *out) {
    if (r->pos >= r->len) return false;
    *out = r->buf[r->pos++];
    return true;
}

static bool tr_uvarint(TReader *r, uint64_t *out) {
    uint64_t res = 0;
    unsigned shift = 0;
    for (;;) {
        uint8_t b = 0;
        if (!tr_u8(r, &b) || shift >= 64u) return false;
        res |= (uint64_t)(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0) break;
        shift += 7u;
    }
    *out = res;
    return true;
}

static int64_t zz_dec64(uint64_t u) {
    return (int64_t)((u >> 1) ^ (uint64_t)(-(int64_t)(u & 1u)));
}

static int32_t zz_dec32(uint64_t u) {
    return (int32_t)zz_dec64(u);
}

static void tr_struct_begin(TReader *r) {
    r->depth++;
    r->last_field[r->depth] = 0;
}

static void tr_struct_end(TReader *r) {
    if (r->depth > 0) r->depth--;
}

static bool tr_next_field(TReader *r, int16_t *fid, uint8_t *type) {
    uint8_t b = 0;
    if (!tr_u8(r, &b)) return false;
    if (b == TC_STOP) {
        *type = TC_STOP;
        *fid = 0;
        return true;
    }
    uint8_t delta = b >> 4;
    *type = b & 0x0Fu;
    if (delta == 0) {
        uint64_t u = 0;
        if (!tr_uvarint(r, &u)) return false;
        *fid = (int16_t)zz_dec32(u);
    } else {
        *fid = (int16_t)(r->last_field[r->depth] + delta);
    }
    r->last_field[r->depth] = *fid;
    return true;
}

static bool tr_list_hdr(TReader *r, uint8_t *elem_type, size_t *count) {
    uint8_t b = 0;
    if (!tr_u8(r, &b)) return false;
    *elem_type = b & 0x0Fu;
    uint8_t sz = b >> 4;
    if (sz < 15u) {
        *count = sz;
        return true;
    }
    uint64_t u = 0;
    if (!tr_uvarint(r, &u)) return false;
    *count = (size_t)u;
    return true;
}

static bool tr_skip(TReader *r, uint8_t type) {
    uint64_t u = 0;
    switch (type) {
        case TC_TRUE:
        case TC_FALSE:
            return true;
        case TC_BYTE:
            r->pos += 1u;
            return r->pos <= r->len;
        case TC_I16:
        case TC_I32:
        case TC_I64:
            return tr_uvarint(r, &u);
        case TC_DOUBLE:
            r->pos += 8u;
            return r->pos <= r->len;
        case TC_BINARY:
            if (!tr_uvarint(r, &u) || r->pos + u > r->len) return false;
            r->pos += (size_t)u;
            return true;
        case TC_LIST:
        case TC_SET: {
            uint8_t et = 0;
            size_t cnt = 0;
            if (!tr_list_hdr(r, &et, &cnt)) return false;
            for (size_t i = 0; i < cnt; i++) {
                if (!tr_skip(r, et)) return false;
            }
            return true;
        }
        case TC_MAP: {
            uint64_t cnt = 0;
            if (!tr_uvarint(r, &cnt)) return false;
            if (cnt == 0) return true;
            uint8_t kv = 0;
            if (!tr_u8(r, &kv)) return false;
            uint8_t kt = kv >> 4, vt = kv & 0x0Fu;
            for (uint64_t i = 0; i < cnt; i++) {
                if (!tr_skip(r, kt) || !tr_skip(r, vt)) return false;
            }
            return true;
        }
        case TC_STRUCT: {
            tr_struct_begin(r);
            for (;;) {
                int16_t fid = 0;
                uint8_t ft = 0;
                if (!tr_next_field(r, &fid, &ft)) return false;
                if (ft == TC_STOP) break;
                if (!tr_skip(r, ft)) return false;
            }
            tr_struct_end(r);
            return true;
        }
        default:
            return false;
    }
}

/* ---- Compression Helpers (ZSTD & GZIP) ---- */

static bool compress_buf(PqCodec codec, const uint8_t *src, size_t src_len,
                         uint8_t **dst, size_t *dst_len) {
    if (codec == PQ_CODEC_UNCOMPRESSED) {
        *dst = (uint8_t *)malloc(src_len ? src_len : 1u);
        if (!*dst) return false;
        if (src_len) memcpy(*dst, src, src_len);
        *dst_len = src_len;
        return true;
    }
    if (codec == PQ_CODEC_ZSTD) {
        size_t bound = ZSTD_compressBound(src_len);
        *dst = (uint8_t *)malloc(bound);
        if (!*dst) return false;
        size_t csz = ZSTD_compress(*dst, bound, src, src_len, 3);
        if (ZSTD_isError(csz)) {
            free(*dst);
            *dst = NULL;
            return false;
        }
        *dst_len = csz;
        return true;
    }
    if (codec == PQ_CODEC_GZIP) {
        z_stream zs;
        memset(&zs, 0, sizeof(zs));
        if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8,
                         Z_DEFAULT_STRATEGY) != Z_OK) {
            return false;
        }
        size_t bound = deflateBound(&zs, (uLong)src_len) + 32u;
        *dst = (uint8_t *)malloc(bound);
        if (!*dst) {
            deflateEnd(&zs);
            return false;
        }
        zs.next_in = (Bytef *)(uintptr_t)src;
        zs.avail_in = (uInt)src_len;
        zs.next_out = *dst;
        zs.avail_out = (uInt)bound;
        int ret = deflate(&zs, Z_FINISH);
        *dst_len = zs.total_out;
        deflateEnd(&zs);
        if (ret != Z_STREAM_END) {
            free(*dst);
            *dst = NULL;
            return false;
        }
        return true;
    }
    return false;
}

static bool decompress_buf(PqCodec codec, ZSTD_DCtx *zctx, const uint8_t *src,
                           size_t src_len, uint8_t *dst, size_t dst_len) {
    if (codec == PQ_CODEC_UNCOMPRESSED) {
        if (src_len < dst_len) return false;
        if (dst_len) memcpy(dst, src, dst_len);
        return true;
    }
    if (codec == PQ_CODEC_ZSTD) {
        size_t d = zctx ? ZSTD_decompressDCtx(zctx, dst, dst_len, src, src_len)
                        : ZSTD_decompress(dst, dst_len, src, src_len);
        return !ZSTD_isError(d) && d == dst_len;
    }
    if (codec == PQ_CODEC_GZIP) {
        z_stream zs;
        memset(&zs, 0, sizeof(zs));
        if (inflateInit2(&zs, 15 + 32) != Z_OK) return false;
        zs.next_in = (Bytef *)(uintptr_t)src;
        zs.avail_in = (uInt)src_len;
        zs.next_out = dst;
        zs.avail_out = (uInt)dst_len;
        int ret = inflate(&zs, Z_FINISH);
        size_t got = zs.total_out;
        inflateEnd(&zs);
        return (ret == Z_STREAM_END || ret == Z_OK) && got == dst_len;
    }
    return false;
}

/* ---- Parquet RLE/BitPacked Hybrid Encoder & Decoder (1-bit levels & dict) ---- */

static bool encode_rle_def_levels(const CrColumn *col, size_t start, size_t end,
                                  TWriter *out) {
    size_t n = end - start;
    if (n == 0) return true;
    size_t byte_cap = n + 32u;
    uint8_t *tmp = (uint8_t *)malloc(byte_cap);
    if (!tmp) return false;
    size_t pos = 0;

    if (!col->validity) {
        /* Single RLE run of 1s: header = (n << 1) | 0, value = 1 byte (1) */
        uint64_t hdr = (uint64_t)n << 1;
        while (hdr >= 0x80u) {
            tmp[pos++] = (uint8_t)((hdr & 0x7Fu) | 0x80u);
            hdr >>= 7;
        }
        tmp[pos++] = (uint8_t)hdr;
        tmp[pos++] = 1u;
    } else {
        /* Bit-packed run of 1-bit definition levels */
        size_t n_groups = (n + 7u) / 8u;
        uint64_t hdr = ((uint64_t)n_groups << 1) | 1u;
        while (hdr >= 0x80u) {
            tmp[pos++] = (uint8_t)((hdr & 0x7Fu) | 0x80u);
            hdr >>= 7;
        }
        tmp[pos++] = (uint8_t)hdr;
        for (size_t g = 0; g < n_groups; g++) {
            uint8_t b = 0;
            for (size_t bit = 0; bit < 8u; bit++) {
                size_t r = start + g * 8u + bit;
                if (r < end && cr_column_is_valid(col, r)) {
                    b |= (uint8_t)(1u << bit);
                }
            }
            tmp[pos++] = b;
        }
    }

    uint8_t len_le[4] = {(uint8_t)(pos & 0xFFu), (uint8_t)((pos >> 8) & 0xFFu),
                         (uint8_t)((pos >> 16) & 0xFFu),
                         (uint8_t)((pos >> 24) & 0xFFu)};
    bool ok = tw_bytes(out, len_le, 4u) && tw_bytes(out, tmp, pos);
    free(tmp);
    return ok;
}

static bool decode_rle_bitpacked(const uint8_t *buf, size_t len,
                                 unsigned bit_width, size_t num_values,
                                 uint32_t *out_vals, size_t *bytes_consumed) {
    size_t pos = 0;
    size_t out_n = 0;
    uint32_t val_mask =
        (bit_width == 32u) ? 0xFFFFFFFFu : ((1u << bit_width) - 1u);
    size_t val_bytes = (bit_width + 7u) / 8u;

    while (out_n < num_values && pos < len) {
        uint64_t hdr = 0;
        unsigned shift = 0;
        while (pos < len && shift < 64u) {
            uint8_t b = buf[pos++];
            hdr |= (uint64_t)(b & 0x7Fu) << shift;
            if ((b & 0x80u) == 0) break;
            shift += 7u;
        }
        if (hdr & 1u) {
            /* Bit-packed run: (hdr >> 1) * 8 values */
            size_t n_groups = (size_t)(hdr >> 1);
            size_t total_vals = n_groups * 8u;
            size_t total_bytes = n_groups * bit_width;
            if (pos + total_bytes > len) return false;

            if (bit_width == 1u) {
                for (size_t g = 0; g < n_groups && out_n < num_values; g++) {
                    uint8_t b = buf[pos + g];
                    if (out_n + 8u <= num_values) {
                        out_vals[out_n + 0u] = b & 1u;
                        out_vals[out_n + 1u] = (b >> 1) & 1u;
                        out_vals[out_n + 2u] = (b >> 2) & 1u;
                        out_vals[out_n + 3u] = (b >> 3) & 1u;
                        out_vals[out_n + 4u] = (b >> 4) & 1u;
                        out_vals[out_n + 5u] = (b >> 5) & 1u;
                        out_vals[out_n + 6u] = (b >> 6) & 1u;
                        out_vals[out_n + 7u] = (b >> 7) & 1u;
                        out_n += 8u;
                    } else {
                        for (unsigned bit = 0; bit < 8u && out_n < num_values;
                             bit++) {
                            out_vals[out_n++] = (b >> bit) & 1u;
                        }
                    }
                }
            } else if (bit_width == 2u) {
                size_t g = 0;
                for (; g < n_groups && out_n + 8u <= num_values; g++) {
                    uint16_t w;
                    memcpy(&w, buf + pos + g * 2u, 2u);
                    out_vals[out_n + 0u] = (uint32_t)(w & 3u);
                    out_vals[out_n + 1u] = (uint32_t)((w >> 2) & 3u);
                    out_vals[out_n + 2u] = (uint32_t)((w >> 4) & 3u);
                    out_vals[out_n + 3u] = (uint32_t)((w >> 6) & 3u);
                    out_vals[out_n + 4u] = (uint32_t)((w >> 8) & 3u);
                    out_vals[out_n + 5u] = (uint32_t)((w >> 10) & 3u);
                    out_vals[out_n + 6u] = (uint32_t)((w >> 12) & 3u);
                    out_vals[out_n + 7u] = (uint32_t)((w >> 14) & 3u);
                    out_n += 8u;
                }
                if (g < n_groups && out_n < num_values) {
                    uint16_t w;
                    memcpy(&w, buf + pos + g * 2u, 2u);
                    for (unsigned i = 0; i < 8u && out_n < num_values; i++) {
                        out_vals[out_n++] = (uint32_t)((w >> (i * 2u)) & 3u);
                    }
                }
            } else if (bit_width == 3u) {
                size_t g = 0;
                for (; g < n_groups && out_n + 8u <= num_values; g++) {
                    const uint8_t *p = buf + pos + g * 3u;
                    uint32_t w = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                                 ((uint32_t)p[2] << 16);
                    out_vals[out_n + 0u] = w & 7u;
                    out_vals[out_n + 1u] = (w >> 3) & 7u;
                    out_vals[out_n + 2u] = (w >> 6) & 7u;
                    out_vals[out_n + 3u] = (w >> 9) & 7u;
                    out_vals[out_n + 4u] = (w >> 12) & 7u;
                    out_vals[out_n + 5u] = (w >> 15) & 7u;
                    out_vals[out_n + 6u] = (w >> 18) & 7u;
                    out_vals[out_n + 7u] = (w >> 21) & 7u;
                    out_n += 8u;
                }
                if (g < n_groups && out_n < num_values) {
                    const uint8_t *p = buf + pos + g * 3u;
                    uint32_t w = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                                 ((uint32_t)p[2] << 16);
                    for (unsigned i = 0; i < 8u && out_n < num_values; i++) {
                        out_vals[out_n++] = (w >> (i * 3u)) & 7u;
                    }
                }
            } else if (bit_width == 4u) {
                size_t g = 0;
                for (; g < n_groups && out_n + 8u <= num_values; g++) {
                    uint32_t w;
                    memcpy(&w, buf + pos + g * 4u, 4u);
                    out_vals[out_n + 0u] = w & 15u;
                    out_vals[out_n + 1u] = (w >> 4) & 15u;
                    out_vals[out_n + 2u] = (w >> 8) & 15u;
                    out_vals[out_n + 3u] = (w >> 12) & 15u;
                    out_vals[out_n + 4u] = (w >> 16) & 15u;
                    out_vals[out_n + 5u] = (w >> 20) & 15u;
                    out_vals[out_n + 6u] = (w >> 24) & 15u;
                    out_vals[out_n + 7u] = (w >> 28) & 15u;
                    out_n += 8u;
                }
                if (g < n_groups && out_n < num_values) {
                    uint32_t w;
                    memcpy(&w, buf + pos + g * 4u, 4u);
                    for (unsigned i = 0; i < 8u && out_n < num_values; i++) {
                        out_vals[out_n++] = (w >> (i * 4u)) & 15u;
                    }
                }
            } else if (bit_width == 8u) {
                size_t rem = num_values - out_n;
                size_t take = total_vals < rem ? total_vals : rem;
                const uint8_t *p = buf + pos;
                for (size_t i = 0; i < take; i++) out_vals[out_n++] = p[i];
            } else if (bit_width == 10u) {
                size_t g = 0;
                for (; g < n_groups && out_n + 8u <= num_values; g++) {
                    const uint8_t *p = buf + pos + g * 10u;
                    uint64_t lo;
                    uint16_t hi;
                    memcpy(&lo, p, 8u);
                    memcpy(&hi, p + 8u, 2u);
                    out_vals[out_n + 0u] = (uint32_t)(lo & 0x3FFu);
                    out_vals[out_n + 1u] = (uint32_t)((lo >> 10) & 0x3FFu);
                    out_vals[out_n + 2u] = (uint32_t)((lo >> 20) & 0x3FFu);
                    out_vals[out_n + 3u] = (uint32_t)((lo >> 30) & 0x3FFu);
                    out_vals[out_n + 4u] = (uint32_t)((lo >> 40) & 0x3FFu);
                    out_vals[out_n + 5u] = (uint32_t)((lo >> 50) & 0x3FFu);
                    out_vals[out_n + 6u] =
                        (uint32_t)((lo >> 60) | (((uint64_t)hi & 0x3Fu) << 4));
                    out_vals[out_n + 7u] = (uint32_t)((hi >> 6) & 0x3FFu);
                    out_n += 8u;
                }
                if (g < n_groups && out_n < num_values) {
                    const uint8_t *p = buf + pos + g * 10u;
                    uint64_t bitbuf = 0;
                    unsigned bits_in = 0;
                    size_t bp = 0;
                    for (size_t i = 0; i < 8u && out_n < num_values; i++) {
                        while (bits_in < 10u && bp < 10u) {
                            bitbuf |= ((uint64_t)p[bp++]) << bits_in;
                            bits_in += 8u;
                        }
                        out_vals[out_n++] = (uint32_t)(bitbuf & 0x3FFu);
                        bitbuf >>= 10u;
                        bits_in -= 10u;
                    }
                }
            } else if (bit_width == 16u) {
                size_t rem = num_values - out_n;
                size_t take = total_vals < rem ? total_vals : rem;
                const uint8_t *p = buf + pos;
                for (size_t i = 0; i < take; i++) {
                    uint16_t v;
                    memcpy(&v, p + i * 2u, 2u);
                    out_vals[out_n++] = v;
                }
            } else {
                uint64_t bitbuf = 0;
                unsigned bits_in = 0;
                size_t bp = 0;
                for (size_t i = 0; i < total_vals && out_n < num_values; i++) {
                    while (bits_in < bit_width && bp < total_bytes) {
                        bitbuf |= ((uint64_t)buf[pos + bp++]) << bits_in;
                        bits_in += 8u;
                    }
                    out_vals[out_n++] = (uint32_t)(bitbuf & val_mask);
                    bitbuf >>= bit_width;
                    bits_in -= bit_width;
                }
            }
            pos += total_bytes;
        } else {
            /* RLE run */
            size_t run_len = (size_t)(hdr >> 1);
            if (pos + val_bytes > len) return false;
            uint32_t val = 0;
            for (size_t b = 0; b < val_bytes; b++) {
                val |= ((uint32_t)buf[pos++]) << (b * 8u);
            }
            val &= val_mask;
            for (size_t i = 0; i < run_len && out_n < num_values; i++) {
                out_vals[out_n++] = val;
            }
        }
    }
    if (bytes_consumed) *bytes_consumed = pos;
    return out_n == num_values;
}

/* ---- Parquet Writing ---- */

static PqType cr_to_pq_type(CrDType dt) {
    switch (dt) {
        case CR_TYPE_BOOL:
            return PQ_BOOLEAN;
        case CR_TYPE_I32:
        case CR_TYPE_DATE32:
            return PQ_INT32;
        case CR_TYPE_I64:
        case CR_TYPE_TIMESTAMP_US:
            return PQ_INT64;
        case CR_TYPE_F64:
            return PQ_DOUBLE;
        case CR_TYPE_STR:
        case CR_TYPE_DICT:
            return PQ_BYTE_ARRAY;
    }
    return PQ_BYTE_ARRAY;
}

static PqCodec opts_to_pq_codec(CrParquetCompression c) {
    switch (c) {
        case CR_PARQUET_UNCOMPRESSED:
            return PQ_CODEC_UNCOMPRESSED;
        case CR_PARQUET_GZIP:
            return PQ_CODEC_GZIP;
        default:
            return PQ_CODEC_ZSTD;
    }
}

typedef struct EncodedChunk {
    uint8_t *bytes; /* PageHeader + compressed page payload */
    size_t len;
    size_t uncomp_size;
    size_t comp_size;
    size_t num_values;
    int64_t null_count;
    uint8_t min_bytes[8];
    uint8_t max_bytes[8];
    bool has_minmax;
} EncodedChunk;

static bool encode_column_chunk(const CrColumn *col, size_t start, size_t end,
                                PqCodec codec, EncodedChunk *out) {
    memset(out, 0, sizeof(*out));
    size_t n = end - start;
    out->num_values = n;

    TWriter raw = {0};
    if (!encode_rle_def_levels(col, start, end, &raw)) {
        free(raw.buf);
        return false;
    }

    int64_t imin = INT64_MAX, imax = INT64_MIN;
    int32_t i32min = INT32_MAX, i32max = INT32_MIN;
    double dmin = 0.0, dmax = 0.0;
    bool first_valid = true;

    if (col->dtype == CR_TYPE_BOOL) {
        uint8_t cur_byte = 0;
        unsigned bit = 0;
        for (size_t r = start; r < end; r++) {
            if (!cr_column_is_valid(col, r)) {
                out->null_count++;
                continue;
            }
            if (((const uint8_t *)col->data)[r]) {
                cur_byte |= (uint8_t)(1u << bit);
            }
            bit++;
            if (bit == 8u) {
                tw_u8(&raw, cur_byte);
                cur_byte = 0;
                bit = 0;
            }
        }
        if (bit > 0) tw_u8(&raw, cur_byte);
    } else if (col->dtype == CR_TYPE_I32 || col->dtype == CR_TYPE_DATE32) {
        const int32_t *vals = (const int32_t *)col->data;
        for (size_t r = start; r < end; r++) {
            if (!cr_column_is_valid(col, r)) {
                out->null_count++;
                continue;
            }
            int32_t v = vals[r];
            if (first_valid || v < i32min) i32min = v;
            if (first_valid || v > i32max) i32max = v;
            first_valid = false;
            tw_bytes(&raw, &v, 4u);
        }
        if (!first_valid) {
            memcpy(out->min_bytes, &i32min, 4u);
            memcpy(out->max_bytes, &i32max, 4u);
            out->has_minmax = true;
        }
    } else if (col->dtype == CR_TYPE_I64 ||
               col->dtype == CR_TYPE_TIMESTAMP_US) {
        const int64_t *vals = (const int64_t *)col->data;
        for (size_t r = start; r < end; r++) {
            if (!cr_column_is_valid(col, r)) {
                out->null_count++;
                continue;
            }
            int64_t v = vals[r];
            if (first_valid || v < imin) imin = v;
            if (first_valid || v > imax) imax = v;
            first_valid = false;
            tw_bytes(&raw, &v, 8u);
        }
        if (!first_valid) {
            memcpy(out->min_bytes, &imin, 8u);
            memcpy(out->max_bytes, &imax, 8u);
            out->has_minmax = true;
        }
    } else if (col->dtype == CR_TYPE_F64) {
        const double *vals = (const double *)col->data;
        for (size_t r = start; r < end; r++) {
            if (!cr_column_is_valid(col, r)) {
                out->null_count++;
                continue;
            }
            double v = vals[r];
            if (first_valid || v < dmin) dmin = v;
            if (first_valid || v > dmax) dmax = v;
            first_valid = false;
            tw_bytes(&raw, &v, 8u);
        }
        if (!first_valid) {
            memcpy(out->min_bytes, &dmin, 8u);
            memcpy(out->max_bytes, &dmax, 8u);
            out->has_minmax = true;
        }
    } else {
        for (size_t r = start; r < end; r++) {
            if (!cr_column_is_valid(col, r)) {
                out->null_count++;
                continue;
            }
            CrStringView sv = cr_column_get_sv(col, r);
            uint32_t sl = sv.len;
            tw_bytes(&raw, &sl, 4u);
            tw_bytes(&raw, cr_sv_ptr(&sv), sl);
        }
    }

    uint8_t *comp = NULL;
    size_t comp_len = 0;
    if (!compress_buf(codec, raw.buf, raw.len, &comp, &comp_len)) {
        free(raw.buf);
        return false;
    }
    out->uncomp_size = raw.len;
    out->comp_size = comp_len;
    free(raw.buf);

    /* Write Thrift PageHeader */
    TWriter ph = {0};
    tw_struct_begin(&ph);
    tw_field_i32(&ph, 1, PQ_PAGE_DATA);
    tw_field_i32(&ph, 2, (int32_t)out->uncomp_size);
    tw_field_i32(&ph, 3, (int32_t)out->comp_size);
    tw_field_hdr(&ph, 5, TC_STRUCT);
    tw_struct_begin(&ph);
    tw_field_i32(&ph, 1, (int32_t)n);
    tw_field_i32(&ph, 2, PQ_ENC_PLAIN);
    tw_field_i32(&ph, 3, PQ_ENC_RLE);
    tw_field_i32(&ph, 4, PQ_ENC_RLE);
    tw_struct_end(&ph);
    tw_struct_end(&ph);

    out->bytes = (uint8_t *)malloc(ph.len + comp_len);
    if (!out->bytes) {
        free(ph.buf);
        free(comp);
        return false;
    }
    memcpy(out->bytes, ph.buf, ph.len);
    memcpy(out->bytes + ph.len, comp, comp_len);
    out->len = ph.len + comp_len;

    free(ph.buf);
    free(comp);
    return true;
}

typedef struct WriteRgTask {
    const CrTable *tbl;
    size_t start_row;
    size_t end_row;
    PqCodec codec;
    EncodedChunk *chunks;
    bool ok;
} WriteRgTask;

static void write_col_chunk_worker(size_t start_c, size_t end_c,
                                   size_t worker_id, void *ctx) {
    (void)worker_id;
    WriteRgTask *t = (WriteRgTask *)ctx;
    for (size_t c = start_c; c < end_c; c++) {
        if (!encode_column_chunk(&t->tbl->cols[c], t->start_row, t->end_row,
                                 t->codec, &t->chunks[c])) {
            t->ok = false;
        }
    }
}

CrStatus cr_io_write_parquet(const CrTable *tbl, const char *path,
                             CrParquetWriteOpts opts, CrError *err) {
    if (!tbl || !path) {
        cr_error_set(err, CR_ERR_INVALID_ARG, "Invalid Parquet write args");
        return CR_ERR_INVALID_ARG;
    }
    size_t rg_size = opts.row_group_size ? opts.row_group_size : 65536u;
    PqCodec codec = opts_to_pq_codec(opts.compression);

    FILE *f = fopen(path, "wb");
    if (!f) {
        cr_error_set(err, CR_ERR_IO, "Failed opening '%s': %s", path,
                     strerror(errno));
        return CR_ERR_IO;
    }
    fwrite("PAR1", 1u, 4u, f);

    size_t n_rg = (tbl->n_rows == 0) ? 0u : ((tbl->n_rows + rg_size - 1u) / rg_size);
    EncodedChunk *all_chunks = NULL;
    int64_t *chunk_offsets = NULL;
    if (n_rg > 0 && tbl->n_cols > 0) {
        all_chunks = (EncodedChunk *)calloc(n_rg * tbl->n_cols,
                                            sizeof(EncodedChunk));
        chunk_offsets = (int64_t *)calloc(n_rg * tbl->n_cols, sizeof(int64_t));
        if (!all_chunks || !chunk_offsets) {
            free(all_chunks);
            free(chunk_offsets);
            fclose(f);
            cr_error_set(err, CR_ERR_OOM, "Out of memory");
            return CR_ERR_OOM;
        }
    }

    size_t file_pos = 4u;
    for (size_t rg = 0; rg < n_rg; rg++) {
        size_t rs = rg * rg_size;
        size_t re = rs + rg_size;
        if (re > tbl->n_rows) re = tbl->n_rows;
        WriteRgTask wtask = {.tbl = tbl,
                             .start_row = rs,
                             .end_row = re,
                             .codec = codec,
                             .chunks = &all_chunks[rg * tbl->n_cols],
                             .ok = true};
        cr_pool_parallel_for(cr_pool_global(), tbl->n_cols, 1u,
                             write_col_chunk_worker, &wtask);
        if (!wtask.ok) {
            for (size_t i = 0; i < n_rg * tbl->n_cols; i++)
                free(all_chunks[i].bytes);
            free(all_chunks);
            free(chunk_offsets);
            fclose(f);
            cr_error_set(err, CR_ERR_IO, "Parquet encoding failed");
            return CR_ERR_IO;
        }
        for (size_t c = 0; c < tbl->n_cols; c++) {
            EncodedChunk *ec = &all_chunks[rg * tbl->n_cols + c];
            chunk_offsets[rg * tbl->n_cols + c] = (int64_t)file_pos;
            fwrite(ec->bytes, 1u, ec->len, f);
            file_pos += ec->len;
            free(ec->bytes);
            ec->bytes = NULL;
        }
    }

    /* Serialize FileMetaData */
    TWriter md = {0};
    tw_struct_begin(&md);
    tw_field_i32(&md, 1, 1); /* version = 1 */

    /* 2: schema (root + n_cols leaves) */
    tw_field_list_hdr(&md, 2, TC_STRUCT, 1u + tbl->n_cols);
    tw_struct_begin(&md);
    tw_field_str(&md, 4, "schema");
    tw_field_i32(&md, 5, (int32_t)tbl->n_cols);
    tw_struct_end(&md);

    for (size_t c = 0; c < tbl->n_cols; c++) {
        tw_struct_begin(&md);
        tw_field_i32(&md, 1, (int32_t)cr_to_pq_type(tbl->cols[c].dtype));
        tw_field_i32(&md, 3, 1); /* OPTIONAL */
        tw_field_str(&md, 4, tbl->cols[c].name);
        if (tbl->cols[c].dtype == CR_TYPE_STR ||
            tbl->cols[c].dtype == CR_TYPE_DICT) {
            tw_field_i32(&md, 6, 0); /* ConvertedType::UTF8 */
        }
        tw_struct_end(&md);
    }

    tw_field_i64(&md, 3, (int64_t)tbl->n_rows);

    /* 4: row_groups */
    tw_field_list_hdr(&md, 4, TC_STRUCT, n_rg);
    for (size_t rg = 0; rg < n_rg; rg++) {
        size_t rs = rg * rg_size;
        size_t re = rs + rg_size;
        if (re > tbl->n_rows) re = tbl->n_rows;
        int64_t total_uncomp = 0;
        for (size_t c = 0; c < tbl->n_cols; c++) {
            total_uncomp +=
                (int64_t)all_chunks[rg * tbl->n_cols + c].uncomp_size;
        }

        tw_struct_begin(&md);
        tw_field_list_hdr(&md, 1, TC_STRUCT, tbl->n_cols);
        for (size_t c = 0; c < tbl->n_cols; c++) {
            const EncodedChunk *ec = &all_chunks[rg * tbl->n_cols + c];
            int64_t off = chunk_offsets[rg * tbl->n_cols + c];

            tw_struct_begin(&md);
            tw_field_i64(&md, 2, off);
            tw_field_hdr(&md, 3, TC_STRUCT);
            tw_struct_begin(&md);
            tw_field_i32(&md, 1, (int32_t)cr_to_pq_type(tbl->cols[c].dtype));
            tw_field_list_hdr(&md, 2, TC_I32, 2u);
            tw_uvarint(&md, zz_enc32(PQ_ENC_PLAIN));
            tw_uvarint(&md, zz_enc32(PQ_ENC_RLE));
            tw_field_list_hdr(&md, 3, TC_BINARY, 1u);
            tw_uvarint(&md, strlen(tbl->cols[c].name));
            tw_bytes(&md, tbl->cols[c].name, strlen(tbl->cols[c].name));
            tw_field_i32(&md, 4, (int32_t)codec);
            tw_field_i64(&md, 5, (int64_t)ec->num_values);
            tw_field_i64(&md, 6, (int64_t)ec->uncomp_size);
            tw_field_i64(&md, 7, (int64_t)ec->len);
            tw_field_i64(&md, 9, off);

            /* 12: statistics */
            tw_field_hdr(&md, 12, TC_STRUCT);
            tw_struct_begin(&md);
            tw_field_i64(&md, 3, ec->null_count);
            if (ec->has_minmax) {
                size_t mlen =
                    (tbl->cols[c].dtype == CR_TYPE_I32 ||
                     tbl->cols[c].dtype == CR_TYPE_DATE32)
                        ? 4u
                        : 8u;
                tw_field_bin(&md, 5, ec->max_bytes, mlen);
                tw_field_bin(&md, 6, ec->min_bytes, mlen);
            }
            tw_struct_end(&md);

            tw_struct_end(&md); /* ColumnMetaData */
            tw_struct_end(&md); /* ColumnChunk */
        }
        tw_field_i64(&md, 2, total_uncomp);
        tw_field_i64(&md, 3, (int64_t)(re - rs));
        tw_struct_end(&md); /* RowGroup */
    }

    tw_field_str(&md, 6, "crunch 0.1.0");
    tw_struct_end(&md);

    fwrite(md.buf, 1u, md.len, f);
    uint32_t md_len_le = (uint32_t)md.len;
    uint8_t tail_len[4] = {(uint8_t)(md_len_le & 0xFFu),
                           (uint8_t)((md_len_le >> 8) & 0xFFu),
                           (uint8_t)((md_len_le >> 16) & 0xFFu),
                           (uint8_t)((md_len_le >> 24) & 0xFFu)};
    fwrite(tail_len, 1u, 4u, f);
    fwrite("PAR1", 1u, 4u, f);
    fclose(f);

    free(md.buf);
    free(all_chunks);
    free(chunk_offsets);
    return CR_OK;
}

/* ---- Parquet Reading ---- */

typedef struct PqColSchema {
    char *name;
    PqType pq_type;
    int32_t repetition;
    int32_t converted_type;
    int32_t num_children;
} PqColSchema;

typedef struct PqChunkMeta {
    PqType pq_type;
    PqCodec codec;
    int64_t num_values;
    int64_t total_comp_size;
    int64_t data_page_offset;
    bool has_dict_offset;
    int64_t dict_page_offset;
    bool has_null_count;
    int64_t null_count;
    bool has_min;
    bool has_max;
    uint8_t min_bytes[8];
    uint8_t max_bytes[8];
    size_t min_len;
    size_t max_len;
} PqChunkMeta;

typedef struct PqRowGroupMeta {
    int64_t num_rows;
    PqChunkMeta *cols;
    size_t n_cols;
} PqRowGroupMeta;

typedef struct PqFileMeta {
    int64_t num_rows;
    PqColSchema *schema;
    size_t n_schema;
    PqRowGroupMeta *row_groups;
    size_t n_row_groups;
} PqFileMeta;

static void free_pq_meta(PqFileMeta *m) {
    for (size_t i = 0; i < m->n_schema; i++) free(m->schema[i].name);
    free(m->schema);
    for (size_t rg = 0; rg < m->n_row_groups; rg++) {
        free(m->row_groups[rg].cols);
    }
    free(m->row_groups);
    memset(m, 0, sizeof(*m));
}

static bool parse_schema_elem(TReader *r, PqColSchema *out) {
    memset(out, 0, sizeof(*out));
    tr_struct_begin(r);
    for (;;) {
        int16_t fid = 0;
        uint8_t ft = 0;
        if (!tr_next_field(r, &fid, &ft)) return false;
        if (ft == TC_STOP) break;
        uint64_t u = 0;
        if (fid == 1 && ft == TC_I32) {
            if (!tr_uvarint(r, &u)) return false;
            out->pq_type = (PqType)zz_dec32(u);
        } else if (fid == 3 && ft == TC_I32) {
            if (!tr_uvarint(r, &u)) return false;
            out->repetition = zz_dec32(u);
        } else if (fid == 4 && ft == TC_BINARY) {
            if (!tr_uvarint(r, &u) || r->pos + u > r->len) return false;
            out->name = (char *)malloc((size_t)u + 1u);
            if (!out->name) return false;
            memcpy(out->name, r->buf + r->pos, (size_t)u);
            out->name[u] = '\0';
            r->pos += (size_t)u;
        } else if (fid == 5 && ft == TC_I32) {
            if (!tr_uvarint(r, &u)) return false;
            out->num_children = zz_dec32(u);
        } else if (fid == 6 && ft == TC_I32) {
            if (!tr_uvarint(r, &u)) return false;
            out->converted_type = zz_dec32(u);
        } else {
            if (!tr_skip(r, ft)) return false;
        }
    }
    tr_struct_end(r);
    return true;
}

static bool parse_col_metadata(TReader *r, PqChunkMeta *cm) {
    memset(cm, 0, sizeof(*cm));
    tr_struct_begin(r);
    for (;;) {
        int16_t fid = 0;
        uint8_t ft = 0;
        if (!tr_next_field(r, &fid, &ft)) return false;
        if (ft == TC_STOP) break;
        uint64_t u = 0;
        if (fid == 1 && ft == TC_I32) {
            if (!tr_uvarint(r, &u)) return false;
            cm->pq_type = (PqType)zz_dec32(u);
        } else if (fid == 4 && ft == TC_I32) {
            if (!tr_uvarint(r, &u)) return false;
            cm->codec = (PqCodec)zz_dec32(u);
        } else if (fid == 5 && ft == TC_I64) {
            if (!tr_uvarint(r, &u)) return false;
            cm->num_values = zz_dec64(u);
        } else if (fid == 7 && ft == TC_I64) {
            if (!tr_uvarint(r, &u)) return false;
            cm->total_comp_size = zz_dec64(u);
        } else if (fid == 9 && ft == TC_I64) {
            if (!tr_uvarint(r, &u)) return false;
            cm->data_page_offset = zz_dec64(u);
        } else if (fid == 11 && ft == TC_I64) {
            if (!tr_uvarint(r, &u)) return false;
            cm->dict_page_offset = zz_dec64(u);
            cm->has_dict_offset = true;
        } else if (fid == 12 && ft == TC_STRUCT) {
            tr_struct_begin(r);
            for (;;) {
                int16_t sfid = 0;
                uint8_t sft = 0;
                if (!tr_next_field(r, &sfid, &sft)) return false;
                if (sft == TC_STOP) break;
                if (sfid == 3 && sft == TC_I64) {
                    if (!tr_uvarint(r, &u)) return false;
                    cm->null_count = zz_dec64(u);
                    cm->has_null_count = true;
                } else if (sfid == 5 && sft == TC_BINARY) {
                    if (!tr_uvarint(r, &u) || r->pos + u > r->len) return false;
                    if (u <= 8u) {
                        memcpy(cm->max_bytes, r->buf + r->pos, (size_t)u);
                        cm->max_len = (size_t)u;
                        cm->has_max = true;
                    }
                    r->pos += (size_t)u;
                } else if (sfid == 6 && sft == TC_BINARY) {
                    if (!tr_uvarint(r, &u) || r->pos + u > r->len) return false;
                    if (u <= 8u) {
                        memcpy(cm->min_bytes, r->buf + r->pos, (size_t)u);
                        cm->min_len = (size_t)u;
                        cm->has_min = true;
                    }
                    r->pos += (size_t)u;
                } else {
                    if (!tr_skip(r, sft)) return false;
                }
            }
            tr_struct_end(r);
        } else {
            if (!tr_skip(r, ft)) return false;
        }
    }
    tr_struct_end(r);
    return true;
}

static bool parse_file_meta(const uint8_t *buf, size_t len, PqFileMeta *out) {
    memset(out, 0, sizeof(*out));
    TReader r = {.buf = buf, .len = len, .pos = 0};
    tr_struct_begin(&r);
    for (;;) {
        int16_t fid = 0;
        uint8_t ft = 0;
        if (!tr_next_field(&r, &fid, &ft)) return false;
        if (ft == TC_STOP) break;
        uint64_t u = 0;
        if (fid == 2 && ft == TC_LIST) {
            uint8_t et = 0;
            size_t cnt = 0;
            if (!tr_list_hdr(&r, &et, &cnt)) return false;
            out->schema = (PqColSchema *)calloc(cnt, sizeof(PqColSchema));
            out->n_schema = cnt;
            for (size_t i = 0; i < cnt; i++) {
                if (!parse_schema_elem(&r, &out->schema[i])) return false;
            }
        } else if (fid == 3 && ft == TC_I64) {
            if (!tr_uvarint(&r, &u)) return false;
            out->num_rows = zz_dec64(u);
        } else if (fid == 4 && ft == TC_LIST) {
            uint8_t et = 0;
            size_t cnt = 0;
            if (!tr_list_hdr(&r, &et, &cnt)) return false;
            out->row_groups = (PqRowGroupMeta *)calloc(cnt, sizeof(PqRowGroupMeta));
            out->n_row_groups = cnt;
            for (size_t rg = 0; rg < cnt; rg++) {
                tr_struct_begin(&r);
                for (;;) {
                    int16_t rfid = 0;
                    uint8_t rft = 0;
                    if (!tr_next_field(&r, &rfid, &rft)) return false;
                    if (rft == TC_STOP) break;
                    if (rfid == 1 && rft == TC_LIST) {
                        uint8_t cet = 0;
                        size_t ccnt = 0;
                        if (!tr_list_hdr(&r, &cet, &ccnt)) return false;
                        out->row_groups[rg].cols =
                            (PqChunkMeta *)calloc(ccnt, sizeof(PqChunkMeta));
                        out->row_groups[rg].n_cols = ccnt;
                        for (size_t c = 0; c < ccnt; c++) {
                            tr_struct_begin(&r);
                            for (;;) {
                                int16_t cfid = 0;
                                uint8_t cft = 0;
                                if (!tr_next_field(&r, &cfid, &cft)) return false;
                                if (cft == TC_STOP) break;
                                if (cfid == 3 && cft == TC_STRUCT) {
                                    if (!parse_col_metadata(
                                            &r, &out->row_groups[rg].cols[c]))
                                        return false;
                                } else {
                                    if (!tr_skip(&r, cft)) return false;
                                }
                            }
                            tr_struct_end(&r);
                        }
                    } else if (rfid == 3 && rft == TC_I64) {
                        if (!tr_uvarint(&r, &u)) return false;
                        out->row_groups[rg].num_rows = zz_dec64(u);
                    } else {
                        if (!tr_skip(&r, rft)) return false;
                    }
                }
                tr_struct_end(&r);
            }
        } else {
            if (!tr_skip(&r, ft)) return false;
        }
    }
    tr_struct_end(&r);
    return true;
}

typedef struct PqPageHdrInfo {
    PqPageType type;
    int32_t uncomp_size;
    int32_t comp_size;
    int32_t num_values;
    PqEncoding encoding;
    int32_t v2_def_len;
    int32_t v2_rep_len;
    bool v2_is_compressed;
} PqPageHdrInfo;

static bool parse_page_header(TReader *r, PqPageHdrInfo *info) {
    memset(info, 0, sizeof(*info));
    info->v2_is_compressed = true;
    tr_struct_begin(r);
    for (;;) {
        int16_t fid = 0;
        uint8_t ft = 0;
        if (!tr_next_field(r, &fid, &ft)) return false;
        if (ft == TC_STOP) break;
        uint64_t u = 0;
        if (fid == 1 && ft == TC_I32) {
            if (!tr_uvarint(r, &u)) return false;
            info->type = (PqPageType)zz_dec32(u);
        } else if (fid == 2 && ft == TC_I32) {
            if (!tr_uvarint(r, &u)) return false;
            info->uncomp_size = zz_dec32(u);
        } else if (fid == 3 && ft == TC_I32) {
            if (!tr_uvarint(r, &u)) return false;
            info->comp_size = zz_dec32(u);
        } else if (fid == 5 && ft == TC_STRUCT) {
            tr_struct_begin(r);
            for (;;) {
                int16_t dfid = 0;
                uint8_t dft = 0;
                if (!tr_next_field(r, &dfid, &dft)) return false;
                if (dft == TC_STOP) break;
                if (dfid == 1 && dft == TC_I32) {
                    if (!tr_uvarint(r, &u)) return false;
                    info->num_values = zz_dec32(u);
                } else if (dfid == 2 && dft == TC_I32) {
                    if (!tr_uvarint(r, &u)) return false;
                    info->encoding = (PqEncoding)zz_dec32(u);
                } else {
                    if (!tr_skip(r, dft)) return false;
                }
            }
            tr_struct_end(r);
        } else if (fid == 7 && ft == TC_STRUCT) {
            tr_struct_begin(r);
            for (;;) {
                int16_t dfid = 0;
                uint8_t dft = 0;
                if (!tr_next_field(r, &dfid, &dft)) return false;
                if (dft == TC_STOP) break;
                if (dfid == 1 && dft == TC_I32) {
                    if (!tr_uvarint(r, &u)) return false;
                    info->num_values = zz_dec32(u);
                } else if (dfid == 2 && dft == TC_I32) {
                    if (!tr_uvarint(r, &u)) return false;
                    info->encoding = (PqEncoding)zz_dec32(u);
                } else {
                    if (!tr_skip(r, dft)) return false;
                }
            }
            tr_struct_end(r);
        } else if (fid == 8 && ft == TC_STRUCT) {
            tr_struct_begin(r);
            for (;;) {
                int16_t dfid = 0;
                uint8_t dft = 0;
                if (!tr_next_field(r, &dfid, &dft)) return false;
                if (dft == TC_STOP) break;
                if (dfid == 1 && dft == TC_I32) {
                    if (!tr_uvarint(r, &u)) return false;
                    info->num_values = zz_dec32(u);
                } else if (dfid == 4 && dft == TC_I32) {
                    if (!tr_uvarint(r, &u)) return false;
                    info->encoding = (PqEncoding)zz_dec32(u);
                } else if (dfid == 5 && dft == TC_I32) {
                    if (!tr_uvarint(r, &u)) return false;
                    info->v2_def_len = zz_dec32(u);
                } else if (dfid == 6 && dft == TC_I32) {
                    if (!tr_uvarint(r, &u)) return false;
                    info->v2_rep_len = zz_dec32(u);
                } else if (dfid == 7 && (dft == TC_TRUE || dft == TC_FALSE)) {
                    info->v2_is_compressed = (dft == TC_TRUE);
                } else {
                    if (!tr_skip(r, dft)) return false;
                }
            }
            tr_struct_end(r);
        } else {
            if (!tr_skip(r, ft)) return false;
        }
    }
    tr_struct_end(r);
    return true;
}

static bool decode_chunk_into_col(const uint8_t *file_buf, size_t file_len,
                                  const PqChunkMeta *cm, bool is_nullable,
                                  CrColumn *dst_col, size_t row_offset,
                                  size_t expected_rows, ZSTD_DCtx *zctx,
                                  CrArena *chunk_arena, CrArena *page_arena,
                                  CrArena *str_arena) {
    size_t start_off = cm->has_dict_offset
                           ? (size_t)cm->dict_page_offset
                           : (size_t)cm->data_page_offset;
    if (start_off >= file_len) return false;

    cr_arena_reset(chunk_arena);
    TReader r = {.buf = file_buf, .len = file_len, .pos = start_off};
    size_t rows_decoded = 0;

    uint8_t *dict_buf = NULL;
    size_t dict_len = 0;
    size_t dict_count = 0;
    CrStringView *dict_svs = NULL;
    bool chunk_no_nulls =
        !is_nullable || (cm->has_null_count && cm->null_count == 0);
    CrArena *dst_str_arena =
        str_arena ? str_arena : &dst_col->storage->str_arena;

    while (rows_decoded < expected_rows && r.pos < file_len) {
        PqPageHdrInfo ph;
        if (!parse_page_header(&r, &ph)) return false;
        if (ph.comp_size < 0 || r.pos + (size_t)ph.comp_size > file_len) {
            return false;
        }
        const uint8_t *comp_ptr = file_buf + r.pos;
        r.pos += (size_t)ph.comp_size;

        if (ph.type == PQ_PAGE_DICTIONARY) {
            dict_len = (size_t)ph.uncomp_size;
            dict_buf =
                (uint8_t *)cr_arena_alloc(chunk_arena, dict_len ? dict_len : 1u,
                                          16u);
            if (!dict_buf || !decompress_buf(cm->codec, zctx, comp_ptr,
                                             (size_t)ph.comp_size, dict_buf,
                                             dict_len)) {
                return false;
            }
            dict_count = (size_t)ph.num_values;
            if (cm->pq_type == PQ_BYTE_ARRAY) {
                dict_svs = (CrStringView *)cr_arena_alloc(
                    chunk_arena,
                    (dict_count ? dict_count : 1u) * sizeof(CrStringView), 16u);
                if (!dict_svs) return false;
                size_t dp = 0;
                size_t actual_dict = 0;
                for (size_t i = 0; i < dict_count && dp + 4u <= dict_len; i++) {
                    uint32_t sl = 0;
                    memcpy(&sl, dict_buf + dp, 4u);
                    dp += 4u;
                    if (dp + sl > dict_len) return false;
                    const char *sp = (const char *)(dict_buf + dp);
                    dp += sl;
                    CrStringView sv = {0};
                    sv.len = sl;
                    if (sl <= CR_STR_INLINE_MAX) {
                        memcpy(sv.prefix, sp, sl);
                    } else {
                        memcpy(sv.prefix, sp, 4u);
                        sv.data.ptr = cr_arena_strdup(dst_str_arena, sp, sl);
                    }
                    dict_svs[i] = sv;
                    actual_dict++;
                }
                dict_count = actual_dict;
            }
            continue;
        }

        if (ph.type != PQ_PAGE_DATA && ph.type != PQ_PAGE_DATA_V2) continue;
        if (ph.uncomp_size < 0) return false;
        cr_arena_reset(page_arena);
        size_t page_n = (size_t)ph.num_values;
        uint8_t *uncomp = (uint8_t *)cr_arena_alloc(
            page_arena, (size_t)ph.uncomp_size + 16u, 16u);
        if (!uncomp) return false;
        memset(uncomp + (size_t)ph.uncomp_size, 0, 16u);

        const uint8_t *payload = NULL;
        size_t payload_len = 0;
        uint32_t *def_levels = NULL;
        if (!chunk_no_nulls) {
            def_levels = (uint32_t *)cr_arena_alloc(
                page_arena, (page_n ? page_n : 1u) * sizeof(uint32_t), 16u);
            if (!def_levels) return false;
        }

        if (ph.type == PQ_PAGE_DATA) {
            if (!decompress_buf(cm->codec, zctx, comp_ptr, (size_t)ph.comp_size,
                                uncomp, (size_t)ph.uncomp_size)) {
                return false;
            }
            size_t p = 0;
            if (is_nullable) {
                if (p + 4u > (size_t)ph.uncomp_size) return false;
                uint32_t rle_len = 0;
                memcpy(&rle_len, uncomp + p, 4u);
                p += 4u;
                if (p + rle_len > (size_t)ph.uncomp_size) return false;
                if (!chunk_no_nulls &&
                    !decode_rle_bitpacked(uncomp + p, rle_len, 1u, page_n,
                                          def_levels, NULL)) {
                    return false;
                }
                p += rle_len;
            }
            payload = uncomp + p;
            payload_len = (size_t)ph.uncomp_size - p;
        } else {
            /* DATA_PAGE_V2 */
            size_t hdr_bytes = (size_t)(ph.v2_rep_len + ph.v2_def_len);
            if (!chunk_no_nulls) {
                if (is_nullable && ph.v2_def_len > 0) {
                    if (!decode_rle_bitpacked(comp_ptr + ph.v2_rep_len,
                                              (size_t)ph.v2_def_len, 1u, page_n,
                                              def_levels, NULL)) {
                        return false;
                    }
                } else {
                    for (size_t i = 0; i < page_n; i++) def_levels[i] = 1u;
                }
            }
            size_t udata = (size_t)ph.uncomp_size - hdr_bytes;
            PqCodec c2 = ph.v2_is_compressed ? cm->codec : PQ_CODEC_UNCOMPRESSED;
            if (!decompress_buf(c2, zctx, comp_ptr + hdr_bytes,
                                (size_t)ph.comp_size - hdr_bytes, uncomp,
                                udata)) {
                return false;
            }
            payload = uncomp;
            payload_len = udata;
        }

        if (ph.encoding == PQ_ENC_RLE_DICTIONARY ||
            ph.encoding == PQ_ENC_PLAIN_DICTIONARY) {
            if (payload_len < 1u) return false;
            unsigned bw = payload[0];
            size_t n_valid = 0;
            if (chunk_no_nulls) {
                n_valid = page_n;
            } else {
                for (size_t i = 0; i < page_n; i++)
                    if (def_levels[i] != 0) n_valid++;
            }
            uint32_t *idx_vals = (uint32_t *)cr_arena_alloc(
                page_arena, (n_valid ? n_valid : 1u) * sizeof(uint32_t), 16u);
            if (!idx_vals) return false;
            if (n_valid > 0 && bw > 0 &&
                !decode_rle_bitpacked(payload + 1u, payload_len - 1u, bw,
                                      n_valid, idx_vals, NULL)) {
                return false;
            }
            if (bw == 0) memset(idx_vals, 0, n_valid * sizeof(uint32_t));

            size_t take_n = page_n;
            if (take_n > expected_rows - rows_decoded) {
                take_n = expected_rows - rows_decoded;
            }
            if (n_valid == page_n) {
                if (cm->pq_type == PQ_INT64) {
                    int64_t *out =
                        (int64_t *)dst_col->data + row_offset + rows_decoded;
                    for (size_t i = 0; i < take_n; i++) {
                        uint32_t did = idx_vals[i];
                        if (did < dict_count) memcpy(&out[i], dict_buf + did * 8u, 8u);
                    }
                } else if (cm->pq_type == PQ_INT32) {
                    int32_t *out =
                        (int32_t *)dst_col->data + row_offset + rows_decoded;
                    for (size_t i = 0; i < take_n; i++) {
                        uint32_t did = idx_vals[i];
                        if (did < dict_count) memcpy(&out[i], dict_buf + did * 4u, 4u);
                    }
                } else if (cm->pq_type == PQ_DOUBLE) {
                    double *out =
                        (double *)dst_col->data + row_offset + rows_decoded;
                    for (size_t i = 0; i < take_n; i++) {
                        uint32_t did = idx_vals[i];
                        if (did < dict_count) memcpy(&out[i], dict_buf + did * 8u, 8u);
                    }
                } else if (cm->pq_type == PQ_BYTE_ARRAY && dict_svs) {
                    CrStringView *out = (CrStringView *)dst_col->data +
                                        row_offset + rows_decoded;
                    for (size_t i = 0; i < take_n; i++) {
                        uint32_t did = idx_vals[i];
                        out[i] = (did < dict_count) ? dict_svs[did]
                                                    : (CrStringView){0};
                    }
                }
                rows_decoded += take_n;
            } else {
                size_t vi = 0;
                for (size_t i = 0; i < page_n && rows_decoded < expected_rows;
                     i++) {
                    size_t dst_r = row_offset + rows_decoded++;
                    if (def_levels[i] == 0) {
                        if (dst_col->validity) {
                            cr_column_set_null(dst_col, dst_r, true);
                        }
                        continue;
                    }
                    uint32_t did = idx_vals[vi++];
                    if (did >= dict_count) continue;
                    if (cm->pq_type == PQ_INT64) {
                        int64_t v = 0;
                        memcpy(&v, dict_buf + did * 8u, 8u);
                        ((int64_t *)dst_col->data)[dst_r] = v;
                    } else if (cm->pq_type == PQ_INT32) {
                        int32_t v = 0;
                        memcpy(&v, dict_buf + did * 4u, 4u);
                        ((int32_t *)dst_col->data)[dst_r] = v;
                    } else if (cm->pq_type == PQ_DOUBLE) {
                        double v = 0.0;
                        memcpy(&v, dict_buf + did * 8u, 8u);
                        ((double *)dst_col->data)[dst_r] = v;
                    } else if (cm->pq_type == PQ_BYTE_ARRAY && dict_svs) {
                        ((CrStringView *)dst_col->data)[dst_r] = dict_svs[did];
                    }
                }
            }
        } else {
            /* PLAIN encoding */
            size_t take_n = page_n;
            if (take_n > expected_rows - rows_decoded) {
                take_n = expected_rows - rows_decoded;
            }
            bool page_no_nulls = chunk_no_nulls;
            if (!page_no_nulls) {
                page_no_nulls = true;
                for (size_t i = 0; i < take_n; i++) {
                    if (def_levels[i] == 0) {
                        page_no_nulls = false;
                        break;
                    }
                }
            }
            if (page_no_nulls && cm->pq_type == PQ_INT32 &&
                take_n * 4u <= payload_len) {
                memcpy((int32_t *)dst_col->data + row_offset + rows_decoded,
                       payload, take_n * 4u);
                rows_decoded += take_n;
            } else if (page_no_nulls && cm->pq_type == PQ_INT64 &&
                       take_n * 8u <= payload_len) {
                memcpy((int64_t *)dst_col->data + row_offset + rows_decoded,
                       payload, take_n * 8u);
                rows_decoded += take_n;
            } else if (page_no_nulls && cm->pq_type == PQ_DOUBLE &&
                       take_n * 8u <= payload_len) {
                memcpy((double *)dst_col->data + row_offset + rows_decoded,
                       payload, take_n * 8u);
                rows_decoded += take_n;
            } else if (page_no_nulls && cm->pq_type == PQ_BYTE_ARRAY) {
                CrStringView *out =
                    (CrStringView *)dst_col->data + row_offset + rows_decoded;
                size_t pp = 0;
                for (size_t i = 0; i < take_n; i++) {
                    if (pp + 4u > payload_len) return false;
                    uint32_t sl = 0;
                    memcpy(&sl, payload + pp, 4u);
                    pp += 4u;
                    if (pp + sl > payload_len) return false;
                    const char *sp = (const char *)(payload + pp);
                    pp += sl;
                    if (CR_LIKELY(sl <= CR_STR_INLINE_MAX)) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
                        /* uncomp is padded by +16 zeroed bytes, so sp+12 is always in bounds */
                        uint32_t p4 = 0;
                        uint64_t t8 = 0;
                        memcpy(&p4, sp, 4u);
                        memcpy(&t8, sp + 4u, 8u);
                        uint32_t m4 = (sl >= 4u)
                                          ? 0xFFFFFFFFu
                                          : ((1u << (sl * 8u)) - 1u);
                        uint64_t m8 =
                            (sl <= 4u)
                                ? 0ULL
                                : ((sl == 12u)
                                       ? UINT64_MAX
                                       : ((1ULL << ((sl - 4u) * 8u)) - 1ULL));
                        p4 &= m4;
                        t8 &= m8;
                        CrStringView sv;
                        sv.len = sl;
                        memcpy(sv.prefix, &p4, 4u);
                        memcpy(sv.data.inline_tail, &t8, 8u);
                        out[i] = sv;
#else
                        CrStringView sv = {0};
                        sv.len = sl;
                        memcpy(sv.prefix, sp, sl);
                        out[i] = sv;
#endif
                    } else {
                        CrStringView sv = {0};
                        sv.len = sl;
                        memcpy(sv.prefix, sp, 4u);
                        sv.data.ptr = cr_arena_strdup(dst_str_arena, sp, sl);
                        out[i] = sv;
                    }
                }
                rows_decoded += take_n;
            } else {
                size_t pp = 0;
                size_t bool_bit = 0;
                for (size_t i = 0; i < page_n && rows_decoded < expected_rows;
                     i++) {
                    size_t dst_r = row_offset + rows_decoded++;
                    if (!chunk_no_nulls && def_levels[i] == 0) {
                        if (dst_col->validity) {
                            cr_column_set_null(dst_col, dst_r, true);
                        }
                        continue;
                    }
                    if (cm->pq_type == PQ_BOOLEAN) {
                        uint8_t b =
                            (payload[pp + (bool_bit >> 3)] >> (bool_bit & 7u)) & 1u;
                        ((uint8_t *)dst_col->data)[dst_r] = b;
                        bool_bit++;
                    } else if (cm->pq_type == PQ_INT32) {
                        memcpy(&((int32_t *)dst_col->data)[dst_r], payload + pp, 4u);
                        pp += 4u;
                    } else if (cm->pq_type == PQ_INT64) {
                        memcpy(&((int64_t *)dst_col->data)[dst_r], payload + pp, 8u);
                        pp += 8u;
                    } else if (cm->pq_type == PQ_FLOAT) {
                        float fv = 0.0f;
                        memcpy(&fv, payload + pp, 4u);
                        ((double *)dst_col->data)[dst_r] = (double)fv;
                        pp += 4u;
                    } else if (cm->pq_type == PQ_DOUBLE) {
                        memcpy(&((double *)dst_col->data)[dst_r], payload + pp, 8u);
                        pp += 8u;
                    } else if (cm->pq_type == PQ_BYTE_ARRAY) {
                        uint32_t sl = 0;
                        memcpy(&sl, payload + pp, 4u);
                        pp += 4u;
                        const char *sp = (const char *)(payload + pp);
                        pp += sl;
                        CrStringView *sv = &((CrStringView *)dst_col->data)[dst_r];
                        sv->len = sl;
                        if (sl <= CR_STR_INLINE_MAX) {
                            memcpy(sv->prefix, sp, sl);
                        } else {
                            memcpy(sv->prefix, sp, 4u);
                            sv->data.ptr =
                                cr_arena_strdup(dst_str_arena, sp, sl);
                        }
                    }
                }
            }
        }
    }

    return rows_decoded == expected_rows;
}

static bool rg_might_match_pred(const PqFileMeta *meta, size_t rg,
                                const CrExpr *pred) {
    if (!pred) return true;
    if (pred->kind == CR_EXPR_AND) {
        return rg_might_match_pred(meta, rg, pred->lhs) &&
               rg_might_match_pred(meta, rg, pred->rhs);
    }
    if (pred->kind == CR_EXPR_OR) {
        return rg_might_match_pred(meta, rg, pred->lhs) ||
               rg_might_match_pred(meta, rg, pred->rhs);
    }
    if ((pred->kind == CR_EXPR_GT || pred->kind == CR_EXPR_GE ||
         pred->kind == CR_EXPR_LT || pred->kind == CR_EXPR_LE ||
         pred->kind == CR_EXPR_EQ) &&
        pred->lhs && pred->lhs->kind == CR_EXPR_COL && pred->rhs &&
        (pred->rhs->kind == CR_EXPR_LIT_I64 ||
         pred->rhs->kind == CR_EXPR_LIT_F64)) {
        size_t n_leaves = meta->n_schema > 0 ? (meta->n_schema - 1u) : 0u;
        ptrdiff_t leaf = -1;
        for (size_t l = 0; l < n_leaves; l++) {
            if (meta->schema[1u + l].name &&
                strcmp(meta->schema[1u + l].name, pred->lhs->name) == 0) {
                leaf = (ptrdiff_t)l;
                break;
            }
        }
        if (leaf < 0 || (size_t)leaf >= meta->row_groups[rg].n_cols) return true;
        const PqChunkMeta *cm = &meta->row_groups[rg].cols[leaf];
        if (!cm->has_min || !cm->has_max) return true;

        if (cm->pq_type == PQ_INT64 && cm->min_len == 8u && cm->max_len == 8u &&
            pred->rhs->kind == CR_EXPR_LIT_I64) {
            int64_t mn = 0, mx = 0;
            memcpy(&mn, cm->min_bytes, 8u);
            memcpy(&mx, cm->max_bytes, 8u);
            int64_t v = pred->rhs->lit.i64;
            switch (pred->kind) {
                case CR_EXPR_GT: return mx > v;
                case CR_EXPR_GE: return mx >= v;
                case CR_EXPR_LT: return mn < v;
                case CR_EXPR_LE: return mn <= v;
                case CR_EXPR_EQ: return v >= mn && v <= mx;
                default: return true;
            }
        }
        if (cm->pq_type == PQ_DOUBLE && cm->min_len == 8u && cm->max_len == 8u) {
            double mn = 0.0, mx = 0.0;
            memcpy(&mn, cm->min_bytes, 8u);
            memcpy(&mx, cm->max_bytes, 8u);
            double v = pred->rhs->kind == CR_EXPR_LIT_F64
                           ? pred->rhs->lit.f64
                           : (double)pred->rhs->lit.i64;
            switch (pred->kind) {
                case CR_EXPR_GT: return mx > v;
                case CR_EXPR_GE: return mx >= v;
                case CR_EXPR_LT: return mn < v;
                case CR_EXPR_LE: return mn <= v;
                case CR_EXPR_EQ: return v >= mn && v <= mx;
                default: return true;
            }
        }
    }
    return true;
}

typedef struct PqReadColTask {
    const uint8_t *file_buf;
    size_t file_len;
    const PqFileMeta *meta;
    const bool *keep_rg;
    const size_t *proj_schema_idx;
    const size_t *proj_leaf_idx;
    CrTable *tbl;
    bool ok;
} PqReadColTask;

typedef struct PqRgColJob {
    size_t k_start;
    size_t k_end;
    size_t col_idx;
} PqRgColJob;

typedef struct PqReadRgColTask {
    const uint8_t *file_buf;
    size_t file_len;
    const PqFileMeta *meta;
    const size_t *kept_rgs;
    const size_t *kept_offs;
    const size_t *proj_schema_idx;
    const size_t *proj_leaf_idx;
    const PqRgColJob *jobs;
    ZSTD_DCtx **worker_zctxs;
    CrArena *worker_chunk_arenas;
    CrArena *worker_page_arenas;
    CrArena *worker_str_arenas;
    size_t n_out_cols;
    CrTable *tbl;
    bool ok;
} PqReadRgColTask;

static void read_pq_col_worker(size_t start_c, size_t end_c, size_t worker_id,
                               void *ctx) {
    (void)worker_id;
    PqReadColTask *t = (PqReadColTask *)ctx;
    ZSTD_DCtx *zctx = ZSTD_createDCtx();
    CrArena chunk_arena, page_arena;
    cr_arena_init(&chunk_arena, 65536u);
    cr_arena_init(&page_arena, 131072u);
    for (size_t c = start_c; c < end_c; c++) {
        size_t sidx = t->proj_schema_idx[c];
        size_t lidx = t->proj_leaf_idx[c];
        bool nullable = t->meta->schema[sidx].repetition != 0;
        size_t row_off = 0;
        for (size_t rg = 0; rg < t->meta->n_row_groups; rg++) {
            if (t->keep_rg && !t->keep_rg[rg]) continue;
            const PqRowGroupMeta *rgm = &t->meta->row_groups[rg];
            if (!decode_chunk_into_col(t->file_buf, t->file_len,
                                       &rgm->cols[lidx], nullable,
                                       &t->tbl->cols[c], row_off,
                                       (size_t)rgm->num_rows, zctx,
                                       &chunk_arena, &page_arena, NULL)) {
                t->ok = false;
                break;
            }
            row_off += (size_t)rgm->num_rows;
        }
    }
    cr_arena_destroy(&page_arena);
    cr_arena_destroy(&chunk_arena);
    if (zctx) ZSTD_freeDCtx(zctx);
}

static void read_pq_rg_col_worker(size_t start_j, size_t end_j,
                                  size_t worker_id, void *ctx) {
    PqReadRgColTask *t = (PqReadRgColTask *)ctx;
    ZSTD_DCtx *zctx = t->worker_zctxs[worker_id];
    CrArena *ca = &t->worker_chunk_arenas[worker_id];
    CrArena *pa = &t->worker_page_arenas[worker_id];
    CrArena *wstrs = &t->worker_str_arenas[worker_id * t->n_out_cols];
    for (size_t j = start_j; j < end_j; j++) {
        const PqRgColJob *job = &t->jobs[j];
        size_t c = job->col_idx;
        size_t sidx = t->proj_schema_idx[c];
        size_t lidx = t->proj_leaf_idx[c];
        bool nullable = t->meta->schema[sidx].repetition != 0;
        CrArena *sa = (t->tbl->cols[c].dtype == CR_TYPE_STR) ? &wstrs[c] : NULL;
        for (size_t k = job->k_start; k < job->k_end; k++) {
            const PqRowGroupMeta *rgm = &t->meta->row_groups[t->kept_rgs[k]];
            if (!decode_chunk_into_col(t->file_buf, t->file_len,
                                       &rgm->cols[lidx], nullable,
                                       &t->tbl->cols[c], t->kept_offs[k],
                                       (size_t)rgm->num_rows, zctx, ca, pa,
                                       sa)) {
                t->ok = false;
            }
        }
    }
}

typedef struct PqFiltChunkOut {
    CrTable *tbl;
    CrArena *str_arenas;
    size_t n_rows;
} PqFiltChunkOut;

typedef struct PqReadFiltRgTask {
    const uint8_t *file_buf;
    size_t file_len;
    const PqFileMeta *meta;
    const size_t *kept_rgs;
    size_t n_kept;
    const size_t *proj_schema_idx;
    const size_t *proj_leaf_idx;
    const CrDType *col_dtypes;
    const bool *col_nullable;
    size_t n_out_cols;
    const CrExpr *exact_pred;
    PqFiltChunkOut *chunks;
    CrTable **worker_rg_tbls;
    uint32_t **worker_rg_sels;
    ZSTD_DCtx **worker_zctxs;
    CrArena *worker_chunk_arenas;
    CrArena *worker_page_arenas;
    CrArena *worker_str_arenas;
    bool ok;
} PqReadFiltRgTask;

typedef struct PqFiltCopyTask {
    const PqFiltChunkOut *chunks;
    const size_t *chunk_offs;
    const bool *out_has_null;
    size_t n_out_cols;
    CrTable *out;
} PqFiltCopyTask;

static void pq_filt_copy_worker(size_t start_k, size_t end_k, size_t wid,
                                void *ctx) {
    (void)wid;
    PqFiltCopyTask *t = (PqFiltCopyTask *)ctx;
    for (size_t k = start_k; k < end_k; k++) {
        size_t nr = t->chunks[k].n_rows;
        if (nr == 0 || !t->chunks[k].tbl) continue;
        size_t off = t->chunk_offs[k];
        for (size_t c = 0; c < t->n_out_cols; c++) {
            if (t->out_has_null[c]) continue;
            CrColumn *dc = &t->out->cols[c];
            const CrColumn *sc = &t->chunks[k].tbl->cols[c];
            size_t esz = cr_dtype_size(dc->dtype);
            memcpy((uint8_t *)dc->data + off * esz, sc->data, nr * esz);
        }
    }
}

static void read_pq_filtered_rg_worker(size_t start_k, size_t end_k,
                                       size_t worker_id, void *ctx) {
    PqReadFiltRgTask *t = (PqReadFiltRgTask *)ctx;
    ZSTD_DCtx *zctx = t->worker_zctxs[worker_id];
    CrArena *ca = &t->worker_chunk_arenas[worker_id];
    CrArena *pa = &t->worker_page_arenas[worker_id];
    CrArena *wstrs = &t->worker_str_arenas[worker_id * t->n_out_cols];
    CrTable *rg_tbl = t->worker_rg_tbls[worker_id];
    uint32_t *rg_sel = t->worker_rg_sels[worker_id];
    if (!rg_tbl || !rg_sel) {
        t->ok = false;
        return;
    }

    for (size_t ki = start_k; ki < end_k; ki++) {
        size_t rg = t->kept_rgs[ki];
        const PqRowGroupMeta *rgm = &t->meta->row_groups[rg];
        size_t rg_rows = (size_t)rgm->num_rows;
        if (rg_rows == 0) continue;

        rg_tbl->n_rows = rg_rows;
        for (size_t c = 0; c < t->n_out_cols; c++) {
            CrColumn *col = &rg_tbl->cols[c];
            col->len = rg_rows;
            col->storage->len = rg_rows;
            const PqChunkMeta *cm = &rgm->cols[t->proj_leaf_idx[c]];
            bool chunk_need_val =
                t->col_nullable[c] &&
                (!cm->has_null_count || cm->null_count > 0);
            if (chunk_need_val) {
                if (!col->storage->validity &&
                    cr_column_ensure_validity(col) != CR_OK) {
                    t->ok = false;
                    break;
                }
                size_t words = (rg_rows + 63u) >> 6;
                memset(col->storage->validity, 0xFF, words * sizeof(uint64_t));
                col->validity = col->storage->validity;
            } else {
                col->validity = NULL;
            }
            CrArena *sa = (t->col_dtypes[c] == CR_TYPE_STR) ? &wstrs[c] : NULL;
            if (!decode_chunk_into_col(t->file_buf, t->file_len, cm,
                                       t->col_nullable[c], col, 0u, rg_rows,
                                       zctx, ca, pa, sa)) {
                t->ok = false;
                break;
            }
        }
        if (!t->ok) continue;

        size_t rg_cnt = 0;
        CrError lerr;
        cr_error_clear(&lerr);
        if (cr_expr_eval_filter_sel(t->exact_pred, rg_tbl, NULL, 0u, rg_rows,
                                    rg_sel, &rg_cnt, &lerr) != CR_OK) {
            t->ok = false;
            continue;
        }
        if (rg_cnt == 0) continue;

        CrTable *sub = cr_table_create(t->n_out_cols);
        if (!sub) {
            t->ok = false;
            continue;
        }
        for (size_t c = 0; c < t->n_out_cols; c++) {
            const CrColumn *sc = &rg_tbl->cols[c];
            CrColumn dc;
            CrStatus ist =
                (!sc->validity)
                    ? cr_column_init_uninit(&dc, sc->name, sc->dtype, rg_cnt)
                    : cr_column_init(&dc, sc->name, sc->dtype, rg_cnt);
            if (ist != CR_OK) {
                t->ok = false;
                break;
            }
            dc.len = rg_cnt;
            dc.storage->len = rg_cnt;
            if (sc->validity) {
                cr_column_ensure_validity(&dc);
                for (size_t i = 0; i < rg_cnt; i++) {
                    uint32_t r = rg_sel[i];
                    if (!cr_column_is_valid(sc, r)) {
                        cr_column_set_null(&dc, i, true);
                        continue;
                    }
                    if (dc.dtype == CR_TYPE_I64 || dc.dtype == CR_TYPE_F64) {
                        ((uint64_t *)dc.data)[i] =
                            ((const uint64_t *)sc->data)[r];
                    } else if (dc.dtype == CR_TYPE_I32) {
                        ((uint32_t *)dc.data)[i] =
                            ((const uint32_t *)sc->data)[r];
                    } else if (dc.dtype == CR_TYPE_BOOL) {
                        ((uint8_t *)dc.data)[i] =
                            ((const uint8_t *)sc->data)[r];
                    } else if (dc.dtype == CR_TYPE_STR) {
                        ((CrStringView *)dc.data)[i] =
                            ((const CrStringView *)sc->data)[r];
                    }
                }
            } else if (dc.dtype == CR_TYPE_I64 || dc.dtype == CR_TYPE_F64) {
                uint64_t *dp = (uint64_t *)dc.data;
                const uint64_t *sp = (const uint64_t *)sc->data;
                for (size_t i = 0; i < rg_cnt; i++) dp[i] = sp[rg_sel[i]];
            } else if (dc.dtype == CR_TYPE_I32) {
                uint32_t *dp = (uint32_t *)dc.data;
                const uint32_t *sp = (const uint32_t *)sc->data;
                for (size_t i = 0; i < rg_cnt; i++) dp[i] = sp[rg_sel[i]];
            } else if (dc.dtype == CR_TYPE_BOOL) {
                uint8_t *dp = (uint8_t *)dc.data;
                const uint8_t *sp = (const uint8_t *)sc->data;
                for (size_t i = 0; i < rg_cnt; i++) dp[i] = sp[rg_sel[i]];
            } else if (dc.dtype == CR_TYPE_STR) {
                CrStringView *dp = (CrStringView *)dc.data;
                const CrStringView *sp = (const CrStringView *)sc->data;
                for (size_t i = 0; i < rg_cnt; i++) dp[i] = sp[rg_sel[i]];
            }
            cr_table_add_column_move(sub, &dc);
        }
        if (!t->ok) {
            cr_table_release(sub);
            continue;
        }
        sub->n_rows = rg_cnt;
        t->chunks[ki].tbl = sub;
        t->chunks[ki].n_rows = rg_cnt;
    }
}

CrTable *cr_io_read_parquet_filtered(const char *path, CrParquetReadOpts opts,
                                     const CrExpr *exact_pred, CrError *err);

static void pq_release_file_buf(uint8_t *file_buf, size_t file_len,
                                bool is_mmap) {
    if (!file_buf) return;
    if (is_mmap) {
#ifdef _WIN32
        (void)file_len;
        UnmapViewOfFile(file_buf);
#else
        munmap(file_buf, file_len);
#endif
    } else {
        free(file_buf);
    }
}

static CrTable *read_parquet_internal(const char *path, CrParquetReadOpts opts,
                                      const CrExpr *exact_pred, CrError *err) {
    if (!path) {
        cr_error_set(err, CR_ERR_INVALID_ARG, "Parquet path cannot be NULL");
        return NULL;
    }

    size_t file_len = 0;
    uint8_t *file_buf = NULL;
    bool is_mmap = false;

#ifdef _WIN32
    HANDLE hFile = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) {
        cr_error_set(err, CR_ERR_IO, "Failed to open '%s' (Win32 error %lu)",
                     path, (unsigned long)GetLastError());
        return NULL;
    }
    LARGE_INTEGER fsz;
    if (!GetFileSizeEx(hFile, &fsz) || fsz.QuadPart < 12) {
        CloseHandle(hFile);
        cr_error_set(err, CR_ERR_IO, "Invalid Parquet file '%s'", path);
        return NULL;
    }
    file_len = (size_t)fsz.QuadPart;
    if (!opts.no_mmap) {
        HANDLE hMap =
            CreateFileMappingA(hFile, NULL, PAGE_READONLY, 0, 0, NULL);
        if (hMap) {
            void *p = MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, 0);
            CloseHandle(hMap);
            if (p) {
                file_buf = (uint8_t *)p;
                is_mmap = true;
            }
        }
    }
    if (!file_buf) {
        file_buf = (uint8_t *)malloc(file_len);
        if (!file_buf) {
            CloseHandle(hFile);
            cr_error_set(err, CR_ERR_OOM, "Out of memory reading '%s'", path);
            return NULL;
        }
        size_t total = 0;
        while (total < file_len) {
            size_t rem = file_len - total;
            DWORD chunk = rem > 0x40000000u ? 0x40000000u : (DWORD)rem;
            DWORD nread = 0;
            if (!ReadFile(hFile, file_buf + total, chunk, &nread, NULL) ||
                nread == 0) {
                free(file_buf);
                CloseHandle(hFile);
                cr_error_set(err, CR_ERR_IO, "Failed reading '%s'", path);
                return NULL;
            }
            total += (size_t)nread;
        }
    }
    CloseHandle(hFile);
#else
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        cr_error_set(err, CR_ERR_IO, "Failed to open '%s': %s", path,
                     strerror(errno));
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 12) {
        close(fd);
        cr_error_set(err, CR_ERR_IO, "Invalid Parquet file '%s'", path);
        return NULL;
    }
    file_len = (size_t)st.st_size;
    if (!opts.no_mmap) {
        void *p = mmap(NULL, file_len, PROT_READ, MAP_PRIVATE, fd, 0);
        if (p != MAP_FAILED) {
            file_buf = (uint8_t *)p;
            is_mmap = true;
        }
    }
    if (!file_buf) {
        file_buf = (uint8_t *)malloc(file_len);
        if (!file_buf || read(fd, file_buf, file_len) != (ssize_t)file_len) {
            free(file_buf);
            close(fd);
            cr_error_set(err, CR_ERR_IO, "Failed reading '%s'", path);
            return NULL;
        }
    }
    close(fd);
#endif

    if (memcmp(file_buf, "PAR1", 4u) != 0 ||
        memcmp(file_buf + file_len - 4u, "PAR1", 4u) != 0) {
        pq_release_file_buf(file_buf, file_len, is_mmap);
        cr_error_set(err, CR_ERR_IO, "Invalid PAR1 magic in '%s'", path);
        return NULL;
    }

    uint32_t md_len = 0;
    memcpy(&md_len, file_buf + file_len - 8u, 4u);
    if (md_len == 0 || (size_t)md_len + 12u > file_len) {
        pq_release_file_buf(file_buf, file_len, is_mmap);
        cr_error_set(err, CR_ERR_IO, "Corrupt Parquet metadata length");
        return NULL;
    }

    PqFileMeta meta;
    if (!parse_file_meta(file_buf + file_len - 8u - md_len, md_len, &meta)) {
        free_pq_meta(&meta);
        pq_release_file_buf(file_buf, file_len, is_mmap);
        cr_error_set(err, CR_ERR_IO, "Failed parsing Parquet footer metadata");
        return NULL;
    }

    /* Collect leaf columns (schema[0] is root) */
    size_t n_leaves = meta.n_schema > 0 ? (meta.n_schema - 1u) : 0u;
    size_t n_out_cols = opts.n_proj_cols > 0 ? opts.n_proj_cols : n_leaves;
    size_t *proj_schema_idx = (size_t *)calloc(n_out_cols, sizeof(size_t));
    size_t *proj_leaf_idx = (size_t *)calloc(n_out_cols, sizeof(size_t));
    if (!proj_schema_idx || !proj_leaf_idx) {
        free(proj_schema_idx);
        free(proj_leaf_idx);
        free_pq_meta(&meta);
        pq_release_file_buf(file_buf, file_len, is_mmap);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }

    if (opts.n_proj_cols > 0) {
        for (size_t p = 0; p < opts.n_proj_cols; p++) {
            bool found = false;
            for (size_t l = 0; l < n_leaves; l++) {
                if (meta.schema[1u + l].name &&
                    strcmp(meta.schema[1u + l].name, opts.proj_cols[p]) == 0) {
                    proj_schema_idx[p] = 1u + l;
                    proj_leaf_idx[p] = l;
                    found = true;
                    break;
                }
            }
            if (!found) {
                cr_error_set(err, CR_ERR_NOT_FOUND,
                             "Projected Parquet column '%s' not found",
                             opts.proj_cols[p]);
                free(proj_schema_idx);
                free(proj_leaf_idx);
                free_pq_meta(&meta);
                pq_release_file_buf(file_buf, file_len, is_mmap);
                return NULL;
            }
        }
    } else {
        for (size_t l = 0; l < n_leaves; l++) {
            proj_schema_idx[l] = 1u + l;
            proj_leaf_idx[l] = l;
        }
    }

    const CrExpr *rg_pred = exact_pred ? exact_pred : opts.pushdown_pred;
    bool *keep_rg = NULL;
    size_t n_rows = (size_t)meta.num_rows;
    if (rg_pred && meta.n_row_groups > 0) {
        keep_rg = (bool *)malloc(meta.n_row_groups * sizeof(bool));
        n_rows = 0;
        for (size_t rg = 0; rg < meta.n_row_groups; rg++) {
            keep_rg[rg] = rg_might_match_pred(&meta, rg, rg_pred);
            if (keep_rg[rg]) n_rows += (size_t)meta.row_groups[rg].num_rows;
        }
    }

    if (exact_pred && n_rows > 0 && n_out_cols > 0 && meta.n_row_groups > 0) {
        size_t n_kept = 0;
        for (size_t rg = 0; rg < meta.n_row_groups; rg++) {
            if (!keep_rg || keep_rg[rg]) n_kept++;
        }
        size_t *kept_rgs =
            (size_t *)malloc((n_kept ? n_kept : 1u) * sizeof(size_t));
        CrDType *col_dtypes = (CrDType *)malloc(n_out_cols * sizeof(CrDType));
        bool *col_nullable = (bool *)malloc(n_out_cols * sizeof(bool));
        PqFiltChunkOut *chunks = (PqFiltChunkOut *)calloc(
            n_kept ? n_kept : 1u, sizeof(PqFiltChunkOut));

        CrThreadPool *pool = cr_pool_global();
        size_t nt = cr_pool_num_threads(pool);
        if (nt == 0) nt = 1u;
        ZSTD_DCtx **zctxs = (ZSTD_DCtx **)calloc(nt, sizeof(ZSTD_DCtx *));
        CrTable **w_rg_tbls = (CrTable **)calloc(nt, sizeof(CrTable *));
        uint32_t **w_rg_sels = (uint32_t **)calloc(nt, sizeof(uint32_t *));
        CrArena *ca = (CrArena *)calloc(nt, sizeof(CrArena));
        CrArena *pa = (CrArena *)calloc(nt, sizeof(CrArena));
        CrArena *sa = (CrArena *)calloc(nt * n_out_cols, sizeof(CrArena));
        if (kept_rgs && col_dtypes && col_nullable && chunks && zctxs &&
            w_rg_tbls && w_rg_sels && ca && pa && sa) {
            size_t ki = 0;
            size_t max_rg_rows = 0;
            for (size_t rg = 0; rg < meta.n_row_groups; rg++) {
                if (!keep_rg || keep_rg[rg]) {
                    kept_rgs[ki++] = rg;
                    if ((size_t)meta.row_groups[rg].num_rows > max_rg_rows) {
                        max_rg_rows = (size_t)meta.row_groups[rg].num_rows;
                    }
                }
            }
            for (size_t c = 0; c < n_out_cols; c++) {
                const PqColSchema *sc = &meta.schema[proj_schema_idx[c]];
                CrDType dt = CR_TYPE_STR;
                switch (sc->pq_type) {
                    case PQ_BOOLEAN: dt = CR_TYPE_BOOL; break;
                    case PQ_INT32: dt = CR_TYPE_I32; break;
                    case PQ_INT64: dt = CR_TYPE_I64; break;
                    case PQ_FLOAT:
                    case PQ_DOUBLE: dt = CR_TYPE_F64; break;
                    default: dt = CR_TYPE_STR; break;
                }
                col_dtypes[c] = dt;
                col_nullable[c] = sc->repetition != 0;
            }
            for (size_t w = 0; w < nt; w++) {
                zctxs[w] = ZSTD_createDCtx();
                cr_arena_init(&ca[w], 65536u);
                cr_arena_init(&pa[w], 131072u);
                for (size_t c = 0; c < n_out_cols; c++) {
                    cr_arena_init(&sa[w * n_out_cols + c], 65536u);
                }
                w_rg_sels[w] =
                    (uint32_t *)malloc((max_rg_rows ? max_rg_rows : 1u) *
                                       sizeof(uint32_t));
                w_rg_tbls[w] = cr_table_create(n_out_cols);
                if (w_rg_tbls[w]) {
                    for (size_t c = 0; c < n_out_cols; c++) {
                        CrColumn col;
                        if (cr_column_init_uninit(
                                &col, meta.schema[proj_schema_idx[c]].name,
                                col_dtypes[c],
                                max_rg_rows ? max_rg_rows : 1u) == CR_OK) {
                            cr_table_add_column_move(w_rg_tbls[w], &col);
                        }
                    }
                }
            }

            PqReadFiltRgTask ftask = {.file_buf = file_buf,
                                      .file_len = file_len,
                                      .meta = &meta,
                                      .kept_rgs = kept_rgs,
                                      .n_kept = n_kept,
                                      .proj_schema_idx = proj_schema_idx,
                                      .proj_leaf_idx = proj_leaf_idx,
                                      .col_dtypes = col_dtypes,
                                      .col_nullable = col_nullable,
                                      .n_out_cols = n_out_cols,
                                      .exact_pred = exact_pred,
                                      .chunks = chunks,
                                      .worker_rg_tbls = w_rg_tbls,
                                      .worker_rg_sels = w_rg_sels,
                                      .worker_zctxs = zctxs,
                                      .worker_chunk_arenas = ca,
                                      .worker_page_arenas = pa,
                                      .worker_str_arenas = sa,
                                      .ok = true};
            cr_pool_parallel_for(pool, n_kept, 1u, read_pq_filtered_rg_worker,
                                 &ftask);

            CrTable *out = NULL;
            if (ftask.ok) {
                size_t total_out = 0;
                bool *out_has_null = (bool *)calloc(n_out_cols, sizeof(bool));
                size_t *chunk_offs = (size_t *)malloc(
                    (n_kept ? n_kept : 1u) * sizeof(size_t));
                for (size_t k = 0; k < n_kept; k++) {
                    if (chunk_offs) chunk_offs[k] = total_out;
                    total_out += chunks[k].n_rows;
                    if (chunks[k].tbl && out_has_null) {
                        for (size_t c = 0; c < n_out_cols; c++) {
                            if (chunks[k].tbl->cols[c].validity) {
                                out_has_null[c] = true;
                            }
                        }
                    }
                }
                out = cr_table_create(n_out_cols);
                if (out && out_has_null && chunk_offs) {
                    bool ok_init = true;
                    for (size_t c = 0; c < n_out_cols; c++) {
                        CrColumn col;
                        CrStatus cst =
                            (!out_has_null[c] && total_out > 0)
                                ? cr_column_init_uninit(
                                      &col,
                                      meta.schema[proj_schema_idx[c]].name,
                                      col_dtypes[c], total_out)
                                : cr_column_init(
                                      &col,
                                      meta.schema[proj_schema_idx[c]].name,
                                      col_dtypes[c], total_out);
                        if (cst != CR_OK) {
                            ok_init = false;
                            break;
                        }
                        col.len = total_out;
                        col.storage->len = total_out;
                        if (out_has_null[c]) cr_column_ensure_validity(&col);
                        if (col_dtypes[c] == CR_TYPE_STR) {
                            for (size_t w = 0; w < nt; w++) {
                                cr_arena_splice(&col.storage->str_arena,
                                                &sa[w * n_out_cols + c]);
                            }
                        }
                        cr_table_add_column_move(out, &col);
                    }
                    if (!ok_init) {
                        cr_table_release(out);
                        out = NULL;
                    } else if (total_out > 0) {
                        PqFiltCopyTask ctask = {.chunks = chunks,
                                                .chunk_offs = chunk_offs,
                                                .out_has_null = out_has_null,
                                                .n_out_cols = n_out_cols,
                                                .out = out};
                        cr_pool_parallel_for(pool, n_kept, 1u,
                                             pq_filt_copy_worker, &ctask);
                        for (size_t c = 0; c < n_out_cols; c++) {
                            if (!out_has_null[c]) continue;
                            CrColumn *dc = &out->cols[c];
                            size_t esz = cr_dtype_size(dc->dtype);
                            for (size_t k = 0; k < n_kept; k++) {
                                size_t nr = chunks[k].n_rows;
                                if (nr == 0 || !chunks[k].tbl) continue;
                                size_t off = chunk_offs[k];
                                const CrColumn *sc = &chunks[k].tbl->cols[c];
                                memcpy((uint8_t *)dc->data + off * esz,
                                       sc->data, nr * esz);
                                if (sc->validity && dc->validity) {
                                    for (size_t r = 0; r < nr; r++) {
                                        if (!cr_column_is_valid(sc, r)) {
                                            cr_column_set_null(dc, off + r,
                                                               true);
                                        }
                                    }
                                }
                            }
                        }
                        out->n_rows = total_out;
                    } else {
                        out->n_rows = 0;
                    }
                } else {
                    cr_table_release(out);
                    out = NULL;
                }
                free(chunk_offs);
                free(out_has_null);
            } else {
                cr_error_set(err, CR_ERR_IO, "Failed filtered Parquet scan");
            }

            for (size_t k = 0; k < n_kept; k++) cr_table_release(chunks[k].tbl);
            for (size_t w = 0; w < nt; w++) {
                cr_table_release(w_rg_tbls[w]);
                free(w_rg_sels[w]);
                if (zctxs[w]) ZSTD_freeDCtx(zctxs[w]);
                cr_arena_destroy(&ca[w]);
                cr_arena_destroy(&pa[w]);
                for (size_t c = 0; c < n_out_cols; c++) {
                    cr_arena_destroy(&sa[w * n_out_cols + c]);
                }
            }
            free(w_rg_tbls);
            free(w_rg_sels);
            free(kept_rgs);
            free(col_dtypes);
            free(col_nullable);
            free(chunks);
            free(zctxs);
            free(ca);
            free(pa);
            free(sa);
            free(keep_rg);
            free(proj_schema_idx);
            free(proj_leaf_idx);
            free_pq_meta(&meta);
            pq_release_file_buf(file_buf, file_len, is_mmap);
            return out;
        }
        free(w_rg_tbls);
        free(w_rg_sels);
        free(kept_rgs);
        free(col_dtypes);
        free(col_nullable);
        free(chunks);
        free(zctxs);
        free(ca);
        free(pa);
        free(sa);
    }

    CrTable *tbl = cr_table_create(n_out_cols);
    if (!tbl) {
        free(keep_rg);
        free(proj_schema_idx);
        free(proj_leaf_idx);
        free_pq_meta(&meta);
        pq_release_file_buf(file_buf, file_len, is_mmap);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }

    bool any_validity = false;
    for (size_t c = 0; c < n_out_cols; c++) {
        const PqColSchema *sc = &meta.schema[proj_schema_idx[c]];
        CrDType dt = CR_TYPE_STR;
        switch (sc->pq_type) {
            case PQ_BOOLEAN: dt = CR_TYPE_BOOL; break;
            case PQ_INT32: dt = CR_TYPE_I32; break;
            case PQ_INT64: dt = CR_TYPE_I64; break;
            case PQ_FLOAT:
            case PQ_DOUBLE: dt = CR_TYPE_F64; break;
            default: dt = CR_TYPE_STR; break;
        }
        bool might_have_nulls = false;
        if (sc->repetition != 0) {
            size_t lidx = proj_leaf_idx[c];
            for (size_t rg = 0; rg < meta.n_row_groups; rg++) {
                if (keep_rg && !keep_rg[rg]) continue;
                const PqChunkMeta *cm = &meta.row_groups[rg].cols[lidx];
                if (!cm->has_null_count || cm->null_count > 0) {
                    might_have_nulls = true;
                    break;
                }
            }
        }
        CrColumn col;
        CrStatus cst = (!might_have_nulls && n_rows > 0)
                           ? cr_column_init_uninit(&col, sc->name, dt, n_rows)
                           : cr_column_init(&col, sc->name, dt, n_rows);
        if (cst != CR_OK) {
            cr_table_release(tbl);
            free(keep_rg);
            free(proj_schema_idx);
            free(proj_leaf_idx);
            free_pq_meta(&meta);
            pq_release_file_buf(file_buf, file_len, is_mmap);
            cr_error_set(err, CR_ERR_OOM, "Out of memory");
            return NULL;
        }
        col.len = n_rows;
        col.storage->len = n_rows;
        if (might_have_nulls) {
            cr_column_ensure_validity(&col);
            any_validity = true;
        }
        cr_table_add_column_move(tbl, &col);
    }

    if (n_rows > 0 && n_out_cols > 0) {
        size_t n_kept = 0;
        bool all_mult64 = true;
        size_t kept_seen = 0;
        size_t total_kept = 0;
        for (size_t rg = 0; rg < meta.n_row_groups; rg++) {
            if (!keep_rg || keep_rg[rg]) total_kept++;
        }
        for (size_t rg = 0; rg < meta.n_row_groups; rg++) {
            if (keep_rg && !keep_rg[rg]) continue;
            n_kept++;
            kept_seen++;
            if (kept_seen < total_kept &&
                ((size_t)meta.row_groups[rg].num_rows % 64u) != 0u) {
                all_mult64 = false;
            }
        }
        bool use_rg_jobs =
            (n_kept > 1u) && (!any_validity || all_mult64);
        if (use_rg_jobs) {
            CrThreadPool *pool = cr_pool_global();
            size_t nt = cr_pool_num_threads(pool);
            if (nt == 0) nt = 1u;
            size_t *kept_rgs = (size_t *)malloc(n_kept * sizeof(size_t));
            size_t *kept_offs = (size_t *)malloc(n_kept * sizeof(size_t));
            size_t max_jobs = n_kept * n_out_cols;
            PqRgColJob *jobs = (PqRgColJob *)malloc(max_jobs * sizeof(PqRgColJob));
            ZSTD_DCtx **zctxs = (ZSTD_DCtx **)calloc(nt, sizeof(ZSTD_DCtx *));
            CrArena *ca = (CrArena *)calloc(nt, sizeof(CrArena));
            CrArena *pa = (CrArena *)calloc(nt, sizeof(CrArena));
            CrArena *sa = (CrArena *)calloc(nt * n_out_cols, sizeof(CrArena));
            if (kept_rgs && kept_offs && jobs && zctxs && ca && pa && sa) {
                for (size_t w = 0; w < nt; w++) {
                    zctxs[w] = ZSTD_createDCtx();
                    cr_arena_init(&ca[w], 65536u);
                    cr_arena_init(&pa[w], 131072u);
                    for (size_t c = 0; c < n_out_cols; c++) {
                        cr_arena_init(&sa[w * n_out_cols + c], 65536u);
                    }
                }
                size_t ki = 0;
                size_t row_off = 0;
                for (size_t rg = 0; rg < meta.n_row_groups; rg++) {
                    if (keep_rg && !keep_rg[rg]) continue;
                    kept_rgs[ki] = rg;
                    kept_offs[ki] = row_off;
                    ki++;
                    row_off += (size_t)meta.row_groups[rg].num_rows;
                }
                size_t str_batch =
                    (n_kept > nt * 12u)
                        ? ((n_kept + nt * 12u - 1u) / (nt * 12u))
                        : 1u;
                size_t num_batch = (n_kept >= nt * 4u) ? 4u : 1u;
                size_t ji = 0;
                /* Heavy-first scheduling: emit string column chunks before fixed-width numeric chunks */
                for (size_t k = 0; k < n_kept; k += str_batch) {
                    size_t kend = (k + str_batch <= n_kept) ? (k + str_batch) : n_kept;
                    for (size_t c = 0; c < n_out_cols; c++) {
                        if (tbl->cols[c].dtype == CR_TYPE_STR) {
                            jobs[ji++] = (PqRgColJob){
                                .k_start = k, .k_end = kend, .col_idx = c};
                        }
                    }
                }
                for (size_t c = 0; c < n_out_cols; c++) {
                    if (tbl->cols[c].dtype == CR_TYPE_STR) continue;
                    for (size_t k = 0; k < n_kept; k += num_batch) {
                        size_t kend =
                            (k + num_batch <= n_kept) ? (k + num_batch) : n_kept;
                        jobs[ji++] = (PqRgColJob){
                            .k_start = k, .k_end = kend, .col_idx = c};
                    }
                }
                PqReadRgColTask jtask = {.file_buf = file_buf,
                                         .file_len = file_len,
                                         .meta = &meta,
                                         .kept_rgs = kept_rgs,
                                         .kept_offs = kept_offs,
                                         .proj_schema_idx = proj_schema_idx,
                                         .proj_leaf_idx = proj_leaf_idx,
                                         .jobs = jobs,
                                         .worker_zctxs = zctxs,
                                         .worker_chunk_arenas = ca,
                                         .worker_page_arenas = pa,
                                         .worker_str_arenas = sa,
                                         .n_out_cols = n_out_cols,
                                         .tbl = tbl,
                                         .ok = true};
                cr_pool_parallel_for(pool, ji, 1u, read_pq_rg_col_worker,
                                     &jtask);
                for (size_t c = 0; c < n_out_cols; c++) {
                    for (size_t w = 0; w < nt; w++) {
                        if (jtask.ok && tbl->cols[c].dtype == CR_TYPE_STR) {
                            cr_arena_splice(&tbl->cols[c].storage->str_arena,
                                            &sa[w * n_out_cols + c]);
                        } else {
                            cr_arena_destroy(&sa[w * n_out_cols + c]);
                        }
                    }
                }
                for (size_t w = 0; w < nt; w++) {
                    if (zctxs[w]) ZSTD_freeDCtx(zctxs[w]);
                    cr_arena_destroy(&ca[w]);
                    cr_arena_destroy(&pa[w]);
                }
                if (!jtask.ok) {
                    cr_table_release(tbl);
                    tbl = NULL;
                    cr_error_set(err, CR_ERR_IO,
                                 "Failed decoding Parquet pages");
                }
            } else {
                use_rg_jobs = false;
            }
            free(kept_rgs);
            free(kept_offs);
            free(jobs);
            free(zctxs);
            free(ca);
            free(pa);
            free(sa);
        }
        if (!use_rg_jobs) {
            PqReadColTask rtask = {.file_buf = file_buf,
                                   .file_len = file_len,
                                   .meta = &meta,
                                   .keep_rg = keep_rg,
                                   .proj_schema_idx = proj_schema_idx,
                                   .proj_leaf_idx = proj_leaf_idx,
                                   .tbl = tbl,
                                   .ok = true};
            cr_pool_parallel_for(cr_pool_global(), n_out_cols, 1u,
                                 read_pq_col_worker, &rtask);
            if (!rtask.ok) {
                cr_table_release(tbl);
                tbl = NULL;
                cr_error_set(err, CR_ERR_IO, "Failed decoding Parquet pages");
            }
        }
    }

    free(keep_rg);

    free(proj_schema_idx);
    free(proj_leaf_idx);
    free_pq_meta(&meta);
    pq_release_file_buf(file_buf, file_len, is_mmap);
    return tbl;
}

CrTable *cr_io_read_parquet(const char *path, CrParquetReadOpts opts,
                            CrError *err) {
    return read_parquet_internal(path, opts, NULL, err);
}

CrTable *cr_io_read_parquet_filtered(const char *path, CrParquetReadOpts opts,
                                     const CrExpr *exact_pred, CrError *err) {
    return read_parquet_internal(path, opts, exact_pred, err);
}
