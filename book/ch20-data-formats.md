# Chapter 20 — Data Formats: JSON, TOML, YAML, DataFrame

Programs constantly exchange data as **text files**: JSON (web data),
TOML (settings), YAML (configuration). Flint reads all three into one
kind of tree-shaped value, then lets you walk the tree with the same
getter functions in every case. The same tree also underlies the
built-in table tool, the DataFrame.

**In this chapter you will learn**

- How to read JSON text into a value tree and print pieces of it
- How to turn a value tree back into text
- How the DataFrame filters and groups a CSV table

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

Step by step: parse the text into a tree (`v`), pull out fields with
typed getters (`value_as_*` — the second argument is the value to use
when the field is missing or has the wrong kind; nothing is guessed or
converted silently), then encode the tree back to text, pretty-printed.
Free what you made: the encoded string and the tree, once each, at the
end. Bad JSON stops the program with a clear error — malformed input
never becomes a half-built tree.

The C parsers (`toml_parse` for TOML, `yaml_parse` for YAML, serial
JSON) build the **same tree**, so `value_path(v, "server.http.port")`
walks dotted paths identically in all three. Pure-Flint modules
(`std.json`, `std.toml`, `std.yaml`) parse the same formats in Flint
itself (Chapter 15's imports) — same tree, same getters.

## 20.2 A DataFrame in twenty lines

A **DataFrame** is a table: named columns, many rows — like a
spreadsheet you can filter and group by in code.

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
summed by region. Run it and read the tables — joins, pivots,
describe, sorting, and CSV/JSON round-trips build on exactly these
pieces. Measured against pandas in December 2026 (same session,
checksums matched): faster on filter, groupby, `value_counts`, and
`write_csv`; slower on CSV load. (Chapter 27 covers measuring honestly.)

**Watch out**

- Using a value after freeing it, or freeing twice. Free once, at the end.
- Forgetting the doubled braces around JSON inside a string literal
  (Chapter 7).
- Comparing computed decimal results with `==` — floating-point results
  can differ in the last digits; compare with a small tolerance instead.

**Exercises**

1. Parse `{"a": [1, 2, 3]}`; print the array's length through the value
   getters (Appendix B lists them).
2. Copy the §20.1 program and change the getter defaults: print the age
   with default `-1`. Then delete the age field from the JSON text and
   run again — what prints now, and why is that safe?
3. Filter the §20.2 frame to `region == "north"`. Predict the row count
   before running.
4. Write the §20.2 CSV to a temp file (Chapter 16), read it back, and
   print the first rows again. Same table?