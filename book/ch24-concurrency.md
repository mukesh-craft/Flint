# Chapter 24 — Concurrency: Threads and Channels

A **thread** is a second line of execution inside the same program —
like a second worker following its own steps while the first worker
keeps going. Programs use threads to do two slow jobs at once.

**In this chapter you will learn**

- How to start a worker thread and wait for it to finish
- How to pass results safely through a **channel**
- The two strict rules that keep threads safe in Flint

## 24.1 One worker, one channel

```flint
fn worker(a: i64) -> i64 {
    print(a + 1)
    0
}

fn main() -> i64 {
    t = thread_create(&worker, 41)
    thread_join(t)
    ch = chan_new(4)
    chan_send(ch, 42)
    print(chan_recv(ch))
    chan_free(ch)
    0
}
```

```text
42
42
```

Read it slowly:

- `thread_create(&worker, 41)` starts `worker` with a **copy** of the
  number 41. The `&` says "the function itself". The worker prints 42.
- `thread_join(t)` waits until the worker is done. Never touch data a
  worker may still use until you have joined it.
- A **channel** is a queue between threads. `chan_send` puts a number
  in, `chan_recv` takes one out. Here the same thread both sends and
  receives — normally a channel's real job is handing results *between*
  threads, so no shared box is ever touched by two workers at once.

## 24.2 The two rules

1. **A thread entry is a function plus one copied number.** It cannot
   grab your local boxes (closures do not capture into threads).
2. **Workers may not touch mutable globals.** If a worker reaches a
   shared changing box, the compiler rejects the program. Pass values
   by copy (the `i64` argument) or through channels instead.

These rules sound strict, and that is the point: most thread bugs in
other languages come from two workers changing the same box at the same
time. Flint simply refuses that shape of program.

Honest limits: `parallel for` does not compile in this version; channels
have no method syntax (`.send()` does not exist — use the plain
function names above); and thread functions cannot close over locals.

**Watch out**

- Freeing memory a worker still uses. Join first, always.
- Printing from many threads at once and expecting a fixed order.
  Threads finish in their own time; use channels or joins to order output.
- Trying to share a mutable box "just this once". Restructure: send copies.

**Exercises**

1. Guess, then run §24.1. Which `42` comes from the worker? Which from
   the channel?
2. Change the worker argument to `9`. What prints now?
3. Design flaw hunt: a worker that adds to a global counter. Why will it
   not compile? Redesign: the worker sends its partial sum through a
   channel instead.
4. `chan_new(4)` holds up to 4 waiting numbers. Predict what happens
   with capacity 0 and two sends before a receive — then run with a
   timeout in your shell (`timeout 5 …`) so a hang cannot trap you.