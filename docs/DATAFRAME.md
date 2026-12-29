# DataFrame — a pandas/Polars-style table library in pure Flint

`std/dataframe.fl` is a complete DataFrame and Series library written
entirely in Flint on top of the dynamic-value builtins (`flint_value_*`).
No compiler or runtime changes are needed to use it: columns are typed
(`i64`, `f64`, `str`, `bool`), nulls are first-class, and the operations
mirror the pandas/Polars vocabulary — CSV/JSON IO, expressions, filtering,
sorting, group-by aggregation, joins, reshaping (melt/pivot/transpose),
descriptive statistics and file round-trips.

## Importing

The library is a module-style import (dot path). Put the Flint repository
root on the library path, or run from inside the repository:

```bash
./flintc --lib-path /path/to/flint your_app.fl     # anywhere
./flintc examples/dataframe.fl                      # inside the repo
```

```flint
import "std.dataframe"

fn main() -> i64 {
    df = df_read_csv("sales.csv")
    big = df_filter_expr(df, "units >= 10 AND revenue > 100.0")
    by_region = df_group_agg(big, "region", "revenue:sum,*:count", 1)
    df_show(by_region)
    0
}
```

`examples/dataframe.fl` is a runnable tour; `tests/t_dataframe.fl` (run by
`bash tests/test_dataframe.sh ./flintc`) is the executable specification.

## Data model

A frame is a set of named, typed columns of equal length. Transforms are
Polars-style: they return a **new** frame and never mutate their input.
Only the builders (`df_add_col_*`, `df_push_*`, `df_set_*`) mutate, plus
`df_rename` on a clone.

| code | dtype | notes |
|---|---|---|
| 0 | `null` | only from an all-null JSON column; cast it before use |
| 1 | `i64` | signed 64-bit |
| 2 | `f64` | IEEE double |
| 3 | `str` | byte string (lengths count bytes, like Flint strings) |
| 4 | `bool` | stored and read as 0/1 at the Flint level |

An empty CSV field (or a whitespace-only field) is a null; a missing JSON
key is a null. Typed getters read a null as the zero value (`0`, `0.0`,
`""`, `0`) — call `df_is_null(df, row, name)` when the distinction matters.
Numeric getters coerce between `i64`/`f64`/`bool`; reading a `str` column
with a numeric getter (or vice versa) panics.

Misuse is loud by design, matching the language: unknown column,
out-of-range row, dtype mismatch, malformed CSV/JSON/expression and ragged
input all call `panic` with a `df: ...` message. Nothing coerces
silently across the str/numeric boundary.

### Ownership

| value | who frees it |
|---|---|
| frame / series handle | you: `df_free` / `series_free` |
| `df_col_name`, `df_dtype_str`, `df_get_str`, `series_name`, `series_get_str` | borrowed; do not free |
| `df_to_string`, `df_columns_str`, `df_schema_str`, `df_cell_str`, `df_to_csv_text`, `series_to_string` | you: `str_free` |
| `df_to_json_text` | you: `value_free_string` (different allocator!) |
| `df_col_i64_vec` / `series_to_vec_i64` | you: `vec_free` |
| `df_col_f64_tensor` / `series_to_tensor_f64` | you: `flt_destroy` |
| `df_to_value` | you: `value_free` |

Transforms deep-copy cells, so an output frame stays valid after its
inputs are freed. `df_from_value` clones cells out of the tree; the caller
keeps owning the tree.

## Construction

- `df_new()` — empty frame.
- `df_add_col_i64(df, name)` / `_f64` / `_str` / `_bool` — register an empty
  typed column (null-filled to the current row count; duplicate names panic).
- `df_add_col_const_i64(df, name, v)` / `_f64` / `_str` / `_bool` — a column
  pre-filled with one value.
- `df_push_i64(df, name, v)` / `_f64` / `_str` / `_bool`, `df_push_null(df, name)`
  — append one cell. Pushes must **interleave row by row**: a push is only
  legal onto a shortest column, so finish the current row in the other
  columns first. For column-wise filling use `df_col_from_vec` (from a
  `flint_vec`) or the const helpers.
