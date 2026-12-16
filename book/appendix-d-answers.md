# Appendix D — Practice answers

Attempt every exercise before reading its answer. Recall answers are
one-liners — if yours differs in wording but not meaning, it is correct.

## Chapter 1
Recall: (1) execution starts at `fn main`; (2) immutable by default, `mut`
opts in; (3) `flint run` (cached build+run) vs bare `flintc` (JIT, nothing
kept) vs `-o` (AOT binary kept).
Practice: 2. `100`, then `1` (the exit code is main's return; check with
`echo $?`). 3. Compile error: cannot assign to immutable `y`.

## Chapter 2
Recall: (1) `i64`, `f64`, `str`, `bool`, `ptr`, `bytes`; (2) immutable by
default, `mut` to change; (3) `=` binds/assigns, `==` compares.
Practice: 1. `5`, `2`. 2. Warning `W0001` for `tmp`; `_tmp` silences it.
3. Type error: `"hello"` is `str`, not `i64` — compilation stops.
4. `9.99`, inferred `f64`.

## Chapter 3
Recall: (1) `3` (truncation) and `-1` (C-style remainder); (2) overflow,
division/modulo by zero, out-of-bounds index; (3) the right side (with the
division) is never evaluated when `n` is 0.
Practice: 1. `9`, `14`, `2`, `-2`. 2. `print(if n % 2 == 0 { 1 } else { 0 })`
→ `1` for 17? No: 17 is odd → `0`. 3. Panics (division by zero); guard:
`x != 0 && 10 / x > 1`. 4. `2.5`, type `f64` (promotion).

## Chapter 4
Recall: (1) `{{`; (2) bytes; (3) `str_to_upper(s)`.
Practice: 1. length `2`; upper leaves the accent's bytes unchanged
(ASCII-only case mapping). 2. `print("{{{\"count\": 3}}")` → `{"count": 3}`.
3. `101` ('e'), `101` (codepoint of 'h' is 104 — check: `s` is "hello",
index 0 → `104`). 4. Bind first: `sum = a + b` then `print("sum is {sum}")`.

## Chapter 5
Recall: (1) exactly one branch (or none without `else`); (2) both sides
must produce a value; (3) short-circuit: `&&` decides on the left operand.
Practice: 1. `pos`, `zero`, `neg` respectively for 3/0/−2 via
`if x < 0 … elif x == 0 … else`. 2. Yes — nested if-expressions work;
prints `2` for n=5. 3. `if x == 5`. 4. `elif` ladder → `B` for 85.

## Chapter 6
Recall: (1) `0,1,2` and `2,3,4`; (2) `break` exits, `continue` skips to next
iteration; (3) `for-in` moves/consumes the array.
Practice: 1. `55`. 2. Evens 2..20 via `if i % 2 == 1 { continue }`.
3. Missing `n += 1` — infinite loop. 4. `for i in range(3, 0, …)` does not
exist; use `mut c = 3; while c > 0 { … }` or print `3 - i` inside
`for i in range(3)` (prints 3, 2, 1).

## Chapter 7
Recall: (1) last expression for values, `return` for early exit;
(2) base case + smaller recursive call; (3) `./flintc --test file.fl`.
Practice: 1. `fib(6) = 8` (13 calls naive — count them). 2.
`fn max2(a: i64, b: i64) -> i64 { if a > b { return a } return b }` →
`7`, `9`. 3. Infinite recursion (stack exhaustion); add `if n <= 0 { return 0 }`.
4. `test_add` returning 0 on `add(2, 3) == 5`, run with `--test`.

## Chapter 8 (arrays)
Recall: (1) 0 and 3, `a[4]` panics; (2) the first pass spends `a`;
(3) `300` → `44`.
Practice: 1. One pass: `mut best = 7; for x in a { if x < best { best = x } }` → `2`. 2. Map counts: a=3, b=1, c=1 via `get`+`set` with `has` guard for first insert. 3. One pass computing both. 4. Builder loop appends "a", ",", "b", … → `a,b,c`.

