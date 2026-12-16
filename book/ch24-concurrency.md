# Chapter 14 — Concurrency: threads and channels

> **Review first (from memory):**
> 1. `try` on `None` panics — what should you use instead for expected absence?
> 2. Move semantics: what happens to the source name?
> 3. A lease's generation bumps when?

**Must know**

- Threads: `thread_create(&fn, arg)` / `thread_join(t)`. The entry is a function pointer plus one copied `i64` — **no closure captures**.
- Channels: `chan_new(cap)` / `chan_send` / `chan_recv` / `chan_free` pass values safely between threads.
- Workers may not touch mutable globals (compile-time rejected) — pass data by value or through channels.

**Key terms**

| Term | Meaning |
|---|---|
| Thread | An independent line of execution in your program |
| Channel | A typed queue for passing values between threads |
| Join | Wait for a thread to finish |
| Handoff | Sending a value through a channel instead of sharing memory |

## 14.1 One worker, one channel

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

`thread_create(&worker, 41)` starts `worker` with a *copy* of `41`;
`thread_join` waits for it. Values crossing threads are copied (`i64`) or
passed by handle — join threads before freeing anything they touch.

## 14.2 The rules that keep it safe

- **No capturing closures in threads.** The entry ABI is a function
  pointer plus one copied `i64`.
- **No mutable globals from workers.** A worker that reaches a mutable
  global (directly or through a helper) is rejected at compile time
  (diagnostic `E0311`). Aegis leases stay safe across threads
  (generational checks), but shared mutable state is your design problem —
  use channels for handoff.
- **Honest gaps:** `parallel for` bodies currently fail to compile;
  `chan`-typed annotations and channel method syntax (`.send()`) do not
  exist — use the plain `chan_send`/`chan_recv` functions.

Design pattern to remember: **share data by sending copies through
channels; keep mutable state inside one thread.** That one habit prevents
most concurrency bugs before they exist.

**Common traps**

- Freeing memory a worker still uses — `thread_join` first, always.
- Trying to capture a local in a thread lambda — pass it as the `i64` argument (or restructure).
- Printing from many threads at once and expecting a stable order — join/channel to enforce order, or accept interleaving.
- Reaching for shared mutable globals to "communicate" — the compiler (rightly) refuses; use a channel.

**Practice**

1. Predict then run the §14.1 program. Which `42` comes from the worker, which from the channel?
2. Change the worker argument to `9`. What prints?
3. Spot the design flaw: a worker that increments a global counter. Why won't it compile? Redesign with a channel.
4. Buffer sizes: what does `chan_new(4)` mean? Predict what happens with capacity 0 and two sends before a recv (run it — carefully, with a timeout in mind).

**30-second recall**

1. Thread entry: function pointer plus what?
2. Why are mutable globals banned in workers?
3. `chan_send`/`chan_recv` — which direction does data flow in §14.1?