- `df_col_from_vec(df, name, vec)` — bulk-build an `i64` column.
- `df_clone(df)`, `df_free(df)`.

Schema and shape: `df_nrows`, `df_ncols`, `df_shape_str`, `df_has_col`,
`df_col_index` (−1 when absent), `df_col_name(df, idx)` (panics out of
range), `df_dtype`, `df_dtype_str`, `df_dtype_name(code)`,
`df_columns_str`, `df_schema_str`. Display: `df_to_string` (owned text,
40-char column cap, nulls shown as `null`, numbers right-aligned) and
`df_show(df)` which prints it.

Cell access: `df_get_i64` / `df_get_f64` / `df_get_str` / `df_get_bool`,
`df_is_null`, `df_cell_str` (owned text of any cell), and the mutators
`df_set_i64` / `_f64` / `_str` / `_bool` / `df_set_null` (typed strictly
to the column). Bulk reads: `df_col_i64_vec`, `df_col_f64_tensor`.

## CSV and JSON

CSV reading (`df_read_csv(path)`, `df_read_csv_d(path, delim)`,
`df_from_csv_text(text)`, `df_from_csv_text_d(text, delim)`) requires a
header row and uses a small RFC-4180-style dialect: quoted fields may embed
the delimiter, doubled quotes and newlines; CRLF and LF both work; a UTF-8
BOM is skipped; blank lines are skipped. Duplicate or empty header names,
ragged rows and unterminated quotes panic.

Type inference is per column over the data rows: all-integer fields make an
`i64` column, integers mixed with floats make `f64`, all `true`/`false`
make `bool`, anything else makes `str` (raw field text preserved). A column
of only empty fields reads as `f64` (all null). Writing
(`df_to_csv_text`, `df_write_csv`) quotes fields that need it and ends
every row with a newline; float cells use a round-tripping repr so a
written `f64` column reads back as `f64`.

JSON reading (`df_from_json_text`, `df_read_json`) accepts an object (one
row) or an array of objects (one row each) — parsed by a small pure-Flint
JSON parser with full string escapes. Column order is first-appearance of
keys; missing keys are null; a column promotes `i64`+`f64` to `f64` and any
other mix to `str`. Nested objects/arrays as cell values panic. Writing
(`df_to_json_text`, `df_write_json`) emits an indented array of objects.
`df_from_value` / `df_to_value` bridge to and from `FlintValue` trees with
the same rules. Write functions return the `write_file` status
(0 ok, −1 failed).

Streaming readers (Batch 10): `df_read_jsonl(path)` /
`df_read_jsonl_skip(path, skip_bad)` and `df_read_parquet(path)` stream the
native C readers instead of loading whole files as text. JSONL objects are
aligned to the first record's keys (missing = null); Parquet reads the
native subset (flat schemas, DATA_PAGE_V1, PLAIN/dictionary, UNCOMPRESSED/
SNAPPY). Type inference matches CSV. On top of these sit
`df_train_test_split(df, frac, seed)` and `df_split_stratified(df, col,
frac, seed)` (both return `[train, test]` FlintValue arrays; use
`df_split_train`/`df_split_test`), the scalers `df_scale_minmax`,
`df_scale_standard`, `df_scale_robust` (new f64 column, nulls preserved,
constant columns scale to 0), and `df_date_features(df, col, prefix)`
(parses `YYYY-MM-DD[ T]HH:MM[:SS]`, appends `prefix_year` … `prefix_doy`
i64 columns including weekday Monday=0 and day-of-year; invalid/null stay
null).

## Transforms