## Chapter 9 (maps/bytes)
Recall: (1) `0`, guard with `has`; (2) `44`; (3) `map{"alice": 10}`.
Practice: 1. `m.get("a")` after counting = `3`; guarded z = absent.
2. `511 & 255 = 255`. 3. `if m.has("missing") { print(m.get("missing")) } else { print(-1) }`. 4. `len(b)` still 4, `b[3]` is 7.

## Chapter 10 (enums)
Recall: (1) variant = alternative, payload = data it carries;
(2) the compiler proves no case falls through unhandled;
(3) `1` and `0`.
Practice: 1. `49`. 2. `1` both ways. 3. Non-exhaustive match error naming
the missing variant. 4. `Yellow` → `slow`.

## Chapter 11 (functions)
Recall: (1) last-expression for the value; `return` to exit early;
(2) base case + smaller call; (3) `./flintc --test file.fl`.
Practice: 1. `fib(6)=8`, 13 naive calls. 2. max2 with early returns.
3. Missing base case → unbounded recursion; add `n <= 0` guard.
4. `test_add` as in Chapter 7.

## Chapter 12 (closures)
Recall: (1) by value (snapshot); (2) call later, pass to functions, store
in variables/globals; (3) frame-local: stack box, no allocation;
escaping: heap box at escape site.
Practice: 1. `105` — capture is at definition, later `k = 100` is invisible.
2. `apply(|x: i64| x * x, 9)` → `81`. 3. `make_multiplier(6)` then call
with 7 → `42`. 4. No: by-value snapshot; the closure keeps `35`.

## Chapter 13 (scope)
Recall: (1) only inside the block; (2) compile error (immutable);
(3) undefined var (E0121).
Practice: 1. Hoisted `mut y` before the block prints after. 2. Hoist a
`mut` counter. 3. No shadowing: `E0135 already declared` — Flint rejects
redeclaration of a visible name. 4. Loop var: loop only; local: function;
global: whole program.

## Chapter 14 (modules)
Recall: (1) `<compilerDir>/std/json.fl` (or source-relative first);
(2) `~/.cache/flint_pkgs`, pinned by `flint.lock`; (3) flag.
Practice: 3. Resolves from any folder (Chapter 22's fix — verify in
/tmp). 4. Your local `std/json.fl` wins (source-relative first).

## Chapter 15 (files)
Recall: (1) `err_occurred()` check; (2) `temp_dir()`; (3) `str_free`.
Practice: 1. `12` = 6 + 6 bytes of the two lines. 2. `1`, then `0`.
3. Guard first read with `err_occurred()`; treat flag as "start empty".
4. `if exists(path) == 0 { print("no such file"); return 1 }` before reading.

## Chapter 16 (errors)
Recall: (1) `try` = promise it exists (bug if None) — panic; `match` =
handle both. (2) Immediately after the call. (3) Bounds, overflow,
division by zero.
Practice: 2. Replace `try` with match → prints `-1` for None. 3. Flag
`1`/`0` around a real vs missing file. 4. Panics; use match if None is expected.

## Chapter 17 (memory)
Recall: (1) spent/unusable; (2) mutation of the owner; (3) generation
mismatch → panic instead of reading freed memory.
Practice: 1. Compiler: use of moved variable. 2. Print `y` only, or bind
`n = str_length(x)` (an `i64` copy) before moving. 3. The assignment
line: cannot assign while borrowed. 4. Before free: reads 123; after
free: panics.

## Chapter 18 (input/CLI)
Recall: (1) 1 EOF, 2 too-long, 5 not-a-number; (2) program path;
(3) whole-line parse rule — trailing junk is an error, never a prefix value.
Practice: 1. `Cy` / `8`; EOF-only → `could not read a line`, exit 1.
2. Status 5 → whole-number message, exit 2. 3. Counts 0/1/3 per launch.
4. Unknown-option error from the parser (by design).

