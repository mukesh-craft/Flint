# Appendix C — Glossary

Words used in this book, in plain language.

| Term | Meaning |
|---|---|
| AOT | Build a real program file first, then run it |
| Bounds check | The computer stops your program if you ask for an item that is not there |
| Borrow | A temporary look at someone else's box (`&x`); while borrowed, the box must not change |
| Box | A named place that holds a value (a variable) |
| Capture | A closure remembering a copy of a box's value |
| Compile | Turn your Flint code into machine instructions |
| Deadlock | Two workers each waiting for the other forever |
| Diagnostic | An error message from the compiler, with a code and a place |
| Emit | Produce `.ll` text or an object file instead of a runnable program |
| Escape | A closure that lives longer than the function that made it |
| Exhaustive | A `match` that handles every kind — the compiler checks this |
| Exit code | The number `main` ends with; `0` means success |
| FFI | Calling code written in another language (here, C) |
| Generation | A counter on a lease ticket; freeing bumps it, stale tickets fail |
| Generic | Written once with a placeholder type (`<T>`), copied for each real type used |
| Heap | Memory the computer manages, where you must remember to free what you take |
| Inference | The compiler working out a type by itself |
| JIT | Build in memory and run at once; nothing is saved |
| Lease | A numbered ticket for a block of tracked memory (Chapter 18) |
| Monomorphization | The compiler stamping out a separate copy of a generic function for each type used |
| Move | Giving a value to a new owner; the old name stops working |
| Mut | The word that makes a box allowed to change |
| Payload | The extra data a kind of enum carries, like the number in `Some(42)` |
| Scope | Where a name can be seen — inside which blocks |
| Tape | Autograd's recording of your steps, used to learn backwards |
| Tensor | A table of numbers (like a spreadsheet block) |
| Trait | A list of method names a type promises to provide |
| Variant | One of the kinds an enum can be |