All of these return new frames: `df_select(df, "a,b")`, `df_drop(df, "a,b")`,
`df_rename(df, old, new)`, `df_head(df, n)`, `df_tail(df, n)`,
`df_slice(df, start, len)` (len < 0 = to the end), `df_sort(df, col, desc)`,
`df_sort_by(df, "a desc, b asc")`, `df_shuffle(df, seed)`,
`df_sample(df, n, seed)` (deterministic LCG, same output in JIT and AOT),
`df_filter_mask(df, vec)`, `df_fill_null_i64/f64/str/bool(df, col, v)`,
`df_drop_nulls(df)`, `df_drop_nulls_col(df, col)`,
`df_drop_duplicates(df, colsCsv)` (alias `df_unique`; both return all
columns, distinct by the given subset — empty subset = all columns),
`df_value_counts(df, col)` (columns `[col, count]`, count descending,
first-appearance tiebreak), `df_cast(df, col, "i64|f64|str|bool")`,
`df_replace_str/i64/f64/bool`, `df_clip_i64/f64`, `df_with_rank(df, col,
newName, desc)` (average ranks, nulls unranked),
`df_concat(a, b)` (strict, aligns by name, `i64`+`f64` promotes),
`df_concat_diag(a, b)` (union of columns, missing = null, mixed kinds
promote to `str`), `df_hstack(a, b)` (same row count, disjoint names),
`df_melt(df, idsCsv, valuesCsv, varName, valName)` (wide → long, one block
of rows per value column in order), `df_transpose(df)` (all-`str` result:
first column is `column`, then one column per row index), and
`df_describe(df)` (statistic rows × numeric columns, all `f64`).

Sorts are stable merge sorts; nulls always sort last, in both directions.

### Group-by

`df_group_agg(df, keysCsv, aggsCsv, sortedFlag)` groups by the key columns
(empty keys = one global group) and aggregates with `col:op` entries where
op is `count` (non-null count), `sum`, `mean`, `min`, `max`, `first`,
`last`, `std`, plus `*:count` for the group size. Output columns are named
`col_op` (`count` for the group size). Aggregates skip nulls; `first`/`last`
are the first/last non-null values; `mean`/`std` are `f64` (sample std,
ddof=1); `sum` over zero non-null values is 0, while `mean`/`std`/`min`/
`max`/`first`/`last` over zero non-null values are null. With
`sortedFlag = 1` the output rows are sorted by the keys ascending;
otherwise groups appear in first-appearance order. `df_group_count(df,
keysCsv)` is the `*:count`-only shortcut. An empty input frame produces a
zero-row output with the right schema (including for the global group).

`df_pivot(df, indexCol, pivotCol, valueCol, agg)` accepts `sum`, `mean`,
`count`, `min`, `max`, `first`. Index and pivot values are sorted ascending
(nulls last); pivot column names are the stringified pivot values (a null
pivot becomes a column named `null`); missing combinations are null.

### Joins

`df_join(a, b, leftOn, rightOn, how)` implements `inner`, `left`, `right`
and `outer` (case-insensitive) on a single key column. Null keys never
match (the pandas/SQL rule). Numeric keys compare across `i64`/`f64`.
The right key column is dropped only when both key names are equal; other
name collisions get a `_r` suffix (and panic if that still collides).

## Expressions

`df_filter_expr(df, expr)` (alias `df_filter`) keeps rows whose expression
evaluates to a non-null `true`. `df_with_column_expr(df, name, expr)`
(alias `df_with_column`) appends a computed column, or replaces it in place
when the name already exists; the column dtype is the promotion of the
per-row result types.

```text
expr     := or
or       := and (OR and)*
and      := unary (AND unary)*
unary    := NOT unary | cmp
cmp      := arith ((== | != | < | <= | > | >=) arith | IS [NOT] NULL)?
arith    := term ((+ | -) term)*
term     := factor ((* | / | %) factor)*
factor   := -factor | +factor | primary
primary  := NUMBER | 'string' | TRUE | FALSE | NULL | column
          | name '(' args ')' | '(' expr ')'
```

