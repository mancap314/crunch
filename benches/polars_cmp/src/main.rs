use polars::prelude::*;
use std::time::Instant;

const P_MAIN_PQ: &str = "/tmp/crunch_cmp_5m.parquet";
const P_MAIN_CSV: &str = "/tmp/crunch_cmp_5m.csv";
const P_JOIN_L: &str = "/tmp/crunch_cmp_left_2m.parquet";
const P_JOIN_R: &str = "/tmp/crunch_cmp_right_200k.parquet";
const P_WIDE_PQ: &str = "/tmp/crunch_cmp_wide_1m.parquet";

fn report_bench(name: &str, mut times: [f64; 3], rows: usize) {
    times.sort_by(|a, b| a.partial_cmp(b).unwrap());
    println!(
        "{:<42} | min: {:8.2} ms | med: {:8.2} ms | rows: {}",
        name, times[0], times[1], rows
    );
}

fn bench<F: FnMut() -> usize>(name: &str, mut f: F) {
    let mut times = [0.0f64; 3];
    let mut rows = 0usize;
    for it in -1..3 {
        let t0 = Instant::now();
        rows = f();
        let ms = t0.elapsed().as_secs_f64() * 1e3;
        if it >= 0 {
            times[it as usize] = ms;
        }
    }
    report_bench(name, times, rows);
}

fn main() -> PolarsResult<()> {
    println!(
        "=== Rust Polars ({} threads) ===",
        std::thread::available_parallelism().map(|n| n.get()).unwrap_or(1)
    );

    let main_df = LazyFrame::scan_parquet(P_MAIN_PQ, Default::default())?.collect()?;
    let join_l = LazyFrame::scan_parquet(P_JOIN_L, Default::default())?.collect()?;
    let join_r = LazyFrame::scan_parquet(P_JOIN_R, Default::default())?.collect()?;
    let wide_df = LazyFrame::scan_parquet(P_WIDE_PQ, Default::default())?.collect()?;

    // 1. filter + mutate + select (5M rows)
    bench("1. filter+mutate+select (5M)", || {
        let out = main_df
            .clone()
            .lazy()
            .filter(col("amount").gt(lit(5000.0)))
            .with_column((col("amount") - col("tax")).alias("net"))
            .select([col("id"), col("region"), col("net")])
            .collect()
            .unwrap();
        out.height()
    });

    // 2. group_by + summarise (5M rows, 5000 groups)
    bench("2. group_by+summarise (5M, 5k grps)", || {
        let out = main_df
            .clone()
            .lazy()
            .group_by([col("region"), col("id")])
            .agg([
                len().alias("n"),
                col("amount").sum().alias("sum_a"),
                col("amount").mean().alias("mean_a"),
            ])
            .collect()
            .unwrap();
        out.height()
    });

    // 3. arrange desc(amount) (5M rows)
    bench("3. arrange desc(amount) (5M)", || {
        let out = main_df
            .clone()
            .lazy()
            .sort(
                ["amount"],
                SortMultipleOptions::default()
                    .with_order_descending(true)
                    .with_multithreaded(true),
            )
            .collect()
            .unwrap();
        out.height()
    });

    // 4. inner_join (2M x 200k)
    bench("4. inner_join (2M x 200k)", || {
        let out = join_l
            .clone()
            .lazy()
            .join(
                join_r.clone().lazy(),
                [col("k")],
                [col("k")],
                JoinArgs::new(JoinType::Inner),
            )
            .collect()
            .unwrap();
        out.height()
    });

    // 5. pivot_longer (1M x 3 cols -> 3M rows)
    bench("5. pivot_longer (1M -> 3M)", || {
        let out = wide_df
            .clone()
            .lazy()
            .unpivot(UnpivotArgsDSL {
                index: vec![PlSmallStr::from_str("id").into()],
                on: vec![
                    PlSmallStr::from_str("q1").into(),
                    PlSmallStr::from_str("q2").into(),
                    PlSmallStr::from_str("q3").into(),
                ],
                variable_name: Some(PlSmallStr::from_str("q")),
                value_name: Some(PlSmallStr::from_str("val")),
            })
            .collect()
            .unwrap();
        out.height()
    });

    // 6. read_csv (5M rows)
    bench("6. read_csv (5M)", || {
        let out = LazyCsvReader::new(P_MAIN_CSV)
            .with_has_header(true)
            .finish()
            .unwrap()
            .collect()
            .unwrap();
        out.height()
    });

    // 7a. read_parquet all 4 cols (5M)
    bench("7a. read_parquet all 4 cols (5M)", || {
        let out = LazyFrame::scan_parquet(P_MAIN_PQ, Default::default())
            .unwrap()
            .collect()
            .unwrap();
        out.height()
    });

    // 7b. scan_parquet filter+select (5M)
    bench("7b. scan_parquet filter+select (5M)", || {
        let out = LazyFrame::scan_parquet(P_MAIN_PQ, Default::default())
            .unwrap()
            .filter(col("amount").gt(lit(9000.0)))
            .select([col("region"), col("amount")])
            .collect()
            .unwrap();
        out.height()
    });

    // 8. E2E lazy pipeline
    bench("8. E2E parquet->agg->sort (5M)", || {
        let out = LazyFrame::scan_parquet(P_MAIN_PQ, Default::default())
            .unwrap()
            .filter(col("amount").gt(lit(2500.0)))
            .with_column((col("amount") - col("tax")).alias("net"))
            .group_by([col("region")])
            .agg([
                len().alias("n"),
                col("net").sum().alias("sum_net"),
                col("net").mean().alias("avg_net"),
            ])
            .sort(
                ["sum_net"],
                SortMultipleOptions::default()
                    .with_order_descending(true)
                    .with_multithreaded(true),
            )
            .collect()
            .unwrap();
        out.height()
    });

    Ok(())
}
