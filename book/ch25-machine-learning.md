# Chapter 25 — Machine Learning

Machine learning programs learn patterns from numbers in tables called
**tensors**. Flint ships tensor maths, automatic learning from mistakes
(called *autograd*), and small neural-network pieces — all running on
your own machine, no server needed.

**In this chapter you will learn**

- What a tensor is, and the difference between `f64` and `f32` tensors
- How autograd learns: it records your steps, then works backwards
- The ready-made layers and optimisers, and two tiny programs that prove they work

## 25.1 Tensors: tables of numbers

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

Both tables are 2 rows by 3 columns. The first stores decimal numbers
8 bytes each (48 bytes total). The second stores them in 4 bytes each
(24 total) — half the memory. The `f32` kind computes in the wider
format and stores narrow, and the runtime refuses to hand you a wide
pointer to narrow storage (`flt_data` gives nothing for `f32`; use
`flt_data_f32`). Elementwise maths, sums, reshaping, and matrix
multiplication (`flt_matmul`, plus `flt_matmul_blas`, the plain
reference version the tests compare against) fill out the `flt_*`
family — Appendix B lists the groups.

## 25.2 Learning from mistakes, automatically

Training a model means: guess, measure the error, adjust every knob a
little *backwards* through the steps that led to the guess. Doing that
by hand is misery; **autograd** records your steps on a *tape*, then
walks the tape backwards computing how much each knob should move.
Two traps, stated plainly because they fail silently:

1. Name the recorded step with `ag_grad_id(result)`. Tracking the same
   tensor twice (`ag_track_tensor` again) makes a *second* id, and
   learning then silently does nothing.
2. If your error number is not itself on the tape, attach it with
   `ag_seed`. Forgetting this trains the model on a made-up goal.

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

`x × x` at `x = 0` has slope `2 × 0 = 0`, so the gradient prints `0`.
The gradients are proven correct by comparing them against careful
hand-style estimates (`tests/gradcheck.c`, for both `f64` and `f32`) —
that check, not a falling loss curve, is the evidence the learning works.

## 25.3 Layers, optimisers, and two tiny proofs

The runtime ships ready pieces — convolution, pooling, normalisation,
softmax, initialisers (in `flint_nn.c`) — and two optimisers, Adam and
SGD-with-momentum, plus a mean-squared-error loss. Two small complete
programs prove the stack end to end: `nn_two_layer.fl` learns `2x + 1`
and then predicts exactly `3, 5, 7, 9`; `xor_mlp.fl` learns the classic
XOR puzzle. Run both from the repository root and check those numbers
yourself.

One honest limit: there is **no model saving**. To keep a trained
model, write its numbers to a file yourself (Chapter 16) and read them
back. On the recorded gate device (N=500), `f32` matrix multiplication
took 22.3 ms against `f64`'s 41.7 ms at half the memory — a dated,
device-specific measurement (Chapter 27 on measuring honestly).

**Watch out**

- Re-tracking a tensor, or forgetting `ag_seed` (both silent — §25.2).
- Forcing an `f64` pointer onto `f32` storage (`flt_data` returns
  nothing there, by design).
- Assuming `flt_matmul_blas` means BLAS — it is the plain reference
  version the tests compare against. Check `blas_available()` for the live path.

**Exercises**

1. Guess the byte counts first, then run §25.1 with shape (3, 4).
2. Predict with calculus, then run: seed `x` itself after
   `a = ag_mul(x, x)` and read `ag_grad_at(xid, 0)` after backward.
3. Run the included two-layer program; confirm it predicts 3, 5, 7, 9.
4. Convert a tensor with `flt_to_f32` and check its byte count halves.