Keywords are case-insensitive and win over column names; a single `=` is
accepted as `==`. String literals are single-quoted (`''` is an escaped
quote), `+` concatenates strings, and `abs`, `len`, `lower`, `upper`,
`min`, `max`, `coalesce` are the available functions. Semantics are SQL
flavoured: arithmetic and comparisons on a null are null, `AND`/`OR` use
three-valued logic, and `IS [NOT] NULL` is never null. Integer overflow
and integer division/modulo by zero panic (float division by zero gives
inf/NaN); mixed str/numeric arithmetic and ordering booleans panic. On an
empty frame the result column type is inferred from a single guarded
evaluation (literal-only expressions keep their type; column references
read as typed nulls).

Note the evaluator runs in pure Flint and re-parses the expression for
every row — fine for typical analysis frames, worth knowing before
filtering a million rows.

## Statistics

`df_col_count`, `df_col_sum_i64`, `df_col_sum_f64`, `df_col_mean`,
`df_col_median`, `df_col_percentile(df, name, p)` (linear interpolation,
the numpy/`stat_percentile` convention, p clamped to 0–100),
`df_col_std`, `df_col_var` (sample, ddof=1), `df_col_min_i64`,
`df_col_max_i64`, `df_col_min_f64`, `df_col_max_f64`, `df_col_nunique`
(nulls excluded), `df_covar`, and `df_corr` (Pearson, pairwise-complete
rows). Conventions: `mean`/`median`/`percentile`/`std`/`var` of no non-null
values are NaN (test with `is_nan`), sums of no non-null values are
0, and `min`/`max` of no non-null values panic.

## Extended operations

Beyond the core above, the library carries a broad pandas-parity surface
(210 public `df_*`/`series_*` operations in total), all pure Flint over
the columnar storage:

- Elementwise (replace in clone, nulls preserved): `df_abs_i64/f64`,
  `df_neg_i64/f64`, `df_sqrt_f64`, `df_log_f64`, `df_exp_f64`,
  `df_round_f64(df, col, digits)`.
- Strings: `df_str_upper/lower/trim` (replace), `df_str_len`,
  `df_str_contains/startswith/endswith` (append typed columns).
- Predicates/filters: `df_between_i64/f64` (append bool, inclusive),
  `df_filter_isin(df, col, valuesCsv)`, `df_isnull_mask`.
