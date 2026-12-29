# Keryx - Known Limitations and Gaps

Canonical list of limitations, gaps, deferred items, and unsupported
variants previously recorded inline in PLAN.md. PLAN.md retains
results and measured numbers; the caveats live here. Organized by
the batch/section where each was recorded. Wording follows PLAN.md.

## API contract (section 2)

- The section-2 namespace form (import keryx as kx; kx.nn/kx.optim/
  kx.data/kx.models/kx.quant/kx.infer, model.generate) is a target,
  not yet existing. Batch 10 landed the Module/fit half in Flint
  idiom (keryx/api/module.fl: kx_mlp2_new/kx_mlp2_fit and generic
  kx_model_fit over fn(ptr)->ptr forwards); Flint has no classes or
  methods, so custom modules are closures over tracked tensors.

## Batch 1 - Metal foundation

- This machine has Command Line Tools only - no metal CLI; kernels.metal
  is compiled at runtime instead (verified working on the M5).
- Small sizes are launch-overhead dominated (one commit+wait per op);
  GPU kernel time at 256^3 is 0.066 ms vs 0.43 ms wall. Fix tracked as
  Batch 3 compiled-mode command batching.
- GEMM 4096^3 at 0.62x Accelerate (594 vs 963 GFLOPS), tile tuning
  deferred to Batch 2.
- Deferred within section 5 (Batch 2): convolution and attention
  kernels (item 7), Metal 4 inline tensor / cooperative matrix path
  (investigate on M5, optional per spec), FP16 kernel path,
  MPS/MPSGraph baseline compare.

## Batch 2 - Kernel completeness

- GPU clocks vary noticeably between runs; treat +-20% as noise band.
  The 1024^3 crossover is within run-to-run variance.
- MPSGraph compare deferred to Batch 9 (MPSMatrix used in Batch 2).
- 4096^3 remains 0.74x Accelerate (728 vs 978 GFLOPS): documented gap.
  Next levers in order: float4 vectorized tile loads, threadgroup
  swizzling, then Metal 4 cooperative-tensor path.
- Dependent-op chaining inside one command batch needs handle-based
  buffers (Batch 3 graph executor), not host pointers.

## Batch 3 - Flint tensor integration

- libopenblas is not installed on this Mac; the blas(openblas) check is
  the sole SKIP (portable mode passes against Accelerate cblas).
- Known limit: metal_pool_bytes counts the host-op pool only; resident
  handles bypass it (handle-byte accounting is Batch 9 profiler work).

## Batch 4 - Autograd on Metal

- float4-vectorized tiled loads measured no win (kept as v3 explicit
  option, not auto-selected); FP32 simdgroup_matrix is a dead end
  (~245 GFLOPS, correct but slow; not shipped).
- FP32 4096^3 gap remains (tiled Metal ~728 vs Accelerate/OpenBLAS
  ~971 GFLOPS). Remaining fp32 lever is an MPS-style kernel study,
  tracked in Batch 9 hardening.
- This SDK lacks device erf (Abramowitz-Stegun approximation used
  in-kernel for gelu backward).

## Batch 5 - NN, optimizers, training

- Remaining gaps: Metal LN backward kernel (Batch 9 perf). Pooling
  tape ops, recurrent cells (RNN/GRU/LSTM), named state_dict
  save/load, minibatch fit, and train/eval modes all landed in
  Batch 12. Graph-executor command batching for dependent chains
  still needs device-resident executor slots (Metal session batching
  API landed in Batch 12 for independent-op runs). LN/RMSNorm/softmax/CE backward rules are CPU
  tape rules; their f32 forwards already run on Metal kernels from
  Batch 1/2. (Resolved in Batch 10: dropout tape op, conv tape
  backward, MAE/Huber/MSE tape losses, optimizer-state checkpoints.)

## Batch 6 - Compiler + memory planner

- Non-hot ops use ag_forward_node temporaries.
- Honest limits: compiled mode is forward-only (training stays on the
  eager tape); graph handles are cache-borrowed (free via
  kx_graph_free); layout/device placement beyond dtype+threshold
  kernel selection is Batch 7/9.

## Batch 7 - Inference engine + formats

- ONNX executes a supported-op subset only; anything else is a clear
  unsupported-op error (no silent wrong answers).
- Documented limits:
  - GGUF SentencePiece tokenizers are rejected with a clear error
    (BPE GGUF and safetensors+tokenizer.json supported).
  - serve() is serial single-sequence (continuous batching deferred
    to Batch 9).
  - ONNX axis != last softmax and external tensor data are clear errors.
  - device= param is validated but Metal is auto-selected when present
    (FLINT_DEVICE env governs Flint tensor dispatch).
- DeepSeek (MLA) and GGUF stacked-expert MoE are clear errors.
- PyTorch .pt is supported only as zip torch.save (STORE/DEFLATE,
  pickle-subset VM, typed storages); legacy non-zip .pt, TorchScript
  archives, quantized/meta/sparse tensors, and TensorFlow SavedModel
  checkpoints are clean errors (convert to safetensors/ONNX first).
- ASan harness runs with leak check off for intentional process caches.

## Batch 8 - Data, tokenizers, model ecosystem

- Parquet native reader subset: flat schemas, DATA_PAGE_V1,
  PLAIN/(RLE_)PLAIN_DICTIONARY, UNCOMPRESSED+SNAPPY raw block;
  unsupported codec/encoding/page is a clear error at open/read.
- Limits: Whisper is greedy, single-window mel only; UNet is N=1,
  diffusers naming with shape-derived config (SDXL/ControlNet/class
  conditioning rejected); scheduler DDPM requires all train steps.
- Remaining: VAE/text-encoder companions for end-to-end SD, beam
  search, real-checkpoint parity runs (tiny-fixture oracles are
  self-consistent by construction).

## Batch 9 - Production hardening

- libFuzzer campaign runs only where the toolchain ships libFuzzer;
  this host clang lacks libclang_rt.fuzzer_osx.a, so it skips loudly
  (deterministic replay still runs).
- By-design exceptions to the no-python/no-shell posture:
  language-level flint_command (system/popen) and pyruntime PyRun_*
  in runtime.c/pyruntime.c, rejected under --strict-agent where
  applicable.
- Remaining Batch 9 work / limitations:
  - tensor _alloc abort-on-OOM (flint_panic) needs a call-site audit
    before the serve/training APIs can fail cleanly instead of
    aborting under memory pressure.
  - graph cache has no refcount/eviction (8 fixed slots, not cached
    beyond).
  - KV cache fails cleanly at FLINT_KX_KV_BUDGET_MB (512MiB default)
    but has no eviction.
  - test_sanitizers.sh has host toolchain emit flakes here
    (nightly-only upstream; Batch 9 gate fails only on genuine
    sanitizer findings).
  - real-checkpoint parity + quantized quality/perf and end-to-end
    performance measurements remain.

## Precision (section 4C)

- fp8 is later, hardware-gated.
