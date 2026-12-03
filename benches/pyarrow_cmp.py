#!/usr/bin/env python3
import time
import pyarrow as pa
import pyarrow.compute as pc
import pyarrow.csv as pv
import pyarrow.parquet as pq

P_MAIN_PQ = "/tmp/crunch_cmp_5m.parquet"
P_MAIN_CSV = "/tmp/crunch_cmp_5m.csv"
P_JOIN_L = "/tmp/crunch_cmp_left_2m.parquet"
P_JOIN_R = "/tmp/crunch_cmp_right_200k.parquet"
P_WIDE_PQ = "/tmp/crunch_cmp_wide_1m.parquet"


def bench(name, fn):
    times = []
    rows = 0
    for it in range(-1, 3):
        t0 = time.perf_counter()
        rows = fn()
        ms = (time.perf_counter() - t0) * 1e3
        if it >= 0:
            times.append(ms)
    times.sort()
    print(f"{name:<42} | min: {times[0]:8.2f} ms | med: {times[1]:8.2f} ms | rows: {rows}")


def main():
    print(f"=== Python PyArrow {pa.__version__} (cpu={pa.cpu_count()}, io={pa.io_thread_count()}) ===")

    main_tbl = pq.read_table(P_MAIN_PQ)
    join_l = pq.read_table(P_JOIN_L)
    join_r = pq.read_table(P_JOIN_R)
    wide_tbl = pq.read_table(P_WIDE_PQ)

    # 1. filter + mutate + select (5M)
    def b1():
        t = main_tbl.filter(pc.greater(main_tbl["amount"], 5000.0))
        net = pc.subtract(t["amount"], t["tax"])
        out = pa.table({"id": t["id"], "region": t["region"], "net": net})
        return out.num_rows

    bench("1. filter+mutate+select (5M)", b1)

    # 2. group_by + summarise (5M, 5k grps)
    def b2():
        out = main_tbl.group_by(["region", "id"]).aggregate(
            [("amount", "count"), ("amount", "sum"), ("amount", "mean")]
        )
        return out.num_rows

    bench("2. group_by+summarise (5M, 5k grps)", b2)

    # 3. arrange desc(amount) (5M)
    def b3():
        out = main_tbl.sort_by([("amount", "descending")])
        return out.num_rows

    bench("3. arrange desc(amount) (5M)", b3)

    # 4. inner_join (2M x 200k)
    def b4():
        out = join_l.join(join_r, keys="k", join_type="inner")
        return out.num_rows

    bench("4. inner_join (2M x 200k)", b4)

    # 5. pivot_longer (1M -> 3M) using PyArrow native primitives
    def b5():
        n = wide_tbl.num_rows
        wid = wide_tbl["id"]
        parts = [
            pa.table({"id": wid, "q": pa.repeat(col, n), "val": wide_tbl[col]})
            for col in ("q1", "q2", "q3")
        ]
        out = pa.concat_tables(parts)
        return out.num_rows

    bench("5. pivot_longer (1M -> 3M)", b5)

    # 6. read_csv (5M)
    def b6():
        out = pv.read_csv(P_MAIN_CSV)
        return out.num_rows

    bench("6. read_csv (5M)", b6)

    # 7a. read_parquet all 4 cols (5M)
    def b7a():
        out = pq.read_table(P_MAIN_PQ)
        return out.num_rows

    bench("7a. read_parquet all 4 cols (5M)", b7a)

    # 7b. scan_parquet filter+select (5M)
    def b7b():
        out = pq.read_table(
            P_MAIN_PQ,
            columns=["region", "amount"],
            filters=[("amount", ">", 9000.0)],
        )
        return out.num_rows

    bench("7b. scan_parquet filter+select (5M)", b7b)

    # 8. E2E parquet->agg->sort (5M)
    def b8():
        t = pq.read_table(
            P_MAIN_PQ,
            columns=["region", "amount", "tax"],
            filters=[("amount", ">", 2500.0)],
        )
        t = t.append_column("net", pc.subtract(t["amount"], t["tax"]))
        out = (
            t.group_by("region")
            .aggregate([("net", "count"), ("net", "sum"), ("net", "mean")])
            .sort_by([("net_sum", "descending")])
        )
        return out.num_rows

    bench("8. E2E parquet->agg->sort (5M)", b8)


if __name__ == "__main__":
    main()
