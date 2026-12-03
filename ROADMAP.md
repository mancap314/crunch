# crunch — Implementation Roadmap & Checklist

A 100% pure C11, SIMD-accelerated, multithreaded `dplyr`-style dataframe library using `iso-c-chaining` fluent syntax (`$(...)`, `->...`, `->save()`, `->$$`).

---

## Phase 0 — Core Runtime, Chaining & Memory Foundation
- [x] Project layout, CMake + Ninja build config (`-std=c11 -Wall -Wextra -Werror`), and presets (`release`, `asan`) (`CMakeLists.txt`, `CMakePresets.json`)
- [x] Error handling (`CrError`), runtime CPU SIMD feature detection (`cr_cpu_features`), 64-byte aligned allocator (`cr_aligned_alloc` / `cr_aligned_calloc`), and `CrArena` (`core.h` / `core.c`)
- [x] `iso-c-chaining` runtime: `_Thread_local` intrusive self-stack, `refs == 0` temporary auto-cleanup, `save()`, `bind()` / `$(...)`, `->$$`, and `CR_NO_SHORT_NAMES` (`chain.h` / `chain.c`, `crunch.h`)
- [x] Columnar storage: 64-byte aligned SoA `CrColumn`, 16-byte inline-prefix `CrStringView`, optional null bitmaps, and refcounted `CrTable` (`column.h` / `column.c`)
- [x] Morsel-driven persistent `pthread` pool with dynamic work stealing (`thread_pool.h` / `thread_pool.c`)
- [x] Refcounted Expression AST + AVX2 fast paths for `f64` scalar comparisons and binary arithmetic (`expr.h` / `expr.c`)
- [x] Lazy `CrPlanNode` DAG with sticky error propagation and parallel `filter`, `mutate`, `select`, `slice`, and `collect` / `$$` (`df.h` / `df.c`)
- [x] Phase 0 test suite (`test_phase0`) verified under ASan/UBSan & Release + 5M-row microbenchmark (`bench_phase0`)

---

## Phase 1 — Columnar Optimizations & Core `dplyr` Verbs
- [x] **Zero-copy column sharing & selection vectors**
  - [x] Atomic refcounted `CrColumnStorage` so `select()`, `mutate()`, `rename()`, and `relocate()` share unmodified columns zero-copy
  - [x] Lazy selection propagation across `filter()` -> `slice()` / `head()` / `tail()` -> `select()` (avoiding premature row compaction of dropped columns)
  - [x] AVX2 SIMD kernels (`f64`/`i64` comparisons & arithmetic, dictionary `i32` equality) with portable scalar fallback (AVX-512 / NEON / full kernel fusion in Phase 3)
  - [x] Dictionary encoding (`CR_TYPE_DICT`) for low-cardinality string columns
- [x] **Single-table `dplyr` verbs**
  - [x] `rename()` and `relocate()` (`cr_front()`, `cr_before()`, `cr_after()`)
  - [x] `transmute()` (mutate + keep only specified expressions)
  - [x] `distinct()` (parallel radix-partitioned hash deduplication)
  - [x] `head()` / `tail()` / `slice()`
  - [x] Column selection helpers (`cr_starts_with`, `cr_ends_with`, `cr_contains` via `select_match()`)
- [x] **Sorting (`arrange`)**
  - [x] Sort key descriptors (`asc()`, `desc()`, `na_last`)
  - [x] Parallel chunked LSD radix sort for fixed-width numeric keys + `CrStringView` 4-byte prefix comparison
  - [x] Multi-key tie-breaking & parallel merge
- [x] **Grouping & Aggregation (`group_by` + `summarise`)**
  - [x] `group_by()` / `ungroup()` plan nodes + multi-column group key hashing
  - [x] Lock-free 64-way radix-partitioned parallel hash aggregation
  - [x] Aggregate functions: `agg_count`, `agg_sum`, `agg_mean`, `agg_min`, `agg_max`, `agg_var`, `agg_sd`, `agg_n_distinct`, `agg_median`, `agg_quantile`
- [x] **Reshaping (`tidyr` verbs)**
  - [x] `pivot_longer(cols, names_to, values_to)` via parallel morsel unpivoting
  - [x] `pivot_wider(names_from, values_from, ...)` via distinct-key discovery -> wide schema -> scatter/aggregation (`values_fill`, `values_fn`)
- [x] Phase 1 unit tests (`test_phase1`), ASan/UBSan checks, and 10M-row benchmarks (`bench_phase1`)

---

## Phase 2 — Pure C High-Throughput I/O Connectors
- [x] **CSV** (custom pure-C SIMD reader & writer in `src/io_csv.c`)
  - [x] Options struct (`sep`, `no_header`, `quote`, `escape`, `na_string`, `skip_rows`, `sample_rows`, explicit schema override)
  - [x] AVX2 newline/quote bitmask scanner + `mmap` + parallel row-chunk parsing
  - [x] Streaming CSV writer (`->write_csv(...)`)