- Missing values: `df_ffill_*` / `df_bfill_*` (i64/f64/str/bool).
- Sequences: `df_cumsum_i64/f64` (nulls skipped, positions stay null),
  `df_diff_i64/f64`, `df_pct_change_f64`, `df_shift_*` (signed n),
  `df_rolling_mean_f64`, `df_rolling_sum_f64/i64` (null unless the whole
  window is non-null — pandas' default `min_periods=window`).
- Binning: `df_cut(df, col, "edges...", newname)` (right-inclusive,
  first edge excluded) and `df_qcut(df, col, q, newname)` (quantile
  edges, lowest included; duplicate edges panic, as in pandas).
- Selection: `df_nlargest/df_nsmallest(df, col, n)`,
  `df_select_dtypes(df, "i64,f64")`, `df_duplicated_mask(df, colsCsv)`
  (returns an i64 vec: 1 where a row repeats an earlier one),
  `df_unique_series(df, col)`, `df_get_dummies(df, col, prefix)`
  (one-hot bool columns, sorted categories, nulls all-zero).
- Statistics extras: `df_mode_i64/f64/str` (most frequent; ties to the
  smallest), `df_skew`, `df_kurtosis` (adjusted Fisher–Pearson /
  excess, NaN below n=3/4), `df_info_str`, `df_memory_bytes` (estimated
  columnar footprint), `df_equals` (deep equality; NaN positions compare
  equal to NaN, as in pandas).
- Joins: `df_join` (hash, all modes), `df_semi_join`, `df_anti_join`,
  `df_cross_join` (refuses results over 50M rows rather than allocating
  them).
- Conditional/coercing: `df_where_i64/f64/str(df, col, condExpr, val)`
  (keeps the value where the condition is true, else `val`; null
  conditions take `val`, as in pandas), `df_cast_coerce` (invalid
  strings become null instead of panicking), `df_rename_many(df,
  "old:new,...")`.

Semantics differences from pandas are deliberate where noted: nulls
propagate (comparisons/`between` yield null, not false), `mean`/`std`
family statistics return NaN on empty input while `min`/`max` panic
(consistent with the rest of the library), and integer overflow panics
rather than wrapping, per Flint's checked arithmetic.

## Series

A Series is a named, typed column (`series_new_i64(name, vec)`,
`series_new_bool(name, vec)`, `series_new_f64(name, tensor)`,
`series_new_str(name, csvRecord)`), with `series_len`, `series_name`,
`series_dtype(_str)`, typed getters and `series_is_null`,
`series_to_vec_i64`, `series_to_tensor_f64`, statistics mirroring the
`df_col_*` functions (`series_mean`, `series_sum_i64/f64`, `series_std`,
`series_min/max_i64/f64`, `series_count`, `series_nunique`),
`series_sort(s, desc)`, `series_unique(s)`, `series_show` /
`series_to_string`, and `series_clone` / `series_free`. Bridges:
`df_col_series(df, name)` extracts a column (a copy);
`df_with_series(df, series)` appends it or replaces the same-named column
(dtype and length must match).

## Performance notes (pure Flint)

Storage is columnar: numeric/bool columns live in typed vecs
(`flint_vec`/`flint_vecf`), strings are dictionary-encoded (codes vec +
interned uniques), and nulls are a parallel bitmap vec — transforms move
scalars, not heap cells. Joins are hash joins; group-by/pivot use
linear-scan keys over formatted scalar keys; expressions are parsed once
into a node tree and evaluated per row over scalar registers. It is
built for correctness and portability (JIT and AOT agree; gate:
`bash tests/test_dataframe.sh ./flintc`) on frames of the size a single
Flint program handles comfortably. For bulk computation over dense
numeric data, the tensor API remains the right tool; `df_col_f64_tensor`
bridges a column into it — or work directly with the new `[f64]` arrays
and `flint_vecf_*` dynamic vecs the language now provides. Measured
against pandas on this device (20k rows): within ~2× on most operations,
ahead on filter/write_csv; CSV loading is the widest remaining gap
(parser still builds intermediate row trees before filling columns).

Some operations parallelize automatically above measured break-even
thresholds (stats partials past 500k rows, mask/null filtering past
250k rows, expression filter/withcol past 500k rows — below those,
spawn and merge overhead loses to serial execution on this hardware).
`df_set_parallel_threads(n)` overrides: 0 = auto, 1 = always serial,
n > 1 = force parallel above 2k rows. Workers are spawned per chunk
with spec structs passed by pointer-bits; they never touch module
mutable globals (the compiler enforces this with E0311).

## Gotchas specific to Flint

- `&&`/`||` short-circuit in current Flint (this library was written
  against an older flintc where both operands evaluated eagerly, so its
  guards are sequential `if`s — still correct, just more verbose). If you
  compile user code with an old binary, never guard a panicking call
  (`char_at`, a getter, …) behind `&&`/`||`.
- String *methods* (`s.len()`, `s.contains(...)`) classify on strings
  returned by imported functions via the caller's seeded return types;
  on older compilers use the free functions (`str_length`,
  `str_contains`, …) for values that cross a module boundary.
- Row order is the only alignment: there is no index. `df_hstack` and
  `df_with_series` require exact length matches rather than aligning.

## Non-goals

Parquet/Arrow/Feather IO, lazy/streaming query execution, label-indexed
alignment (pandas `Index`), nested cell values, and Polars-style method
chaining syntax (`df.filter(...)` — the free-function and expression forms
above cover the same operations in this compiler's idiom). New operations
should follow the same conventions: new frame out, loud `df:` panics on
misuse, nulls documented per operation.
