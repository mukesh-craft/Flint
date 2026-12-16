# Chapter 21 — Database & SQL with SQLite

> **Review first (from memory):**
> 1. Queue order vs stack order?
> 2. `sort_i64(v)` — in place or copy?
> 3. Binary search precondition?

**Must know**

- Flint talks to SQLite through the runtime's Rust wrapper: `sqlite_open` / `sqlite_exec` / `sqlite_query` / `sqlite_get` / `sqlite_error` / `sqlite_close`.
- `sqlite_exec` returns `0` for CREATE/DELETE and the rows-changed count for INSERT (3 observed); failures surface in `sqlite_error()` (a failed `sqlite_query` returns `-1`). Trust the error string, not the number.
- Query results share one arena — copy a cell (`str_concat(x, "")`) before the next query if you need it later.
- On macOS, add `--link "-lsqlite3"`; on Linux/Termux the toolchain finds the system library.

**Key terms**

| Term | Meaning |
|---|---|
| Table | Named rows under column names (`parts(name, qty)`) |
| Row / column | One record / one field inside it |
| NULL | SQL's "no value" — reads back as an empty string here |

## 21.1 A complete database round-trip

```flint
// linkflags: -lsqlite3
fn main() -> i64 {
    path = temp_dir() + "/flint_book.sqlite"
    db = sqlite_open(path)
    print(sqlite_exec(db, "CREATE TABLE IF NOT EXISTS parts (name TEXT, qty INTEGER)"))
    print(sqlite_exec(db, "DELETE FROM parts"))
    print(sqlite_exec(db, "INSERT INTO parts VALUES ('bolt', 42), ('nut', 7), ('screw', NULL)"))
    rows = sqlite_query(db, "SELECT name, qty FROM parts ORDER BY qty DESC")
    print(sqlite_rows())
    print(sqlite_cols())
    first = str_concat(sqlite_get(0, 0), "")
    print(first)
    print(sqlite_get(0, 1))
    print(sqlite_get(2, 1))
    q = sqlite_query(db, "SELECT * FROM does_not_exist")
    print(if str_length(sqlite_error()) > 0 { 1 } else { 0 })
    print(sqlite_close(db))
    remove(path)
    0
}
```

```text
0
0
3
3
2
bolt
42

1
0
```

Walk-through: create (idempotent), clear, insert three rows including a
`NULL`, query ordered by quantity descending, then read cells:
`sqlite_rows()`/`sqlite_cols()` describe the result set, `sqlite_get(r, c)`
reads row/col (0-based). The bad query returns `-1`-style failure with
text in `sqlite_error()` — errors are values here, never crashes (this is
the gate fixture `tests/t_sqlite.fl`'s contract, kept deliberately).

**SQL safety:** never splice untrusted input into SQL strings
(`"SELECT * FROM t WHERE name = '" + user + "'"` is an injection hole).
This chapter uses fixed strings only; treat any future user-input query
as a security design task, not a string-formatting exercise.

## 21.2 When to use a database (vs a file)

Files (Chapter 15) suit text you own end-to-end. Reach for SQLite when
data must be *queried* (WHERE/ORDER BY), updated row-by-row, or kept
consistent across runs — one file, no server, transactions handled by
SQLite itself. That is the whole pitch: a real embedded database, no
daemon to install.

**Common traps**

- Printing handles (`db`, query results) — their numeric values are implementation details; print rows/cols/cells.
- Holding a cell string across the next query — copy it first (`str_concat(x, "")`).
- Ignoring `sqlite_error()` after a failed statement.
- Building SQL from user input (see safety note above).

**Practice**

1. Predict then run: change `ORDER BY qty DESC` to `ASC` — which name prints first?
2. Insert a fourth part; predict `sqlite_rows()` before running.
3. Query a missing table; print `sqlite_error()` directly (in the editor/terminal, not in graded output) to read the exact message.
4. Delete the `DELETE FROM` line and run twice: predict row counts on run 2 (idempotent CREATE + repeated INSERT).

**30-second recall**

1. `sqlite_exec` success value?
2. NULL cell reads as what?
3. Why copy cells before the next query?