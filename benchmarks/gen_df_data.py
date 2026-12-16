# Deterministic synthetic data for the DataFrame benchmark.
# Usage: python3 benchmarks/gen_df_data.py <rows> <out-prefix>
# Writes <out-prefix>_sales.csv / _users.csv / _targets.csv next to it.
import csv
import random
import sys


def main() -> None:
    n = int(sys.argv[1]) if len(sys.argv) > 1 else 20000
    prefix = sys.argv[2] if len(sys.argv) > 2 else "benchmarks/df"
    rng = random.Random(42)

    with open(f"{prefix}_sales.csv", "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["id", "user_id", "category", "qty", "value"])
        for i in range(n):
            w.writerow(
                [
                    i,
                    rng.randrange(2000),
                    f"cat{rng.randrange(10)}",
                    rng.randrange(1, 101),
                    round(rng.uniform(0, 1000), 2),
                ]
            )

    with open(f"{prefix}_users.csv", "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["user_id", "segment", "score"])
        for u in range(2000):
            w.writerow([u, f"seg{rng.randrange(5)}", round(rng.uniform(0, 100), 2)])

    with open(f"{prefix}_targets.csv", "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["category", "target"])
        for c in range(10):
            w.writerow([f"cat{c}", round(rng.uniform(100, 900), 2)])


if __name__ == "__main__":
    main()
