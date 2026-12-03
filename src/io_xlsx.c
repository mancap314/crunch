#define _POSIX_C_SOURCE 200809L
#include "crunch/io.h"

#include <ctype.h>
#include <expat.h>
#include <minizip/unzip.h>
#include <minizip/zip.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- XML escaping & cell reference helpers ---- */

static void col_idx_to_letters(size_t col, char *out, size_t cap) {
    char tmp[16];
    size_t len = 0;
    size_t c = col + 1u;
    while (c > 0 && len < sizeof(tmp)) {
        size_t rem = (c - 1u) % 26u;
        tmp[len++] = (char)('A' + rem);
        c = (c - 1u) / 26u;
    }
    size_t pos = 0;
    while (len > 0 && pos + 1u < cap) {
        out[pos++] = tmp[--len];
    }
    out[pos] = '\0';
}

static size_t cell_ref_to_col_idx(const char *ref) {
    size_t col = 0;
    for (size_t i = 0; ref[i] && isalpha((unsigned char)ref[i]); i++) {
        col = col * 26u + (size_t)(toupper((unsigned char)ref[i]) - 'A' + 1);
    }
    return col > 0 ? (col - 1u) : 0u;
}

static size_t cell_ref_to_row_idx(const char *ref) {
    size_t i = 0;
    while (ref[i] && !isdigit((unsigned char)ref[i])) i++;
    if (!ref[i]) return 0u;
    size_t r = (size_t)strtoull(ref + i, NULL, 10);
    return r > 0 ? (r - 1u) : 0u;
}

typedef struct XlsxBuf {
    char *data;
    size_t len;
    size_t cap;
} XlsxBuf;

static bool xb_ensure(XlsxBuf *b, size_t extra) {
    if (b->len + extra <= b->cap) return true;
    size_t nc = b->cap ? b->cap * 2u : 65536u;
    while (nc < b->len + extra) nc *= 2u;
    char *nb = (char *)realloc(b->data, nc);
    if (!nb) return false;
    b->data = nb;
    b->cap = nc;
    return true;
}

static bool xb_puts(XlsxBuf *b, const char *s, size_t n) {
    if (!xb_ensure(b, n)) return false;
    memcpy(b->data + b->len, s, n);
    b->len += n;
    return true;
}

static bool xb_cstr(XlsxBuf *b, const char *s) {
    return xb_puts(b, s, strlen(s));
}

static bool xb_escape_xml(XlsxBuf *b, const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char ch = s[i];
        if (ch == '&') {
            if (!xb_cstr(b, "&amp;")) return false;
        } else if (ch == '<') {
            if (!xb_cstr(b, "&lt;")) return false;
        } else if (ch == '>') {
            if (!xb_cstr(b, "&gt;")) return false;
        } else if (ch == '"') {
            if (!xb_cstr(b, "&quot;")) return false;
        } else if (ch == '\'') {
            if (!xb_cstr(b, "&apos;")) return false;
        } else {
            if (!xb_puts(b, &ch, 1u)) return false;
        }
    }
    return true;
}

static bool zip_write_entry(zipFile zf, const char *entry_name, const void *buf,
                            size_t len) {
    zip_fileinfo zi;
    memset(&zi, 0, sizeof(zi));
    if (zipOpenNewFileInZip(zf, entry_name, &zi, NULL, 0, NULL, 0, NULL,
                            Z_DEFLATED, Z_DEFAULT_COMPRESSION) != ZIP_OK) {
        return false;
    }
    bool ok = true;
    if (len > 0) {
        if (zipWriteInFileInZip(zf, buf, (unsigned int)len) != ZIP_OK) {
            ok = false;
        }
    }
    if (zipCloseFileInZip(zf) != ZIP_OK) ok = false;
    return ok;
}

