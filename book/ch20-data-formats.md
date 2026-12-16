# Chapter 20 — Data formats: JSON, TOML, YAML, DataFrame

> **Review first (from memory):**
> 1. Stack pops in what order? Queue?
> 2. `sort_i64` mutates or copies?
> 3. Binary search needs what precondition?

**Must know**

- One dynamic-value tree underlies JSON/TOML/YAML (C parsers and pure-Flint `std.*` modules): parse → walk with accessors → encode.
- Typed accessors (`value_as_i64(v, default)`) never coerce silently.
- The pure-Flint DataFrame (`std.dataframe`) does CSV table work with checked, measured speed (Chapter 18 notes + `benchmarks/README.md`).

**Key terms**

| Term | Meaning |
|---|---|
| Parse | Text → value tree |
| Encode | Value tree → text |
| Accessor | A typed getter with a default for mismatches |

## 20.1 JSON both ways

```flint
import "std.json"

fn main() -> i64 {
    text = "{{\"name\": \"ada\", \"age\": 36}}"
    v = json_parse(text)
    print(value_as_str(value_obj_get(v, "name"), "?"))
    print(value_as_i64(value_obj_get(v, "age"), -1))
    s = value_encode(v, 2)
    print(s)
    value_free_string(s)
    value_free(v)
    0
}
```

```text
ada
36
{
  "name": "ada",
  "age": 36
}
```

Parsing validates strictly: malformed JSON panics loudly with a `json:`
diagnostic (the pure-Flint parser also caps recursion depth). The C
parsers (`toml_parse`, `yaml_parse`, serial JSON in `runtime/`) return the
same tree — `value_path(v, "server.http.port")` walks dotted paths in all
of them. Free what you parse (`value_free`) and what you encode
(`value_free_string`) exactly once.

## 20.2 A DataFrame in twenty lines

```flint
import "std.dataframe"

fn main() -> i64 {
    csv = "region,units,revenue\nnorth,10,25.0\nsouth,7,17.5\nnorth,3,7.5\n"
    df = df_from_csv_text(csv)
    df_show(df)
    big = df_filter_expr(df, "units >= 7")
    df_show(big)
    df_group = df_group_agg(df, "region", "revenue:sum", 1)
    df_show(df_group)
    df_free(df_group)
    df_free(big)
    df_free(df)
    0
}
```

This prints the raw table, the filtered table (units ≥ 7), and revenue
summed by region — run it and read the tables. The full demo
(`examples/dataframe.fl`) adds joins, pivots, describe, sorting, and
CSV/JSON round-trips. Measured vs pandas (2026-12, same-session,
checksums matched): faster on filter/groupby/`value_counts`/`write_csv`,
slower on CSV load — details and caveats in `benchmarks/README.md`.

**Common traps**

- Using a value after `value_free`, or freeing twice (leaks crash less often than double-free — both are bugs).
- JSON braces in literals without `{{ }}` doubling (Chapter 6).
- Comparing parsed floats with `==` — prefer tolerance checks (`isclose`-style) for computed floats.
- Reading cells after the next query on the same arena (SQLite results share one arena — Chapter 21; DataFrame strings are column-owned, free the frame once).

**Practice**

1. Parse `{"a": [1, 2, 3]}`; print the array length via the value accessors (see `tests/t_json*.fl` for exact walk calls).
2. Encode `{x: 1}` built by hand... (there is no literal-builder: construct via `json_build_object` per tests, or parse-then-encode a modified copy).
3. Filter §20.2 to `region == "north"`; predict row count before running.
4. Round-trip: `df_write_csv`-style output to a temp file (see `examples/dataframe.fl` tail), read back, print head rows.

**30-second recall**

1. Parse → walk → encode: name one function at each step.
2. `value_as_i64(v, -1)`: when is `-1` returned?
3. DataFrame free discipline in one line?