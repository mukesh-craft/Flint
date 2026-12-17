```{=typst}
#pagebreak()
```

# Appendix C — Glossary

| Term | Meaning |
|---|---|
| AOT | Ahead-of-time: compile to a native binary, then run it |
| Bounds check | Runtime refusal of out-of-range indexes |
| Borrow | A temporary reference (`&x`); the owner must not mutate meanwhile |
| Capture | A closure's snapshot of surrounding variables, taken by value |
| Compile | Translate Flint source into machine code |
| Deadlock | Two threads each waiting for the other to proceed |
| Diagnostic | A compiler message with code, span, and optional help |
| Emit | Produce `.ll` text or a `.o` object instead of an executable |
| Escape | A closure outliving its defining function |
| Exhaustive | A `match` covering every variant |
| Exit code | `main`'s return value as reported by the shell |
| FFI | Calling code written in another language (here, C) |
| Generation | Lease counter bumped on free; stale generations panic |
| Generics | One definition instantiated per concrete type |
| Heap | Runtime-managed memory whose blocks the caller frees |
| Inference | The compiler deriving a type from the value/expression |
| JIT | Just-in-time: compile in memory and run, keeping nothing |
| Lease (Aegis) | A generational handle to tracked memory |
| Monomorphization | Stamping a specialized copy of a generic per used type |
| Move | Ownership transfer; the source name becomes unusable |
| Mutability | Whether a binding may be reassigned (`mut` or not) |
| Payload | Data carried by an enum variant |
| Scope | Where a name is visible |
| Tape | Autograd's recorded operation graph |
| Tensor | A multi-dimensional numeric array |
| Trait | A named set of method signatures |
| Variant | One alternative of an enum |
