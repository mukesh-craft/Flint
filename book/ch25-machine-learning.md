# Chapter 25 — Machine learning: tensors, autograd, layers

> **Review first (from memory):**
> 1. `import "std.json"` from any folder — resolved via what?
> 2. `err_occurred()` — check after which calls?
> 3. A stack pops in what order?

**Must know**

- Tensors: `flt_*` functions over f64 or f32 storage (`flt_create_2d`, `flt_matmul`, …).
- Autograd: tape-based recording (`ag_*`) with explicit seeding (`ag_seed`/`ag_seed_scalar`) + `ag_backward`.
- Layers/optimizers/loss ship in the runtime (`flint_nn.c`): conv, pooling, norms, softmax, Adam/SGD, MSE.
- There is **no model serialization** — saving weights means writing tensors yourself.

**Key terms**

| Term | Meaning |
|---|---|
| Tensor | A multi-dimensional numeric array |
| Autograd | Automatic differentiation via a recorded tape |
| Tape | The graph of operations `ag_*` records for backward() |
| f32 tensor | Half the memory; computes in double, narrows on store |

## 25.1 Tensors, f64 and f32

```flint
fn main() -> i64 {
    a = flt_create_2d(2, 3)
    b = flt_create_f32_2d(2, 3)
    print(flt_bytes(a))
    print(flt_bytes(b))
    0
}
```

```text
48
24
```

Same shape, half thebytes — f32 storage (mixed-width ops promote to f64;
`flt_data` returns NULL for f32 tensors so a `double*` can't be forced
onto f32 storage — `flt_data_f32` is the accessor). Elementwise ops,
reductions, reshape/transpose, and matmul (`flt_matmul`, plus
`flt_matmul_blas` — the deterministic reference implementation the gates
compare against; `blas_available()` reports the live path) fill out the
`flt_*` surface listed in the top-level README's ML section.

## 25.2 Autograd in six lines (and its two traps)

```flint
fn main() -> i64 {
    ag_init()
    x = flt_create_1d(3)
    xid = ag_track_tensor(x)
    a = ag_mul(x, x)
    ag_seed_scalar(ag_grad_id(a), 1.0)
    ag_backward(ag_grad_id(a))
    print(ag_grad_at(xid, 0))
    0
}
```

```text
0
```

`d(x·x)/dx` at `x=0` is `0`. The two traps, stated plainly because they
bite silently: (1) `ag_grad_id(a)` names the recorded node — re-tracking
with `ag_track_tensor` allocates a *second* id and `ag_backward` finds
nothing; (2) a loss gradient not on the tape must be attached with
`ag_seed`, or backward starts at ones and trains a fabricated objective.
Gradients are verified against central finite differences in
`tests/gradcheck.c` (f64 and f32) — that check, not loss curves, is the
evidence the tape is right.

## 25.3 Layers, optimizers, and what "verified" means here

The runtime ships conv2d (NCHW), pooling, batch/layer/RMS norms, softmax,
dropout, initializers, Adam, SGD-with-momentum, and MSE loss/gradient —
the full name list is in the top-level README's Machine learning section
and `runtime/flint_nn.h`. Two runnable proofs live in `tests/`:
`nn_two_layer.fl` trains `f(x) = 2x+1` and predicts exactly `3, 5, 7, 9`
(checkable by hand); `xor_mlp.fl` solves XOR. Measured on the gate device
(N=500): f32 matmul 22.3 ms vs f64 41.7 ms (1.86×) at half the footprint —
a dated, device-specific measurement, not a universal promise (Chapter 27
on measuring honestly).

**Common traps**

- Retracking tensors or forgetting `ag_seed` (above) — silent wrong gradients.
- Forcing f64 pointers onto f32 tensors (`flt_data` returns NULL by design).
- Expecting `blas_` in the name to mean BLAS: `flt_matmul_blas` is the portable reference.
- Assuming saved models exist — serialize weights yourself.

**Practice**

1. Predict then run §25.1 with shapes (3, 4): byte counts before running?
2. Change §25.2's seed point: seed `x` itself and read `ag_grad_at(xid, 0)` after backward on `ag_mul(x,x)` — predict via calculus first.
3. Run `tests/nn_two_layer.fl` (`./flintc tests/nn_two_layer.fl -o /tmp/nn --no-run --link …` not needed: plain `./flintc tests/nn_two_layer.fl` on the gate device) and confirm 3/5/7/9.
4. Convert a tensor: `flt_to_f32` then `flt_bytes` halving check.

**30-second recall**

1. f32 tensor: memory + compute precision rule?
2. `ag_grad_id` misuse consequence?
3. Model saving: exists or DIY?