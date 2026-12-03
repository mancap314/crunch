#!/usr/bin/env Rscript

suppressPackageStartupMessages({
  library(dplyr)
  library(tidyr)
  library(readr)
  library(arrow)
})

P_MAIN_PQ  <- "/tmp/crunch_cmp_5m.parquet"
P_MAIN_CSV <- "/tmp/crunch_cmp_5m.csv"
P_JOIN_L   <- "/tmp/crunch_cmp_left_2m.parquet"
P_JOIN_R   <- "/tmp/crunch_cmp_right_200k.parquet"
P_WIDE_PQ  <- "/tmp/crunch_cmp_wide_1m.parquet"

bench <- function(name, fn) {
  times <- numeric(3)
  rows <- 0L
  for (it in 0:3) {
    t0 <- Sys.time()
    rows <- fn()
    ms <- as.numeric(difftime(Sys.time(), t0, units = "secs")) * 1000.0
    if (it >= 1) {
      times[it] <- ms
    }
  }
  s <- sort(times)
  cat(sprintf("%-42s | min: %8.2f ms | med: %8.2f ms | rows: %d\n",
              name, s[1], s[2], rows))
}

cat(sprintf("=== R %s | dplyr %s | arrow %s (cpu=%d) ===\n",
            R.version.string,
            as.character(packageVersion("dplyr")),
            as.character(packageVersion("arrow")),
            arrow::cpu_count()))

main_df <- as_tibble(arrow::read_parquet(P_MAIN_PQ))
join_l  <- as_tibble(arrow::read_parquet(P_JOIN_L))
join_r  <- as_tibble(arrow::read_parquet(P_JOIN_R))
wide_df <- as_tibble(arrow::read_parquet(P_WIDE_PQ))

# 1. filter + mutate + select (5M)
bench("1. filter+mutate+select (5M)", function() {
  out <- main_df |>
    filter(amount > 5000.0) |>
    mutate(net = amount - tax) |>
    select(id, region, net)
  nrow(out)
})

# 2. group_by + summarise (5M, 5k grps)
bench("2. group_by+summarise (5M, 5k grps)", function() {
  out <- main_df |>
    group_by(region, id) |>
    summarise(n = n(), sum_a = sum(amount), mean_a = mean(amount), .groups = "drop")
  nrow(out)
})

# 3. arrange desc(amount) (5M)
bench("3. arrange desc(amount) (5M)", function() {
  out <- main_df |>
    arrange(desc(amount))
  nrow(out)
})

# 4. inner_join (2M x 200k)
bench("4. inner_join (2M x 200k)", function() {
  out <- inner_join(join_l, join_r, by = "k")
  nrow(out)
})

# 5. pivot_longer (1M -> 3M)
bench("5. pivot_longer (1M -> 3M)", function() {
  out <- wide_df |>
    pivot_longer(cols = c(q1, q2, q3), names_to = "q", values_to = "val")
  nrow(out)
})

# 6. read_csv (5M)
bench("6. read_csv (5M)", function() {
  out <- readr::read_csv(P_MAIN_CSV, show_col_types = FALSE, progress = FALSE)
  nrow(out)
})

# 7a. read_parquet all 4 cols (5M)
bench("7a. read_parquet all 4 cols (5M)", function() {
  out <- arrow::read_parquet(P_MAIN_PQ)
  nrow(out)
})

# 7b. scan_parquet filter+select (5M)
bench("7b. scan_parquet filter+select (5M)", function() {
  out <- arrow::open_dataset(P_MAIN_PQ) |>
    filter(amount > 9000.0) |>
    select(region, amount) |>
    collect()
  nrow(out)
})

# 8. E2E parquet->agg->sort (5M)
bench("8. E2E parquet->agg->sort (5M)", function() {
  out <- arrow::open_dataset(P_MAIN_PQ) |>
    filter(amount > 2500.0) |>
    mutate(net = amount - tax) |>
    group_by(region) |>
    summarise(n = n(), sum_net = sum(net), avg_net = mean(net)) |>
    arrange(desc(sum_net)) |>
    collect()
  nrow(out)
})
