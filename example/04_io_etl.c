#include "crunch/crunch.h"

#include <stdio.h>
#include <unistd.h>

int main(void) {
    const char *csv_path = "/tmp/crunch_ex_sales.csv";
    const char *pq_path = "/tmp/crunch_ex_sales.parquet";
    const char *sq_path = "/tmp/crunch_ex_sales.sqlite";
    const char *xlsx_path = "/tmp/crunch_ex_summary.xlsx";
    unlink(sq_path);
    unlink(xlsx_path);

    /* Create seed dataset & export to CSV */
    const int64_t ids[] = {1, 2, 3, 4, 5, 6};
    const char *regions[] = {"EU", "US", "EU", "APAC", "US", "APAC"};
    const double revenue[] = {100.0, 220.0, 150.0, 310.0, 90.0, 275.0};

    CrTable *seed = cr_table_create(3u);
    cr_table_add_i64(seed, "id", ids, 6u);
    cr_table_add_str(seed, "region", regions, 6u);
    cr_table_add_f64(seed, "revenue", revenue, 6u);

    cr_df_from_table(seed)->write_csv(csv_path, cr_csv_opts(.sep = ';'));
    cr_table_release(seed);

    /* 1. Read CSV -> transform -> write ZSTD Parquet */
    CrStatus st = cr_df_read_csv(csv_path, cr_csv_opts(.sep = ';'))
                      ->mutate(exprs(as("rev_eur", cr_mul(col("revenue"),
                                                          lit_f64(0.92)))))
                      ->write_parquet(
                          pq_path,
                          cr_parquet_write_opts(.compression = CR_PARQUET_ZSTD));
    if (st != CR_OK) {
        fprintf(stderr, "Parquet write failed: %s\n", cr_last_error()->message);
        return 1;
    }

    /* 2. Read Parquet (optimizer pushes projection & filter) -> SQLite */
    st = cr_df_read_parquet(pq_path, cr_parquet_read_opts())
             ->filter(cr_ge(col("rev_eur"), lit_f64(100.0)))
             ->select(cols("id", "region", "rev_eur"))
             ->write_sqlite(sq_path, "high_value", true);
    if (st != CR_OK) {
        fprintf(stderr, "SQLite write failed: %s\n", cr_last_error()->message);
        return 1;
    }

    /* 3. Read SQLite -> summarise -> write Excel (.xlsx) sheet "Regional" */
    st = cr_df_read_sqlite(sq_path, "high_value")
             ->group_by(cols("region"))
             ->summarise(aggs(agg_count("n"), agg_sum("rev_eur", "total_eur")))
             ->arrange(keys(desc("total_eur")))
             ->write_xlsx(xlsx_path, "Regional");
    if (st != CR_OK) {
        fprintf(stderr, "xlsx write failed: %s\n", cr_last_error()->message);
        return 1;
    }

    /* 4. Read back from Excel sheet "Regional" and display */
    CrTable *from_xlsx = cr_df_read_xlsx(xlsx_path, "Regional", false)->$$;
    printf("=== Loaded from Excel (.xlsx sheet 'Regional') ===\n");
    cr_table_print(from_xlsx, 10u);

    cr_table_release(from_xlsx);
    unlink(csv_path);
    unlink(pq_path);
    unlink(sq_path);
    unlink(xlsx_path);
    return 0;
}
