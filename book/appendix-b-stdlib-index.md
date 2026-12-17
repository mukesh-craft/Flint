```{=typst}
#pagebreak()
```

# Appendix B — Standard library index

Names only — signatures and usage are taught in the chapter noted.
Exact signatures for the `flint_*` families live in `runtime/*.h`.

## Strings (Chapter 6)
Methods: `len`, `is_empty`/`isempty`, `upper`, `lower`, `capitalize`,
`title`, `trim`/`strip`, `lstrip`/`ltrim`, `rstrip`/`rtrim`, `reverse`,
`get`/`charat`/`char_at` (byte value), `codepointat`, `startswith`/
`starts_with`, `endswith`/`ends_with`, `indexof`/`find`, `rfind`/
`last_index_of`, `contains`, `count`, `repeat`, `replace`, `substring`/
`slice`, `is_ascii`/`isascii`, `to_i64`/`toi64`, `to_f64`/`tof64`,
`to_bool`/`tobool`. As functions: `str_length`, `str_to_upper`, … .
Builder: `sb_new`, `sb_append`, `sb_append_char`, `sb_append_i64`,
`sb_append_f64`, `sb_build`, `sb_free`.

## Maths and statistics (Chapter 18)
`sin cos tan asin acos atan atan2 sinh cosh tanh sqrt exp log log10 pow
cbrt expm1 log1p log2 hypot copysign fmod trunc signum ldexp frexp ulp
nextafter isfinite isinf isnan isclose erf erfc gamma lgamma` and
constants `pi e tau inf nan`. Statistics over `vec`: `mean median min max
mode percentile variance pvariance stdev pstdev geometric_mean
harmonic_mean skewness kurtosis covariance correlation linear_regression`;
streaming: `flint_accum_*` (Welford).

## Formatting (Chapter 18)
Fixed-arity shims (no variadic calls exist): `format1..4`, `formatd1..4`,
`formats1..3` over printf-style `%d %i %u %f %e %g %s %c %p %%`.

## Collections (Chapters 7–9, 18–19)
`vec_new/push/get/set/pop/len/cap/free`, `map_new` (or literals) with
`get/set/has/len`, `chan_new/send/recv/free`, `bytes_alloc/get/set/len/
data/free`. Sorting/searching: `sort_i64`, `sort_desc_i64`,
`flint_sort_i64_stable`, `bsearch_i64`. Families by header:
`flint_set_*`, `flint_heap_*`, `flint_deque_*` in `runtime/flint_coll.h`.

## Systems (Chapters 15–18, 20–22)
Files: `read_file`, `write_file`, `temp_dir`, `exists`, `is_file`,
`is_dir`, `file_size`, `remove`, `err_occurred`, `set_err`.
CLI: `cli_new/flag/opt/parse/get_str/get_i64/has/positional/usage`.
Input: `input`, `input_i64`, `input_f64`, `input_status`.
Sync/random: `flint_mutex_*`, `flint_cond_*`, `flint_rwlock_*`,
`flint_atomic_*` (`runtime/flint_util.h`), `flint_rng_*` (xoshiro256**,
seeded from `/dev/urandom`), `rng_below` (rejection-sampled),
`rand_f64` (LCG — never for secrets). Time: `time_ns` and friends.
Value tree: `value_obj_get`, `value_path`, `value_as_i64`, `value_as_str`,
`value_encode`, `value_clone`, `value_free`, `value_free_string`,
`toml_parse`, `yaml_parse`. SQLite: `sqlite_open/exec/query/rows/cols/
get/error/close/version`. HTTP: `http_get`, `http_post`, `http_status`.

## Machine learning (Chapter 25)
`flt_*` tensors (create/elementwise/reductions/matmul in f64 and f32),
`ag_*` autograd, `flt_conv2d`/pooling/norms/softmax (`flint_nn.c`),
Adam/SGD, `mse_loss`/`mse_loss_grad`. Full lists: top-level README,
"Machine learning" section.