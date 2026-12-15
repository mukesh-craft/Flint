# DataFrame benchmark (pandas side): mirrors benchmarks/df_bench.fl --
# same data files, same operations, same checksums, same output format
# "<bench> <ms per rep> <c1> <c2>". Timings exclude interpreter/import.
import argparse
import os
import time

import pandas as pd


def milli(x: float) -> int:
    return int(round(x * 1000))


def report(name: str, ms: float, c1: int, c2: int) -> None:
    print(f"{name} {ms:.3f} {c1} {c2}", flush=True)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("sales")
    ap.add_argument("users")
    ap.add_argument("targets")
    ap.add_argument("--bench", default="all")
    ap.add_argument("--threads", type=int, default=0)  # Flint-only knob; ignored here
    args = ap.parse_args()

    def want(name: str) -> bool:
        return args.bench in ("", "all", name)

    if want("load_csv"):
        t0 = time.perf_counter()
        rows = 0
        for _ in range(3):
            d = pd.read_csv(args.sales)
            rows = len(d)
        report("load_csv", (time.perf_counter() - t0) * 1000 / 3, rows, 0)

    df = pd.read_csv(args.sales)

    if want("filter"):
        t0 = time.perf_counter()
        r = df
        for _ in range(5):
            r = df[df["value"] > 500.0]
        ms = (time.perf_counter() - t0) * 1000 / 5
        report("filter", ms, len(r), int(r["qty"].sum()))

    if want("filter_mask"):
        import numpy as np

        mask = (np.arange(len(df)) % 2).astype(bool)
        t0 = time.perf_counter()
        for _ in range(5):
            r = df[mask]
        ms = (time.perf_counter() - t0) * 1000 / 5
        report("filter_mask", ms, len(r), int(r["qty"].sum()))

    if want("withcol"):
        t0 = time.perf_counter()
        for _ in range(5):
            r = df.assign(revenue=df["qty"] * df["value"])
        ms = (time.perf_counter() - t0) * 1000 / 5
        report("withcol", ms, int(r["revenue"].count()), milli(float(r["revenue"].sum())))

    if want("groupby"):
        t0 = time.perf_counter()
        for _ in range(5):
            r = df.groupby("category", sort=True).agg(
                qty_sum=("qty", "sum"), value_mean=("value", "mean")
            )
        ms = (time.perf_counter() - t0) * 1000 / 5
        report("groupby", ms, int(r["qty_sum"].iloc[0]), milli(float(r["value_mean"].iloc[0])))

    if want("sort_top"):
        t0 = time.perf_counter()
        for _ in range(3):
            r = df.sort_values("value", ascending=False, kind="stable")
        ms = (time.perf_counter() - t0) * 1000 / 3
        report("sort_top", ms, int(r["id"].iloc[0]), milli(float(r["value"].iloc[0])))

    if want("value_counts"):
        t0 = time.perf_counter()
        for _ in range(5):
            r = df["category"].value_counts()
        ms = (time.perf_counter() - t0) * 1000 / 5
        report("value_counts", ms, int(r.iloc[0]), len(r))

    if want("join"):
        targets = pd.read_csv(args.targets)
        t0 = time.perf_counter()
        for _ in range(3):
            r = df.merge(targets, on="category", how="inner")
        ms = (time.perf_counter() - t0) * 1000 / 3
        report("join", ms, len(r), milli(float(r["target"].sum())))

    if want("join_users"):
        users = pd.read_csv(args.users)
        head = df.head(5000)
        t0 = time.perf_counter()
        r = head.merge(users, on="user_id", how="inner")
        ms = (time.perf_counter() - t0) * 1000
        report("join_users", ms, len(r), int(r["qty"].sum()))

    if want("stats"):
        t0 = time.perf_counter()
        mean = sd = 0.0
        for _ in range(10):
            mean = float(df["value"].mean())
            sd = float(df["value"].std())
        ms = (time.perf_counter() - t0) * 1000 / 10
        report("stats", ms, milli(mean), milli(sd))

    if want("write_csv"):
        t0 = time.perf_counter()
        rc = 0
        for _ in range(3):
            df.to_csv("benchmarks/df_out.csv", index=False)
            rc = 0
        ms = (time.perf_counter() - t0) * 1000 / 3
        report("write_csv", ms, rc, len(pd.read_csv("benchmarks/df_out.csv")))


if __name__ == "__main__":
    main()
