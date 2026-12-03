#include "crunch/crunch.h"

#include <stdio.h>

int main(void) {
    /* Users table */
    const int64_t u_ids[] = {1, 2, 3};
    const char *u_names[] = {"Alice", "Bob", "Carol"};
    const char *u_tiers[] = {"Pro", "Free", "Ultra"};

    CrTable *users = cr_table_create(3u);
    cr_table_add_i64(users, "id", u_ids, 3u);
    cr_table_add_str(users, "name", u_names, 3u);
    cr_table_add_str(users, "tier", u_tiers, 3u);

    /* Orders table (includes user_id = 99 with no matching user) */
    const int64_t o_ids[] = {101, 102, 103, 104, 105};
    const int64_t o_uids[] = {1, 2, 1, 99, 2};
    const double o_amts[] = {50.0, 75.0, 150.0, 40.0, 125.0};

    CrTable *orders = cr_table_create(3u);
    cr_table_add_i64(orders, "order_id", o_ids, 5u);
    cr_table_add_i64(orders, "user_id", o_uids, 5u);
    cr_table_add_f64(orders, "amount", o_amts, 5u);

    /* Left join + grouped window functions in mutate() */
    CrTable *enriched =
        cr_df_from_table(orders)
            ->left_join(cr_df_from_table(users), on_pair("user_id", "id"))
            ->filter(cr_gt(col("amount"), lit_f64(45.0)))
            ->group_by(cols("user_id"))
            ->mutate(exprs(
                as("order_seq", win_row_number()),
                as("user_total", win_sum(col("amount"))),
                as("vs_user_avg", cr_sub(col("amount"), win_mean(col("amount")))),
                as("prev_amount", win_lag(col("amount"), 1, lit_f64(0.0)))))
            ->arrange(keys(asc("order_id")))
            ->$$;

    printf("=== Enriched Orders (left_join + grouped windows) ===\n");
    cr_table_print(enriched, 10u);
    cr_table_release(enriched);

    /* Anti join: find orphan orders with no user record */
    CrTable *orphans = cr_df_from_table(orders)
                           ->anti_join(cr_df_from_table(users),
                                       on_pair("user_id", "id"))
                           ->$$;

    printf("\n=== Orphan Orders (anti_join) ===\n");
    cr_table_print(orphans, 10u);

    cr_table_release(orphans);
    cr_table_release(orders);
    cr_table_release(users);
    return 0;
}
