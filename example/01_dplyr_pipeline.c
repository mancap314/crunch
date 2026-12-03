#include "crunch/crunch.h"

#include <stdio.h>

int main(void) {
    /* 1. Build an in-memory columnar table */
    const int64_t ids[] = {1, 2, 3, 4, 5, 6, 7, 8};
    const char *regions[] = {"EU", "US", "EU", "APAC", "US", "EU", "APAC", "EU"};
    const char *cats[] = {"HW", "SW", "SW", "HW", "SW", "HW", "SW", "HW"};
    const double amounts[] = {120.0, 45.0, 250.0, 310.0, 180.0, 95.0, 420.0, 210.0};
    const double taxes[] = {20.0, 5.0, 30.0, 40.0, 18.0, 10.0, 50.0, 25.0};

    CrTable *sales = cr_table_create(5u);
    cr_table_add_i64(sales, "id", ids, 8u);
    cr_table_add_dict(sales, "region", regions, 8u);
    cr_table_add_str(sales, "category", cats, 8u);
    cr_table_add_f64(sales, "amount", amounts, 8u);
    cr_table_add_f64(sales, "tax", taxes, 8u);

    /* 2. Fluent dplyr-style pipeline with iso-c-chaining syntax */
    CrTable *summary =
        cr_df_from_table(sales)
            ->filter(cr_gt(col("amount"), lit_f64(100.0)))
            ->mutate(exprs(as("net", cr_sub(col("amount"), col("tax")))))
            ->group_by(cols("region"))
            ->summarise(aggs(
                agg_count("orders"),
                agg_sum("net", "total_net"),
                agg_mean("net", "avg_net"),
                agg_median("net", "med_net"),
                agg_n_distinct("category", "n_categories")))
            ->arrange(keys(desc("total_net")))
            ->$$;

    printf("=== Regional Summary (orders > 100) ===\n");
    cr_table_print(summary, 10u);
    cr_table_release(summary);

    /* 3. Retain an intermediate lazy pipeline via ->save() and reuse with $(...) */
    CrDf *eu_base = cr_df_from_table(sales)
                        ->filter(cr_eq(col("region"), lit_str("EU")))
                        ->mutate(exprs(as("net", cr_sub(col("amount"), col("tax")))))
                        ->save();

    CrTable *top_eu = $(eu_base)
                          ->arrange(keys(desc("net")))
                          ->select(cols("id", "category", "net"))
                          ->head(2u)
                          ->$$;

    printf("\n=== Top 2 EU Orders ===\n");
    cr_table_print(top_eu, 10u);

    cr_table_release(top_eu);
    cr_df_release(eu_base);
    cr_table_release(sales);
    return 0;
}