CrStatus cr_io_write_xlsx(const CrTable *tbl, const char *path,
                          const char *sheet_name, CrError *err) {
    if (!tbl || !path) {
        cr_error_set(err, CR_ERR_INVALID_ARG, "Invalid xlsx write args");
        return CR_ERR_INVALID_ARG;
    }
    const char *sname = (sheet_name && sheet_name[0]) ? sheet_name : "Sheet1";

    zipFile zf = zipOpen64(path, APPEND_STATUS_CREATE);
    if (!zf) {
        cr_error_set(err, CR_ERR_IO, "Failed to create xlsx '%s'", path);
        return CR_ERR_IO;
    }

    static const char content_types[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
        "<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\">"
        "<Default Extension=\"rels\" ContentType=\"application/vnd.openxmlformats-package.relationships+xml\"/>"
        "<Default Extension=\"xml\" ContentType=\"application/xml\"/>"
        "<Override PartName=\"/xl/workbook.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml\"/>"
        "<Override PartName=\"/xl/worksheets/sheet1.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml\"/>"
        "</Types>";

    static const char root_rels[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
        "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
        "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" Target=\"xl/workbook.xml\"/>"
        "</Relationships>";

    static const char wb_rels[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
        "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
        "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet\" Target=\"worksheets/sheet1.xml\"/>"
        "</Relationships>";

    XlsxBuf wb = {0};
    xb_cstr(&wb,
            "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
            "<workbook xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\" "
            "xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\">"
            "<sheets><sheet name=\"");
    xb_escape_xml(&wb, sname, strlen(sname));
    xb_cstr(&wb, "\" sheetId=\"1\" r:id=\"rId1\"/></sheets></workbook>");

    bool ok = zip_write_entry(zf, "[Content_Types].xml", content_types,
                              sizeof(content_types) - 1u) &&
              zip_write_entry(zf, "_rels/.rels", root_rels,
                              sizeof(root_rels) - 1u) &&
              zip_write_entry(zf, "xl/workbook.xml", wb.data, wb.len) &&
              zip_write_entry(zf, "xl/_rels/workbook.xml.rels", wb_rels,
                              sizeof(wb_rels) - 1u);
    free(wb.data);
    if (!ok) {
        zipClose(zf, NULL);
        cr_error_set(err, CR_ERR_IO, "Failed writing xlsx metadata");
        return CR_ERR_IO;
    }

    zip_fileinfo zi;
    memset(&zi, 0, sizeof(zi));
    if (zipOpenNewFileInZip(zf, "xl/worksheets/sheet1.xml", &zi, NULL, 0, NULL,
                            0, NULL, Z_DEFLATED,
                            Z_DEFAULT_COMPRESSION) != ZIP_OK) {
        zipClose(zf, NULL);
        cr_error_set(err, CR_ERR_IO, "Failed opening worksheet entry");
        return CR_ERR_IO;
    }

    XlsxBuf rowbuf = {0};
    xb_cstr(&rowbuf,
            "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
            "<worksheet xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\">"
            "<sheetData>");

    /* Header row (row 1) */
    xb_cstr(&rowbuf, "<row r=\"1\">");
    for (size_t c = 0; c < tbl->n_cols; c++) {
        char col_let[16];
        col_idx_to_letters(c, col_let, sizeof(col_let));
        char head_tag[64];
        snprintf(head_tag, sizeof(head_tag),
                 "<c r=\"%s1\" t=\"inlineStr\"><is><t>", col_let);
        xb_cstr(&rowbuf, head_tag);
        xb_escape_xml(&rowbuf, tbl->cols[c].name, strlen(tbl->cols[c].name));
        xb_cstr(&rowbuf, "</t></is></c>");
    }
    xb_cstr(&rowbuf, "</row>");

    /* Data rows (row r + 2) */
    for (size_t r = 0; r < tbl->n_rows; r++) {
        char rtag[32];
        snprintf(rtag, sizeof(rtag), "<row r=\"%zu\">", r + 2u);
        xb_cstr(&rowbuf, rtag);
        for (size_t c = 0; c < tbl->n_cols; c++) {
            const CrColumn *col = &tbl->cols[c];
            if (!cr_column_is_valid(col, r)) continue;
            char col_let[16];
            col_idx_to_letters(c, col_let, sizeof(col_let));
            char cell[128];

            if (col->dtype == CR_TYPE_STR || col->dtype == CR_TYPE_DICT) {
                CrStringView sv = cr_column_get_sv(col, r);
                snprintf(cell, sizeof(cell),
                         "<c r=\"%s%zu\" t=\"inlineStr\"><is><t>", col_let,
                         r + 2u);
                xb_cstr(&rowbuf, cell);
                xb_escape_xml(&rowbuf, cr_sv_ptr(&sv), sv.len);
                xb_cstr(&rowbuf, "</t></is></c>");
            } else if (col->dtype == CR_TYPE_BOOL) {
                snprintf(cell, sizeof(cell), "<c r=\"%s%zu\" t=\"b\"><v>%d</v></c>",
                         col_let, r + 2u,
                         ((const uint8_t *)col->data)[r] ? 1 : 0);
                xb_cstr(&rowbuf, cell);
            } else if (col->dtype == CR_TYPE_I64 ||
                       col->dtype == CR_TYPE_TIMESTAMP_US) {
                snprintf(cell, sizeof(cell), "<c r=\"%s%zu\"><v>%lld</v></c>",
                         col_let, r + 2u,
                         (long long)((const int64_t *)col->data)[r]);
                xb_cstr(&rowbuf, cell);
            } else if (col->dtype == CR_TYPE_I32 ||
                       col->dtype == CR_TYPE_DATE32) {
                snprintf(cell, sizeof(cell), "<c r=\"%s%zu\"><v>%d</v></c>",
                         col_let, r + 2u, ((const int32_t *)col->data)[r]);
                xb_cstr(&rowbuf, cell);
            } else if (col->dtype == CR_TYPE_F64) {
                snprintf(cell, sizeof(cell), "<c r=\"%s%zu\"><v>%.15g</v></c>",
                         col_let, r + 2u, ((const double *)col->data)[r]);
                xb_cstr(&rowbuf, cell);
            }
        }
        xb_cstr(&rowbuf, "</row>");

        if (rowbuf.len >= 65536u) {
            if (zipWriteInFileInZip(zf, rowbuf.data,
                                    (unsigned int)rowbuf.len) != ZIP_OK) {
                ok = false;
                break;
            }
            rowbuf.len = 0;
        }
    }

    xb_cstr(&rowbuf, "</sheetData></worksheet>");
    if (ok && rowbuf.len > 0) {
        if (zipWriteInFileInZip(zf, rowbuf.data, (unsigned int)rowbuf.len) !=
            ZIP_OK) {
            ok = false;
        }
    }
    free(rowbuf.data);
    if (zipCloseFileInZip(zf) != ZIP_OK) ok = false;
    if (zipClose(zf, NULL) != ZIP_OK) ok = false;

    if (!ok) {
        cr_error_set(err, CR_ERR_IO, "Failed writing worksheet data");
        return CR_ERR_IO;
    }
    return CR_OK;
}

/* ---- Reading .xlsx via unzOpen64 + Expat SAX ---- */

typedef bool (*XlsxStreamHandler)(const char *chunk, int len, int is_final,
                                  void *ctx);

static bool stream_zip_entry(unzFile uf, const char *entry_name,
                             XML_Parser parser, bool *found_out) {
    if (unzLocateFile(uf, entry_name, 0) != UNZ_OK) {
        if (found_out) *found_out = false;
        return false;
    }
    if (found_out) *found_out = true;
    if (unzOpenCurrentFile(uf) != UNZ_OK) return false;

    char buf[65536];
    int n;
    bool ok = true;
    while ((n = unzReadCurrentFile(uf, buf, sizeof(buf))) > 0) {
        if (XML_Parse(parser, buf, n, 0) == XML_STATUS_ERROR) {
            ok = false;
            break;
        }
    }
    if (n < 0) ok = false;
    if (ok && XML_Parse(parser, "", 0, 1) == XML_STATUS_ERROR) {
        ok = false;
    }
    unzCloseCurrentFile(uf);
    return ok;
}

/* 1) workbook.xml parser */
typedef struct WbParserCtx {
    const char *target_sheet;
    char rid[128];
    bool found;
} WbParserCtx;

static void XMLCALL wb_start(void *ud, const XML_Char *name,
                             const XML_Char **atts) {
    WbParserCtx *c = (WbParserCtx *)ud;
    if (strcmp(name, "sheet") != 0 &&
        !strstr(name, ":sheet")) {
        return;
    }
    const char *sname = NULL;
    const char *srid = NULL;
    for (int i = 0; atts[i]; i += 2) {
        if (strcmp(atts[i], "name") == 0) sname = atts[i + 1];
        else if (strcmp(atts[i], "r:id") == 0 ||
                 strstr(atts[i], ":id") != NULL) {
            srid = atts[i + 1];
        }
    }
    if (!srid) return;
    if (!c->found && (!c->target_sheet || (sname && strcmp(sname, c->target_sheet) == 0))) {
        snprintf(c->rid, sizeof(c->rid), "%s", srid);
        c->found = true;
    }
}

/* 2) workbook.xml.rels parser */
typedef struct RelsParserCtx {
    const char *target_rid;
    char target_path[512];
    bool found;
} RelsParserCtx;

static void XMLCALL rels_start(void *ud, const XML_Char *name,
                               const XML_Char **atts) {
    RelsParserCtx *c = (RelsParserCtx *)ud;
    if (strcmp(name, "Relationship") != 0) return;
    const char *id = NULL, *target = NULL;
    for (int i = 0; atts[i]; i += 2) {
        if (strcmp(atts[i], "Id") == 0) id = atts[i + 1];
        else if (strcmp(atts[i], "Target") == 0) target = atts[i + 1];
    }
    if (id && target && strcmp(id, c->target_rid) == 0) {
        if (target[0] == '/') {
            snprintf(c->target_path, sizeof(c->target_path), "%s", target + 1);
        } else if (strncmp(target, "xl/", 3u) == 0) {
            snprintf(c->target_path, sizeof(c->target_path), "%s", target);
        } else {
            snprintf(c->target_path, sizeof(c->target_path), "xl/%s", target);
        }
        c->found = true;
    }
}

/* 3) sharedStrings.xml parser */
typedef struct SstCtx {
    CrArena arena;
    char **strings;
    size_t count;
    size_t cap;
    bool in_si;
    bool in_t;
    XlsxBuf cur;
} SstCtx;

static void XMLCALL sst_start(void *ud, const XML_Char *name,
                              const XML_Char **atts) {
    (void)atts;
    SstCtx *c = (SstCtx *)ud;
    if (strcmp(name, "si") == 0) {
        c->in_si = true;
        c->cur.len = 0;
    } else if (c->in_si && strcmp(name, "t") == 0) {
        c->in_t = true;
    }
}

static void XMLCALL sst_char(void *ud, const XML_Char *s, int len) {
    SstCtx *c = (SstCtx *)ud;
    if (c->in_t && len > 0) {
        xb_puts(&c->cur, s, (size_t)len);
    }
}

static void XMLCALL sst_end(void *ud, const XML_Char *name) {
    SstCtx *c = (SstCtx *)ud;
    if (strcmp(name, "t") == 0) {
        c->in_t = false;
    } else if (strcmp(name, "si") == 0) {
        c->in_si = false;
        if (c->count == c->cap) {
            size_t nc = c->cap ? c->cap * 2u : 256u;
            char **ns = (char **)realloc(c->strings, nc * sizeof(char *));
            if (ns) {
                c->strings = ns;
                c->cap = nc;
            }
        }
        if (c->count < c->cap) {
            c->strings[c->count++] =
                cr_arena_strdup(&c->arena, c->cur.data ? c->cur.data : "",
                                c->cur.len);
        }
        c->cur.len = 0;
    }
}

/* 4) sheetN.xml parser storing parsed cells in a dynamic grid */
typedef enum XlsxCellType {
    XCELL_EMPTY = 0,
    XCELL_NUM,
    XCELL_STR,
    XCELL_BOOL
} XlsxCellType;

typedef struct XlsxCell {
    XlsxCellType kind;
    double num;
    bool bval;
    char *str;
} XlsxCell;

typedef struct SheetCtx {
    const SstCtx *sst;
    CrArena arena;
    XlsxCell **rows;
    size_t *row_cols;
    size_t n_rows;
    size_t cap_rows;
    size_t max_cols;

    bool in_row;
    size_t cur_row;
    bool in_c;
    size_t cur_col;
    char cell_type[16]; /* "s", "b", "inlineStr", "str", "e", "" */
    bool in_v;
    bool in_t;
    XlsxBuf val_buf;
} SheetCtx;

static void ensure_sheet_row(SheetCtx *sc, size_t r, size_t c) {
    if (r >= sc->cap_rows) {
        size_t nc = sc->cap_rows ? sc->cap_rows * 2u : 256u;
        while (nc <= r) nc *= 2u;
        XlsxCell **nr =
            (XlsxCell **)realloc(sc->rows, nc * sizeof(XlsxCell *));
        size_t *nrc = (size_t *)realloc(sc->row_cols, nc * sizeof(size_t));
        if (!nr || !nrc) return;
        memset(nr + sc->cap_rows, 0,
               (nc - sc->cap_rows) * sizeof(XlsxCell *));
        memset(nrc + sc->cap_rows, 0,
               (nc - sc->cap_rows) * sizeof(size_t));
        sc->rows = nr;
        sc->row_cols = nrc;
        sc->cap_rows = nc;
    }
    if (r >= sc->n_rows) sc->n_rows = r + 1u;
    if (c >= sc->row_cols[r]) {
        size_t old_c = sc->row_cols[r];
        size_t new_c = c + 1u;
        XlsxCell *ncells =
            (XlsxCell *)realloc(sc->rows[r], new_c * sizeof(XlsxCell));
        if (!ncells) return;
        memset(ncells + old_c, 0, (new_c - old_c) * sizeof(XlsxCell));
        sc->rows[r] = ncells;
        sc->row_cols[r] = new_c;
    }
    if (c + 1u > sc->max_cols) sc->max_cols = c + 1u;
}

static void XMLCALL sheet_start(void *ud, const XML_Char *name,
                                const XML_Char **atts) {
    SheetCtx *sc = (SheetCtx *)ud;
    if (strcmp(name, "row") == 0) {
        sc->in_row = true;
        sc->cur_row = sc->n_rows;
        for (int i = 0; atts[i]; i += 2) {
            if (strcmp(atts[i], "r") == 0) {
                size_t r = (size_t)strtoull(atts[i + 1], NULL, 10);
                if (r > 0) sc->cur_row = r - 1u;
            }
        }
    } else if (sc->in_row && strcmp(name, "c") == 0) {
        sc->in_c = true;
        sc->cell_type[0] = '\0';
        sc->cur_col = (sc->cur_row < sc->n_rows) ? sc->row_cols[sc->cur_row] : 0u;
        sc->val_buf.len = 0;
        for (int i = 0; atts[i]; i += 2) {
            if (strcmp(atts[i], "r") == 0) {
                sc->cur_col = cell_ref_to_col_idx(atts[i + 1]);
                size_t rr = cell_ref_to_row_idx(atts[i + 1]);
                if (rr > 0 || isdigit((unsigned char)atts[i + 1][1])) {
                    sc->cur_row = rr;
                }
            } else if (strcmp(atts[i], "t") == 0) {
                snprintf(sc->cell_type, sizeof(sc->cell_type), "%s",
                         atts[i + 1]);
            }
        }
    } else if (sc->in_c && strcmp(name, "v") == 0) {
        sc->in_v = true;
        sc->val_buf.len = 0;
    } else if (sc->in_c && strcmp(name, "t") == 0) {
        sc->in_t = true;
    }
}

static void XMLCALL sheet_char(void *ud, const XML_Char *s, int len) {
    SheetCtx *sc = (SheetCtx *)ud;
    if ((sc->in_v || sc->in_t) && len > 0) {
        xb_puts(&sc->val_buf, s, (size_t)len);
    }
}

static void XMLCALL sheet_end(void *ud, const XML_Char *name) {
    SheetCtx *sc = (SheetCtx *)ud;
    if (strcmp(name, "v") == 0) {
        sc->in_v = false;
    } else if (strcmp(name, "t") == 0) {
        sc->in_t = false;
    } else if (strcmp(name, "c") == 0) {
        if (sc->in_c && sc->val_buf.len > 0) {
            xb_puts(&sc->val_buf, "\0", 1u);
            const char *txt = sc->val_buf.data;
            size_t len = sc->val_buf.len - 1u;

            ensure_sheet_row(sc, sc->cur_row, sc->cur_col);
            XlsxCell *cell = &sc->rows[sc->cur_row][sc->cur_col];

            if (strcmp(sc->cell_type, "s") == 0) {
                size_t idx = (size_t)strtoull(txt, NULL, 10);
                if (sc->sst && idx < sc->sst->count) {
                    cell->kind = XCELL_STR;
                    cell->str = sc->sst->strings[idx];
                }
            } else if (strcmp(sc->cell_type, "inlineStr") == 0 ||
                       strcmp(sc->cell_type, "str") == 0) {
                cell->kind = XCELL_STR;
                cell->str = cr_arena_strdup(&sc->arena, txt, len);
            } else if (strcmp(sc->cell_type, "b") == 0) {
                cell->kind = XCELL_BOOL;
                cell->bval = (txt[0] == '1' || txt[0] == 't' || txt[0] == 'T');
            } else if (strcmp(sc->cell_type, "e") == 0) {
                cell->kind = XCELL_EMPTY;
            } else {
                cell->kind = XCELL_NUM;
                cell->num = strtod(txt, NULL);
            }
        }
        sc->in_c = false;
    } else if (strcmp(name, "row") == 0) {
        sc->in_row = false;
    }
}

CrTable *cr_io_read_xlsx(const char *path, const char *sheet_name,
                         bool no_header, CrError *err) {
    if (!path) {
        cr_error_set(err, CR_ERR_INVALID_ARG, "Invalid xlsx path");
        return NULL;
    }

    unzFile uf = unzOpen64(path);
    if (!uf) {
        cr_error_set(err, CR_ERR_IO, "Failed to open xlsx '%s'", path);
        return NULL;
    }

    /* 1. Locate sheet rId in xl/workbook.xml */
    WbParserCtx wb_ctx;
    memset(&wb_ctx, 0, sizeof(wb_ctx));
    wb_ctx.target_sheet = sheet_name;
    XML_Parser p_wb = XML_ParserCreate(NULL);
    XML_SetUserData(p_wb, &wb_ctx);
    XML_SetElementHandler(p_wb, wb_start, NULL);
    bool wb_found = false;
    bool wb_ok = stream_zip_entry(uf, "xl/workbook.xml", p_wb, &wb_found);
    XML_ParserFree(p_wb);
    if (!wb_found || !wb_ok || !wb_ctx.found) {
        unzClose(uf);
        cr_error_set(err, CR_ERR_NOT_FOUND,
                     "Sheet '%s' not found in '%s'",
                     sheet_name ? sheet_name : "(first)", path);
        return NULL;
    }

    /* 2. Resolve rId -> worksheet path in xl/_rels/workbook.xml.rels */
    RelsParserCtx rel_ctx;
    memset(&rel_ctx, 0, sizeof(rel_ctx));
    rel_ctx.target_rid = wb_ctx.rid;
    XML_Parser p_rel = XML_ParserCreate(NULL);
    XML_SetUserData(p_rel, &rel_ctx);
    XML_SetElementHandler(p_rel, rels_start, NULL);
    bool rel_found = false;
    bool rel_ok =
        stream_zip_entry(uf, "xl/_rels/workbook.xml.rels", p_rel, &rel_found);
    XML_ParserFree(p_rel);
    if (!rel_found || !rel_ok || !rel_ctx.found) {
        unzClose(uf);
        cr_error_set(err, CR_ERR_IO, "Failed resolving sheet path in '%s'",
                     path);
        return NULL;
    }

    /* 3. Optional sharedStrings.xml */
    SstCtx sst;
    memset(&sst, 0, sizeof(sst));
    cr_arena_init(&sst.arena, 65536u);
    XML_Parser p_sst = XML_ParserCreate(NULL);
    XML_SetUserData(p_sst, &sst);
    XML_SetElementHandler(p_sst, sst_start, sst_end);
    XML_SetCharacterDataHandler(p_sst, sst_char);
    bool sst_found = false;
    (void)stream_zip_entry(uf, "xl/sharedStrings.xml", p_sst, &sst_found);
    XML_ParserFree(p_sst);
    free(sst.cur.data);

    /* 4. Stream target sheet XML */
    SheetCtx sc;
    memset(&sc, 0, sizeof(sc));
    sc.sst = &sst;
    cr_arena_init(&sc.arena, 65536u);
    XML_Parser p_sh = XML_ParserCreate(NULL);
    XML_SetUserData(p_sh, &sc);
    XML_SetElementHandler(p_sh, sheet_start, sheet_end);
    XML_SetCharacterDataHandler(p_sh, sheet_char);
    bool sh_found = false;
    bool sh_ok = stream_zip_entry(uf, rel_ctx.target_path, p_sh, &sh_found);
    XML_ParserFree(p_sh);
    free(sc.val_buf.data);
    unzClose(uf);

    if (!sh_found || !sh_ok) {
        for (size_t r = 0; r < sc.cap_rows; r++) free(sc.rows[r]);
        free(sc.rows);
        free(sc.row_cols);
        cr_arena_destroy(&sc.arena);
        free(sst.strings);
        cr_arena_destroy(&sst.arena);
        cr_error_set(err, CR_ERR_IO, "Failed parsing worksheet '%s'",
                     rel_ctx.target_path);
        return NULL;
    }

    if (sc.n_rows == 0 || sc.max_cols == 0) {
        for (size_t r = 0; r < sc.cap_rows; r++) free(sc.rows[r]);
        free(sc.rows);
        free(sc.row_cols);
        cr_arena_destroy(&sc.arena);
        free(sst.strings);
        cr_arena_destroy(&sst.arena);
        return cr_table_create(4u);
    }

    size_t data_start = no_header ? 0u : 1u;
    size_t n_data_rows =
        (sc.n_rows > data_start) ? (sc.n_rows - data_start) : 0u;
    size_t n_cols = sc.max_cols;

    CrTable *tbl = cr_table_create(n_cols);
    if (!tbl) {
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        goto cleanup;
    }

    for (size_t c = 0; c < n_cols; c++) {
        char col_name_buf[64];
        const char *cname = NULL;
        if (!no_header && c < sc.row_cols[0] &&
            sc.rows[0][c].kind == XCELL_STR && sc.rows[0][c].str) {
            cname = sc.rows[0][c].str;
        } else if (!no_header && c < sc.row_cols[0] &&
                   sc.rows[0][c].kind == XCELL_NUM) {
            snprintf(col_name_buf, sizeof(col_name_buf), "%g",
                     sc.rows[0][c].num);
            cname = col_name_buf;
        } else {
            snprintf(col_name_buf, sizeof(col_name_buf), "V%zu", c + 1u);
            cname = col_name_buf;
        }

        /* Infer column dtype */
        bool saw_str = false, saw_num = false, saw_nonint = false,
             saw_bool = false;
        for (size_t r = 0; r < n_data_rows; r++) {
            size_t sr = data_start + r;
            if (c >= sc.row_cols[sr]) continue;
            XlsxCell *cell = &sc.rows[sr][c];
            if (cell->kind == XCELL_STR) saw_str = true;
            else if (cell->kind == XCELL_BOOL) saw_bool = true;
            else if (cell->kind == XCELL_NUM) {
                saw_num = true;
                double d = cell->num;
                if (d != (double)(int64_t)d) saw_nonint = true;
            }
        }
        CrDType dt = CR_TYPE_STR;
        if (saw_str || (saw_num && saw_bool)) dt = CR_TYPE_STR;
        else if (saw_bool && !saw_num) dt = CR_TYPE_BOOL;
        else if (saw_num) dt = saw_nonint ? CR_TYPE_F64 : CR_TYPE_I64;

        CrColumn col;
        if (cr_column_init(&col, cname, dt, n_data_rows) != CR_OK) {
            cr_table_release(tbl);
            tbl = NULL;
            cr_error_set(err, CR_ERR_OOM, "Out of memory");
            goto cleanup;
        }
        col.len = n_data_rows;

        for (size_t r = 0; r < n_data_rows; r++) {
            size_t sr = data_start + r;
            if (c >= sc.row_cols[sr] || sc.rows[sr][c].kind == XCELL_EMPTY) {
                cr_column_set_null(&col, r, true);
                continue;
            }
            XlsxCell *cell = &sc.rows[sr][c];
            if (dt == CR_TYPE_I64) {
                ((int64_t *)col.data)[r] = (int64_t)cell->num;
            } else if (dt == CR_TYPE_F64) {
                ((double *)col.data)[r] = cell->num;
            } else if (dt == CR_TYPE_BOOL) {
                ((uint8_t *)col.data)[r] = cell->bval ? 1u : 0u;
            } else {
                const char *sv_txt = NULL;
                char tmp[64];
                if (cell->kind == XCELL_STR) sv_txt = cell->str;
                else if (cell->kind == XCELL_BOOL)
                    sv_txt = cell->bval ? "TRUE" : "FALSE";
                else {
                    snprintf(tmp, sizeof(tmp), "%.15g", cell->num);
                    sv_txt = tmp;
                }
                size_t sl = sv_txt ? strlen(sv_txt) : 0u;
                CrStringView *sv = &((CrStringView *)col.data)[r];
                sv->len = (uint32_t)sl;
                if (sl <= CR_STR_INLINE_MAX) {
                    if (sl) memcpy(sv->prefix, sv_txt, sl);
                } else {
                    memcpy(sv->prefix, sv_txt, 4u);
                    sv->data.ptr =
                        cr_arena_strdup(&col.storage->str_arena, sv_txt, sl);
                }
            }
        }
        cr_table_add_column_move(tbl, &col);
    }

cleanup:
    for (size_t r = 0; r < sc.cap_rows; r++) free(sc.rows[r]);
    free(sc.rows);
    free(sc.row_cols);
    cr_arena_destroy(&sc.arena);
    free(sst.strings);
    cr_arena_destroy(&sst.arena);
    return tbl;
}
