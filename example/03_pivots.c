#include "crunch/crunch.h"

#include <stdio.h>

int main(void) {
    const char *stores[] = {"Paris", "Berlin", "Tokyo"};
    const double q1[] = {120.0, 95.0, 210.0};
    const double q2[] = {145.0, 110.0, 195.0};
    const double q3[] = {160.0, 130.0, 240.0};

    CrTable *wide = cr_table_create(4u);
    cr_table_add_str(wide, "store", stores, 3u);
    cr_table_add_f64(wide, "Q1", q1, 3u);
    cr_table_add_f64(wide, "Q2", q2, 3u);
    cr_table_add_f64(wide, "Q3", q3, 3u);

    /* Wide -> Long */
    CrDf *long_df =
        cr_df_from_table(wide)
            ->pivot_longer(cols("Q1", "Q2", "Q3"), "quarter", "revenue")
            ->save();

    CrTable *long_tbl = $(long_df)->arrange(keys(asc("store"), asc("quarter")))->$$;
    printf("=== Long Format (pivot_longer) ===\n");
    cr_table_print(long_tbl, 20u);
    cr_table_release(long_tbl);

    /* Long -> Wide (with fill default 0.0) */
    CrTable *back_wide =
        $(long_df)
            ->pivot_wider("quarter", "revenue",
                          cr_pivot_wider_opts(.has_fill = true, .fill_f64 = 0.0))
            ->arrange(keys(asc("store")))
            ->$$;

    printf("\n=== Restored Wide Format (pivot_wider) ===\n");
    cr_table_print(back_wide, 10u);

    cr_table_release(back_wide);
    cr_df_release(long_df);
    cr_table_release(wide);
    return 0;
}