- [x] **Parquet** (100% pure C11 reader & writer in `src/io_parquet.c`)
  - [x] Thrift `TCompactProtocol` metadata/page codec + `PLAIN` & `RLE`/`RLE_DICTIONARY` support (`ZSTD`, `GZIP`, `UNCOMPRESSED`)
  - [x] Zero-copy `mmap` reads + parallel column chunk encode/decode into `CrTable`
  - [x] Column projection (`proj_cols`) & row-group min/max statistics (`read_parquet` + `write_parquet`)
- [x] **SQLite** (`libsqlite3` in `src/io_sqlite.c`)
  - [x] Typed chunk extraction (`sqlite3_prepare_v2`) + automatic schema mapping & `i64 -> f64` widening
  - [x] Batched transactional `INSERT` writer (`write_sqlite`)
- [x] **PostgreSQL** (`COPY BINARY` + optional `libpq` in `src/io_postgres.c`)
  - [x] Optional CMake detection for `libpq` (`CR_HAVE_LIBPQ`)
  - [x] Pure-C `PGCOPY` binary wire format encoder & decoder (`cr_pg_copy_bin_encode` / `cr_pg_copy_bin_decode`)
  - [x] `COPY ... TO STDOUT (FORMAT BINARY)` / `COPY ... FROM STDIN (FORMAT BINARY)` integration (`read_postgres` / `write_postgres`, requires `libpq-dev` for live DB connections)
- [x] **Excel (`.xlsx`)** (100% pure C via `minizip` + `expat` + `zlib` in `src/io_xlsx.c`)
  - [x] Streaming `.xlsx` reader by file path + `sheet_name` (`workbook.xml`, `workbook.xml.rels`, `sharedStrings.xml`, and sheet XML via Expat SAX)
  - [x] Streaming `.xlsx` writer by file path + `sheet_name` (`inlineStr` + deflated ZIP)
- [x] Phase 2 I/O round-trip tests (`test_phase2`) and throughput benchmarks (`bench_phase2`)

---

## Phase 3 — Query Optimizer & Phase-2 Verbs
- [x] Logical-to-physical query optimizer pass before `->$$` / `->write_*()` (`src/optimize.c`)
  - [x] Projection pushdown (prune unused columns at Parquet/SQLite/PostgreSQL scans)
  - [x] Predicate pushdown (Parquet row-group min/max pruning + SQL `WHERE` generation for SQLite/PostgreSQL)
  - [x] Filter-below-arrange/select/relocate/rename/mutate algebraic pushdown & dead `mutate()` column pruning
  - [x] Constant folding & fused selection-vector `filter + mutate` execution
- [x] Parallel 64-way partitioned hash joins (`inner_join`, `left_join`, `right_join`, `full_join`, `semi_join`, `anti_join` in `src/join.c`)
- [x] Grouped window functions in `mutate()` (`win_row_number`, `win_count`, `win_sum`, `win_mean`, `win_min`, `win_max`, `win_lag`, `win_lead` in `src/window.c`)
- [x] Phase 3 unit tests (`test_phase3`), ASan/UBSan checks, and optimizer/join benchmarks (`bench_phase3`)

---

## Phase 4 — Hardening, Fuzzing & Comparative Benchmarks
- [x] ThreadSanitizer (`tsan`) preset and 6-thread concurrent pipeline stress test (`tests/test_tsan.c`)
- [x] Valgrind leak verification across all connectors and `iso-c-chaining` error paths (0 bytes in use at exit across `test_phase0`, `test_phase2`, `test_phase3`)
- [x] Coverage-guided `libFuzzer` + ASan harnesses for CSV (`fuzz/fuzz_csv.c`), Excel `.xlsx` (`fuzz/fuzz_xlsx.c`), and Parquet (`fuzz/fuzz_parquet.c`)
- [x] End-to-end 5M-row performance suite (`benches/bench_phase4.c`)
- [ ] External comparative benchmarks against DuckDB (in-memory & Parquet/CSV scan-filter-groupby-join-sort suites alongside `benches/bench_cmp_crunch.c`, `benches/polars_cmp`, `benches/pyarrow_cmp.py`, and `benches/dplyr_cmp.R`)
- [ ] External comparative benchmarks against R `data.table`

---

## Phase 5 — Out-of-Core (Out-of-Memory) DataFrames & Large-Scale Benchmarks
- [ ] **Streaming & Memory-Budgeted Execution**
  - [ ] Configurable memory budget (`CrExecOpts` / allocator cap) with spill-to-disk temporary storage
  - [ ] Streaming morsel pipeline for Parquet/CSV scan -> `filter` -> `mutate` -> `select` -> `write_*` without materializing full tables in RAM
- [ ] **External-Memory (Out-of-Core) Heavy Operators**
  - [ ] External multi-way merge sort for `arrange()` when input exceeds RAM budget
  - [ ] Partition-spilled 64-way hashing for `group_by`/`summarise`, `distinct`, and two-table `joins` (`inner`, `left`, `right`, `full`, `semi`, `anti`)
- [ ] **Out-of-Memory Comparative Benchmark Suite**
  - [ ] Memory-capped (larger-than-RAM dataset vs. `cgroup` / memory-limit budget) benchmarks for `crunch` vs. DuckDB (and Polars streaming) across CSV/Parquet ETL, `filter`, `group_by`/`summarise`, `arrange`, and `join` workloads
