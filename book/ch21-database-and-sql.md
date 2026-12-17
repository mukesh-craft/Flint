# Chapter 21 — Database and SQL

A **database** stores data so you can ask questions of it: "show me
everything over 7, biggest first." Flint talks to **SQLite**, a complete
database that lives in a single file — no server to install. One table,
a few SQL commands, and a handful of Flint functions are all you need.

**In this chapter you will learn**

- How to create a table, add rows, and ask questions with `SELECT`
- How Flint reports success and failure (values, not crashes)
- Why you must never splice user typing into SQL

## 21.1 A complete round-trip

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

Reading it through:

- `sqlite_open(path)` opens (or creates) the database file.
- `sqlite_exec` runs commands that don't return rows. Its return value
  here is `0` for CREATE/DELETE and `3` for the INSERT — the number of
  rows changed. Don't trust the number alone; on failure, read
  `sqlite_error()`.
- `sqlite_query` runs a `SELECT`. Afterwards `sqlite_rows()` and
  `sqlite_cols()` describe the answer (3 rows, 2 columns).
- `sqlite_get(row, col)` reads one cell. Copy a cell you need with
  `str_concat(x, "")` *before* the next query — results share one
  workspace, and the next query overwrites it. A `NULL` cell reads back
  as an empty string (the blank line above).
- A bad query returns `-1`-style failure and puts text in
  `sqlite_error()`. Nothing crashes: errors are values (Chapter 17).
- `sqlite_close(db)`, then `remove(path)` deletes the test file.

On Linux/Termux the toolchain finds the system SQLite library by itself;
on macOS add `--link "-lsqlite3"` when building (the comment at the top
of this program is for the book's test harness).

**SQL safety, in one paragraph:** never build SQL by joining in
untrusted typing (`"... WHERE name = '" + user + "'"`). That lets a
stranger rewrite your question — the classic *SQL injection* hole.
The examples here use fixed strings only. Treat any future
user-input query as a security task, not a formatting exercise.

## 21.2 Files or database?

Files (Chapter 16) suit text you own end-to-end. Reach for a database
when data must be *queried* (WHERE, ORDER BY), updated one row at a
time, or kept consistent across runs. One file, no server — that is
the whole pitch.

**Watch out**

- Printing handles (`db`, query results) — their numbers are internals,
  not answers. Print rows, columns, and cells.
- Holding a cell across the next query (copy it first, above).
- Ignoring `sqlite_error()` after a failed statement.
- Splicing user input into SQL (see the safety note).

**Exercises**

1. Guess, then run: change `ORDER BY qty DESC` to `ASC`. Which name
   prints first? (NULL sorts first when ascending.)
2. Insert a fourth part. Predict `sqlite_rows()` before running.
3. Query a missing table and print `sqlite_error()` directly to read
   the exact message.
4. Remove the `DELETE FROM parts` line and run the program twice.
   Predict the row count on the second run.