## Chapter 19 (data structures)
Recall: (1) stack LIFO, queue FIFO; (2) in place; (3) sorted data.
Practice: 1. `4,3,2,1`. 2. `cba`; palindrome unchanged. 3. Dequeue prints
`10`, `20`. 4. `idx` stays `-1`.

## Chapter 20 (data formats)
Recall: (1) `json_parse` → `value_obj_get`/`value_path` → `value_encode`;
(2) when the stored type is not an integer (or the key is absent);
(3) free each frame/value exactly once, after use.
Practice: 1. `value_len(arr)`-style walk per `tests/t_json*.fl` sources.
3. Two north rows. 4. Temp-file round-trip prints identical head rows.

## Chapter 21 (database)
Recall: (1) `0`; (2) empty string; (3) results share one arena — copy first.
Practice: 1. `screw` first — in SQLite's ASC ordering NULL sorts before any
value, then nut (7), then bolt (42). Verified by running. 2. `sqlite_rows()` becomes `4`. 3. Error text like
`sqlite: cannot prepare statement`. 4. Second run: rows go 3 → 6 without
the DELETE (CREATE is idempotent, INSERT is not).

## Chapter 22 (networking)
Recall: (1) body string + status via `http_status()`; (2) milliseconds —
without one a hung network hangs your program; (3) status first, body second.
Practice: 1. Online: `1`/`1`. Bogus host: `0`/`0`-style prints (status
check dominates). 2. Timeout 1 ms: status is a failure code — observe,
don't assert. 3. `body.substring(0, 40)` guarded by status 200.

## Chapter 23 (generics/traits)
Recall: (1) one definition, a stamped copy per concrete type, no runtime
dictionary; (2) as an ordinary free function of the same name;
(3) when inference cannot determine T.
Practice: 1. `7`; strings: works if `>` is defined for `str` in this build
— run it; if the compiler rejects it, that is the answer (T must support
the operation). 2. Both print the first argument in their types.
3. Pipeline: one `area` entry only — the second impl is unreachable there;
C++ compiler dispatches by receiver type. 4. `2.5`.

## Chapter 24 (concurrency)
Recall: (1) one copied `i64`; (2) data races by design refusal — channels
are the communication tool; (3) `main → channel → main` (send42 path)
plus worker print.
Practice: 1. Worker `42`, channel `42`. 2. `10`, `42`. 3. Won't compile
(E0311 mutable-global access); send partials through a channel instead.
4. Capacity 0 = rendezvous: the second send blocks until a recv — run
with a timeout guard in your shell (`timeout 5 ...`).

## Chapter 25 (ML)
Recall: (1) half memory, computes in double, narrows on store;
(2) backward finds nothing (wrong node id); (3) DIY — no serialization.
Practice: 1. `96` and `48`. 2. Gradient of `x·x` at the seed point per
calculus — run and compare. 3. Prints `3 5 7 9` predictions. 4. Bytes halve.

## Chapter 26 (FFI/Python)
Recall: (1) `extern "C"` declaration + `--link` object; (2) no `main`
(module compiles to an object); (3) AOT only — JIT cannot resolve Python
symbols.
Practice: 1. `42` via mul helper (20×2-style checks). 2. `42` from C.
3. `14`. 4. Double ownership = double free; one side owns, the other borrows.

## Chapter 27 (tooling)
Recall: (1) by output extension; (2) warning = build proceeds, error =
build stops; (3) read the first diagnostic.
Practice: 1. `--no-run`; `--test`; `--opt-level`. 2. Nonzero exit naming
the file. 3. Fix in printed order. 4. Log all five columns with device+date.

## Chapter 28 (capstone/limits)
Recall: (1) argv file+word → read/lower/count → two numbers;
(2) any three of: no GC, no exceptions, no async, no macros, no C headers,
emit-only cross-target; (3) allocated at escape, not freed (yet).
Practice: 1–2. See §28.1 tests (counts 2 and 44 on the sample; exits 1/2).
3. Paragraph per student. 4. Error log becomes the Day+1 list.