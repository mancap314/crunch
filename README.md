<p align="center">
  <img src="docs/logo.svg" alt="crunch — Pure C11 Columnar DataFrame Library" width="420">
</p>

<p align="center">
  <a href="https://github.com/mancap314/crunch/actions/workflows/ci.yml"><img src="https://github.com/mancap314/crunch/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <img src="https://img.shields.io/badge/Standard-C11-00599C?style=flat&logo=c&logoColor=white" alt="Standard: C11">
  <img src="https://img.shields.io/badge/SIMD-AVX2%20%7C%20Scalar-0284c7?style=flat" alt="SIMD: AVX2 | Scalar">
  <img src="https://img.shields.io/badge/Sanitizers-ASan%20%7C%20UBSan-16a34a?style=flat" alt="Sanitizers: ASan | UBSan">
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-MIT-f59e0b?style=flat" alt="License: MIT"></a>
</p>

# crunch

A high-performance, 100% pure C11 **`dplyr`-style dataframe library** featuring fluent method chaining ([`iso-c-chaining`](https://opensource.googleblog.com/2026/11/fluent-interface-in-c-look-ma-no-this.html) pattern), lazy query optimization, SIMD-accelerated columnar execution, morsel-driven multithreading, and pure-C I/O connectors.

---

## Features

- **Fluent `dplyr` Chaining in Pure C (`->...->$$`):**
  - Uses a `_Thread_local` intrusive receiver stack and `refs == 0` automatic temporary cleanup (`$(...)`, `->save()`, `->$$` / `->collect()`).
  - Sticky `CrError` propagation across chains (errors never cause `NULL` dereferences mid-pipeline).
  - Define `CR_NO_SHORT_NAMES` before `#include "crunch/crunch.h"` for strict ISO C builds without `$`/`$$` macros.
- **Lazy Optimizer & Fused Execution:**
  - Constant folding (`cr_expr_fold_constants`), algebraic filter pushdown (below `arrange`, `select`, `relocate`, `rename`, `fill_na`, `drop_na`, and non-conflicting `mutate`), dead `mutate()` / `fill_na()` column pruning, projection pushdown, Parquet row-group min/max pruning, SQLite/PostgreSQL SQL `WHERE` pushdown, and fused selection-vector `filter + mutate`.
- **High-Performance Columnar Storage:**
  - 64-byte aligned Structure-of-Arrays (SoA) columns with atomic refcounted `CrColumnStorage` for zero-copy sharing across `select`, `rename`, `relocate`, and unmodified columns in `mutate` / `fill_na`.
  - 16-byte inline-prefix `CrStringView` (strings ≤ 12 bytes stored inline with zero heap indirection), optional 1-bit-per-row validity bitmaps, and `CR_TYPE_DICT` dictionary encoding.
  - Runtime-dispatched AVX2 SIMD kernels (`f64`/`i64` comparisons & arithmetic, dictionary equality) + persistent work-stealing `pthread` pool (`CR_MORSEL_SIZE = 65536`).
- **Complete Phase-1/Phase-3 Verb Suite:**
  - Single-table: `filter`, `select`, `select_match` (`cr_starts_with`, `cr_ends_with`, `cr_contains`), `rename`, `relocate` (`cr_front`, `cr_before`, `cr_after`), `mutate`, `transmute`, `drop_na` (`cols(...)` / `all_cols`), `fill_na`, `distinct`, `slice`, `head`, `tail`.
  - Null/NA expressions: `is_na` (`cr_is_na`), `cr_not(is_na(...))`, and `coalesce` (`cr_coalesce`) across numeric, boolean, temporal, string, and dictionary columns.
  - Sorting: `arrange` (`asc`, `desc`) with parallel chunked LSD radix sort + multi-key merge.
  - Grouping & Aggregation: `group_by`, `ungroup`, `summarise` (`agg_count`, `agg_sum`, `agg_mean`, `agg_min`, `agg_max`, `agg_var`, `agg_sd`, `agg_n_distinct`, `agg_median`, `agg_quantile`) via lock-free 64-way radix-partitioned hashing.
  - Grouped Window `mutate()`: `win_row_number`, `win_count`, `win_sum`, `win_mean`, `win_min`, `win_max`, `win_lag`, `win_lead`.
  - Reshaping: `pivot_longer`, `pivot_wider` (`values_fill`, `values_fn`).
  - Two-table Joins: `inner_join`, `left_join`, `right_join`, `full_join`, `semi_join`, `anti_join` via 64-way parallel partitioned hash join.
- **Pure C I/O Connectors (Read & Write):**
  - **CSV:** `mmap` + AVX2 newline/quote bitmask scanner + parallel chunk parsing (`sep`, `quote`, `escape`, `no_header`, `no_quote`, `skip_rows`, `na_string`, `sample_rows`, schema override).
  - **Parquet:** Built-in pure C11 codec (`TCompactProtocol`, `PLAIN`, `RLE`/`RLE_DICTIONARY`, `ZSTD` / `GZIP` / `UNCOMPRESSED`, `mmap`, column projection, row-group min/max pruning).
  - **SQLite:** `libsqlite3` typed extraction and batched WAL transactional `INSERT`s.
  - **PostgreSQL:** Pure-C `PGCOPY` binary wire format encoder/decoder (`cr_pg_copy_bin_encode` / `cr_pg_copy_bin_decode`), wired to `libpq` `COPY ... FORMAT BINARY` when `libpq-dev` is installed.
  - **Excel (`.xlsx`):** Pure-C `minizip` + `expat` SAX + `zlib` streaming reader/writer by `sheet_name`.

---

## Quick Start

```c
#include "crunch/crunch.h"
#include <stdio.h>

int main(void) {
    const int64_t ids[] = {1, 2, 3, 4};
    const char *regions[] = {"EU", "US", "EU", "APAC"};
    const double amounts[] = {120.0, 45.0, 250.0, 310.0};
    const double taxes[] = {20.0, 5.0, 30.0, 40.0};

    CrTable *sales = cr_table_create(4u);
    cr_table_add_i64(sales, "id", ids, 4u);
    cr_table_add_dict(sales, "region", regions, 4u);
    cr_table_add_f64(sales, "amount", amounts, 4u);
    cr_table_add_f64(sales, "tax", taxes, 4u);

    CrTable *summary =
        cr_df_from_table(sales)
            ->filter(cr_gt(col("amount"), lit_f64(100.0)))
            ->mutate(exprs(as("net", cr_sub(col("amount"), col("tax")))))
            ->group_by(cols("region"))
            ->summarise(aggs(agg_count("orders"), agg_sum("net", "total_net")))
            ->arrange(keys(desc("total_net")))
            ->$$;

    cr_table_print(summary, 10u);

    cr_table_release(summary);
    cr_table_release(sales);
    return 0;
}
```

To retain an intermediate pipeline across multiple downstream chains, call `->save()` and start subsequent chains with `$(saved)`:

```c
CrDf *eu = cr_df_from_table(sales)
               ->filter(cr_eq(col("region"), lit_str("EU")))
               ->save();

CrTable *a = $(eu)->select(cols("id", "amount"))->$$;
CrTable *b = $(eu)->arrange(keys(desc("amount")))->head(1u)->$$;

cr_table_release(a);
cr_table_release(b);
cr_df_release(eu);
```

---

## Dependencies & Building

### System Dependencies
- C11 compiler (`gcc` or `clang`), `cmake >= 3.20`, `ninja`, `pkg-config`
- Required libraries: `sqlite3`, `libzstd`, `zlib`, `expat`, `minizip`
- Optional: `libpq` (`libpq-dev`) to enable live PostgreSQL connections (`CR_HAVE_LIBPQ`)

On Debian/Ubuntu:
```bash
sudo apt install build-essential cmake ninja-build pkg-config \
    libsqlite3-dev libzstd-dev zlib1g-dev libexpat1-dev libminizip-dev
```

### Build & Test Presets
```bash
# Release (-O3 -march=native)
cmake --preset release && cmake --build --preset release && ctest --preset release -V

# AddressSanitizer + UndefinedBehaviorSanitizer
cmake --preset asan && cmake --build --preset asan && ctest --preset asan -V

# ThreadSanitizer (Clang)
cmake --preset tsan && cmake --build --preset tsan && ctest --preset tsan -V

# libFuzzer + ASan (Clang)
cmake --preset fuzz && cmake --build --preset fuzz
```

---

## Examples

Runnable example programs live in [`example/`](example/):

| File | Demonstrates |
| :--- | :--- |
| [`example/01_dplyr_pipeline.c`](example/01_dplyr_pipeline.c) | `filter`, `mutate`, `group_by`, `summarise`, `arrange`, `->save()` / `$(...)` reuse |
| [`example/02_joins_and_windows.c`](example/02_joins_and_windows.c) | `left_join`, `anti_join`, `on_pair()`, grouped window `mutate()` (`win_row_number`, `win_sum`, `win_mean`, `win_lag`) |
| [`example/03_pivots.c`](example/03_pivots.c) | `pivot_longer` and `pivot_wider` round-trip with fill values |
| [`example/04_io_etl.c`](example/04_io_etl.c) | Cross-format ETL: CSV (`;`) → ZSTD Parquet (pushdown) → SQLite → Excel `.xlsx` (`sheet_name`) |

After building a preset, run e.g.:
```bash
./build/release/example_01_dplyr_pipeline
./build/release/example_02_joins_and_windows
./build/release/example_03_pivots
./build/release/example_04_io_etl
```

---

## Documentation

Full documentation lives in [`docs/`](docs/):

- **[`docs/API.md`](docs/API.md)** — Complete API reference covering all `CrDf` fluent verbs, DataFrame constructors and terminal I/O sinks, expression AST & window functions, aggregation/sort/join descriptors, `CrTable`/`CrColumn` storage APIs, `CrArena` aligned allocator, `iso-c-chaining` runtime, and `CrThreadPool`.
- **[`ROADMAP.md`](ROADMAP.md)** — Phased implementation plan and task checklist.

---

## Benchmarks & Verification

Measured back-to-back on an 8-thread laptop (`Intel Core i5-10300H`, 4 cores / 8 threads, `gcc 12.2.0` Release `-O3 -march=native`; 1 warmup + 3 timed runs per engine, `min / median` in ms) comparing **`crunch` (C11)** against **Rust Polars (`0.46`)**, **Python PyArrow (`26.0.1`)**, and **R `dplyr 1.2.1` + `arrow 25.0.1`**:

| Benchmark | `crunch` (C11) | Rust Polars (`0.46`) | Python PyArrow (`26.0.1`) | R `dplyr` (`1.2.1`) | Speedup vs next fastest (med) |
| :--- | :---: | :---: | :---: | :---: | :---: |
| `1. filter+mutate+select` (5M rows) | **55.57 / 65.19 ms** | 78.72 / 81.22 ms | 109.69 / 113.61 ms | 625.88 / 770.64 ms | **1.25×** |
| `2. group_by+summarise` (5M rows) | **94.34 / 105.98 ms** | 282.91 / 339.41 ms | 104.59 / 123.39 ms | 326.02 / 401.91 ms | **1.16×** |
| `3. arrange desc(amount)` (5M rows) | **371.74 / 395.98 ms** | 755.01 / 821.13 ms | 2482.51 / 2558.37 ms | 2080.13 / 2163.81 ms | **2.07×** |
| `4. inner_join` (2M × 200k) | **43.34 / 58.14 ms** | 92.27 / 93.72 ms | 116.42 / 139.74 ms | 383.33 / 463.35 ms | **1.61×** |
| `5. pivot_longer` (1M → 3M rows) | **6.03 / 6.58 ms** | 18.59 / 18.60 ms | 18.82 / 18.85 ms | 89.24 / 106.44 ms | **2.83×** |
| `6. read_csv` (5M rows, 95 MB) | **264.07 / 297.56 ms** | 481.51 / 497.27 ms | 467.08 / 606.46 ms | 2878.93 / 3036.36 ms | **1.67×** |
| `7a. read_parquet` (5M × 4 cols, ZSTD) | **37.00 / 40.84 ms** | 68.46 / 75.05 ms | 140.32 / 181.34 ms | 324.82 / 411.97 ms | **1.84×** |
| `7b. scan_parquet` filter+select (5M) | **26.96 / 31.21 ms** | 66.99 / 67.77 ms | 99.40 / 105.17 ms | 178.55 / 208.92 ms | **2.17×** |
| `8. E2E parquet->agg->sort` (5M) | **128.73 / 143.61 ms** | 257.46 / 280.21 ms | 218.96 / 271.68 ms | 545.10 / 574.29 ms | **1.89×** |

Benchmark harnesses live in [`benches/bench_cmp_crunch.c`](benches/bench_cmp_crunch.c), [`benches/polars_cmp/src/main.rs`](benches/polars_cmp/src/main.rs), [`benches/pyarrow_cmp.py`](benches/pyarrow_cmp.py), and [`benches/dplyr_cmp.R`](benches/dplyr_cmp.R) (in #5 PyArrow uses `pa.repeat` + `pa.concat_tables`; in #7b/#8 R `dplyr` executes lazily over `arrow::open_dataset()`). Generate datasets and run `crunch` via:
```bash
./build/release/bench_cmp_crunch --gen
./build/release/bench_cmp_crunch
```

Verification status:
- **ASan + UBSan**, **Clang ThreadSanitizer**, and **Release** test suites (`phase0_smoke`, `phase1_verbs`, `phase2_io`, `phase3_opt_joins_win`, `phase4_tsan_stress`) all pass.
- **Valgrind Memcheck** passes with 0 bytes in use at exit across `test_phase0`, `test_phase2`, and `test_phase3`.
- **Coverage-guided `libFuzzer` + ASan** (`fuzz_csv`, `fuzz_xlsx`, `fuzz_parquet`) passes with 0 crashes or leaks.

See [docs/API.md](docs/API.md) for the complete API reference and [ROADMAP.md](ROADMAP.md) for the full phased implementation checklist.
