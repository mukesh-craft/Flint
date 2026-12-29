# Keryx - Implementation Plan (from complete project plan, 568 lines)

Source of truth: the complete Keryx project plan (sections 1-14 + final
objective). Every requirement from that document is mapped below to a
batch. Nothing is dropped; order follows the spec's own roadmap
(section 12) with the Metal engine pulled forward, because Batch 1's
mandate is: real Metal kernels and real measured performance first.

Target hardware (section 14): Apple M5, 16 GB unified memory - this
machine. Backend architecture stays portable (CPU fallback everywhere).

Known limitations, gaps, deferred items, and unsupported variants are
tracked separately in LIMITATIONS.md (same directory).

## API contract (section 2)

- import keryx as kx ; kx.nn / kx.optim / kx.data / kx.models / kx.quant / kx.infer
- kx.data.load(..., task="causal_lm"), kx.nn.Transformer(preset="small", ...),
  model.fit(data, epochs=, batch=, lr=), model.save("*.kx")
- kx.models.load("models/model", device="auto", quant="int4"), model.generate(prompt, max_tokens=)
- Custom kx.nn.Module subclasses with forward(x); operators + - * / @ indexing slicing
- device="auto" picks best backend; shape-aware errors; stable public API
  over changing backends. Flint syntax only - no second DSL (section 2).

## Batches

### Batch 1 - Metal foundation + core kernels (DONE, this batch)
Spec: section 3 (backends, profiler hooks), 4A/4D (pools, unified memory),
5 (matrix engine items 1,2,3,5,6,8 + rules), 10 (validation), 13 (bench vs
Accelerate), 14 (M5 target). Phases 2+3 of section 12, accelerated.

Files (Flint/keryx/backends/metal/):
- kernels.metal - tiled GEMM 64x64/threadgroup tile (normal + transposed-B
  weight layout, no transpose copies), batched GEMM, fused bias+activation
  epilogues (relu/gelu/silu/sigmoid/tanh), GEMV (float4, 4 accumulators,
  simd_sum reduction) for decode, INT8 and INT4 weight-only GEMM with
  on-the-fly dequantization and per-channel scales, elementwise add/sub/
  mul/div, activation, fused bias+act, two-stage global sum, per-row
  softmax / LayerNorm / RMSNorm (one simdgroup per row), embedding lookup.
  Bounds-checked indexing everywhere; zero-padded edge tiles so odd and
  tiny shapes are exact (verified down to 1x1x1).
- kx_metal.h / kx_metal.mm - narrow audited C ABI (section 10): zero/NULL/
  overflow/device-limit validation returns error + falls back, never a
  crash. Unified-memory shared buffers (one copy, section 4D), size-class
  reusable buffer pool (no per-op allocation, section 4B), resident
  weight handles (kx_buf_* + *_buf ops), pipeline cache, one command
  queue, GPU timestamp of last dispatch. Library loads predecessor
  default.metallib in production, else compiles kernels.metal at runtime
  (verified working on the M5).
- bench_metal.mm + Makefile - correctness gate vs double-precision CPU
  reference (28 checks incl. odd shapes, transB, fused epilogues, quant
  dequant reference, OOB embedding rejection, pool-reuse stability,
  NULL/zero rejection) and benchmarks vs Accelerate sgemm / naive CPU.

Measured on Apple M5 (median of reps, full run):
  correctness 28/28 PASS
  GEMM 1024^3  metal ~1.77-2.19 ms (982-1213 GFLOPS) vs Accelerate ~1100 GFLOPS (parity, run-to-run variance)
  GEMM 2048^3  metal 962 GFLOPS vs Accelerate 670 GFLOPS (1.44x)
  GEMM 4096^3  metal 594 GFLOPS vs Accelerate 963 GFLOPS (0.62x)
  GEMV 4096x4096 metal 40-47 GB/s vs naive CPU ~4 GB/s (9.9-11.8x); 2048x8192 up to 54 GB/s (13.5x)

### Batch 2 - Metal kernel completeness + GEMM tuning (DONE)
- Bigger GEMM tiles (128x128, float4 loads, swizzled threadgroup layout,
  8x4 register blocking), tile-size selection by shape from measured
  table (section 5 rules: benchmark launch overhead too; auto-select
  fastest correct kernel per workload).
- FP16 GEMM path (half storage, f32 accumulate) where supported.
- Flash-style attention kernel (tiled, online softmax, no materialized
  S-dim matrix; section 7B) + fused attention decode step on GEMV.
- Conv1D/2D kernels (or im2col+GEMM where measured faster).
- MPSGraph baseline in bench (section 13 compare set).
- Command-buffer batching API: enqueue N ops, one commit (kills the
  small-size launch overhead measured in Batch 1).
Gate: no regression on Batch 1 correctness; 4096^3 at least at parity
with Accelerate or documented reason; every kernel bound-checked.

**Batch 2 results (measured, full bench run, 39/39 correctness PASS):**
- GEMM v2 (128x64 tile, 8x4 blocking) beats v1 at 4096^3 (723 vs 609 GFLOPS)
  and ties at 2048^3; auto heuristic selects v2 only when M,N >= 2048.
- MPS baseline (MPSMatrixMultiplication): 1486 GFLOPS at 1024^3, which
  beats Accelerate sgemm (~1099) and our tiled kernel (~1071, parity with
  Accelerate).
- Command batching: 20x 256^3 GEMM end-to-end 4.77 ms batched vs 11.33 ms
  as singles (2.4x).
- FP16-input GEMM, flash attention (online softmax, D<=128; BH8 S512 D64
  causal in 3.17 ms host-API incl. copies), direct Conv2D NCHW: all
  correctness-gated vs CPU references incl. odd/causal/padded cases.

### Batch 3 - Flint tensor integration (section 3 tensor/runtime, 4E Aegis) (DONE)
- Wire kx_metal into flint_tensor/flint_blas dispatch: f32 tensors run on
  Metal via resident handles, device="auto" selection, CPU fallback.
- Tensor storage keeps Aegis generation/ownership validation; views hold
  storage handles; no unsafe mutation of shared storage (sections 4E, 10).
- Profiler plumbing: per-kernel GPU ms, pool bytes, peak memory (section 3).
- Flint-facing surface in keryx/api/tensor.fl building on existing runtime.

**Batch 3 results (measured):**
- Flint f32 matmul dispatches to Metal via runtime/flint_metal.c (weak
  kx_* probe, same pattern as OpenBLAS in flint_blas.c). Selection:
  DEVICE_METAL pin (flt_to_metal) always Metal, DEVICE_CPU never,
  DEVICE_AUTO (new default) Metal above 2^27 FLOPs (512^3 scale);
  env FLINT_DEVICE=cpu|metal and FLINT_METAL_MIN_FLOPS override.
- Resident operand handles cached by tensor pointer; invalidated on
  every mutator in flint_tensor.c (set/set_all/fill/copy/rand/data
  access/in-place ops), on flt_destroy, and wholesale on adam/sgd step.
- JIT: libkx_metal.dylib dlopen'd (non-fatal when absent). AOT: kx_metal.o
  + Metal/Foundation/-lc++ linked only for tensor-using programs.
  Non-macOS / unlinked builds: weak symbols resolve NULL, CPU path as
  before - no behaviour change. kernels.metal is located next to the
  dylib via dladdr, so cwd does not matter.
- Flint surface: metal_available/backend/calls/fallbacks/gpu_ms/
  pool_bytes builtins, flt_to_metal/flt_device, and
  import "keryx.api.tensor" (kx_gpu_matmul/kx_matmul/kx_on_metal/
  kx_metal_live) - import verified working.
- Gate tests/test_metal.sh 6/6: AUTO small stays CPU, pinned Metal
  exact (128), mutation invalidation exact (256), oracle diff 0,
  512^3 AUTO crosses to Metal, GPU ms recorded. Identical output via
  JIT (./flintc) and AOT (./flint run).
- Regressions: t_ai_tensor exact values unchanged, simple_nn and
  nn_two_layer still converge to 3/5/7/9. tests/test_ai.sh now
  25 passed / 0 failed (fixes landed with Batch 3 follow-up: macOS
  BLAS-availability probe + Accelerate framework for direct C links,
  gradcheck link gains runtime.o/flint_aegis.o/kx_metal.o, xor golden
  updated to the deterministic exact result, t_format.fl argument
  order corrected for formatd2(double,i64), t_chkpt.fl uses
  temp_dir(), toml_check.c gains <stdlib.h>). The portable mode
  passes against Accelerate cblas symbols.

### Batch 4 - Autograd on Metal (section 3 autograd, section 12 phase 4) (DONE)
- Backward kernels / GEMM-transpose compositions for every Batch 1-2 op;
  gradient accumulation; finite-difference gradcheck gate for all
  differentiable ops (section 13 release gate).
**Batch 4 results (measured; bench 55/55 PASS, all Flint gates pass):**
- Autograd backward on Metal, integrated into the tape (not a side path):
  ag_backward dispatches f32 nodes to Metal via runtime/flint_metal.c
  helpers - matmul dA/dB (transpose-mode GEMM kernels, all 4 storage
  combos correctness-gated), mul (both chains), relu/sigmoid/tanh/exp/
  log/neg (fused unary backward kernel). Operands come from the tape's
  f64 snapshots widened exactly as the CPU rules read them; results
  convert back to f64 grad buffers. f64 tensors never take this path.
  Gating: FLINT_METAL_AUTOGRAD=0 disables; thresholds 65536 elems /
  2^22 MACs. Counter: metal_bwd_calls().
- Gate tests/test_metal_autograd.sh: same deterministic f32 program
  (relu(A@B)*S, 256^3) run Metal-off vs Metal-on: 5 backward dispatches,
  all sampled gradients agree within 2e-3 rel (printed values identical).
- tests/test_ai.sh still 26 passed / 0 failed incl. C gradcheck
  (53 analytic-vs-numeric checks) - f64 tape fully preserved.
- Core GEMM findings (4096^3, this machine, run variance +-20%):
  FP16 simdgroup_matrix is the fast core: production v4 kernel
  (threadgroup-staged, edge-safe scratch store) wired into
  kx_metal_matmul_f16 with tiled fallback: 1062 GFLOPS @4096^3 and
  1385 @2048^3 host-API incl. copies; resident prototype 1531 @4096^3.
- Production routing: Flint forward AUTO threshold raised to the
  measured 2048^3 crossover (2^34 FLOPs), so mid-size f32 matmuls run
  on CPU BLAS where BLAS is faster, explicit flt_to_metal still forces
  Metal at any size, and FP16 inference (Batch 7) uses the simdgroup
  core.

### Batch 5 - NN, optimizers, training (sections 3, 8; phases 6) (DONE)
- Layers: Linear, Embedding, Sequential/Module, Conv1/2/3D, pooling,
  dropout, LayerNorm/RMSNorm/BatchNorm, ReLU/GELU/SiLU/Softmax, MHA/GQA,
  Transformer encoder/decoder, RNN/GRU/LSTM, ViT blocks, positional/RoPE.
- SGD/Adam/AdamW, LR schedulers, grad clipping+scaling+accumulation,
  CE/MSE/BCE losses, mixed precision (section 4C: f32/f16/bf16/int8/int4,
  fp8 later), gradient checkpointing, seeds/determinism.
- model.fit() and custom loops; checkpoint save/resume (atomic, hashed -
  section 10); LoRA/QLoRA fine-tuning hooks.

**Batch 5 results (measured; bench 59/59, gradcheck 142/142 ASan-clean,
all Flint gates pass):**
- Tape ops completed to production coverage: div, sqrt, pow, transpose,
  reshape2d, gelu, silu, softmax, layernorm, rmsnorm, cross-entropy, BCE,
  embedding - each with a correct backward rule (finite-difference
  verified in tests/gradcheck.c, now 142 checks: every new rule incl.
  LN/RMS gain+bias grads and embedding scatter-add vs numeric).
- Two latent broadcast bugs fixed at the core: forward _binary_op used
  i % size indexing (wrong for leading-dim broadcast); backward leaf
  reduction assumed contiguous repeats (wrong for bias rows). Both now
  use generic trailing-aligned index mapping (forward + reduction).
- ASan gradcheck caught two real bugs in the new code before shipping:
  CE/BCE backward sized gradients by the scalar output instead of the
  input, and CE ignored the incoming grad_out[0] scale. Fixed.
- Optimizers: AdamW (decoupled decay) + adam_set_lr/get_lr for schedules
  (cosine/step/exp helpers in kx.optim), grad-norm clipping helpers,
  loss-scaler policy fn, flt_srand seeding. Fixed a crash-class bug:
  adam_step/sgd_step wrote w->data unconditionally - NULL for f32
  params; both now branch by dtype (f32 training actually works now).
- Metal backward extended: unary modes sqrt/pow/gelu/silu (erf via
  Abramowitz-Stegun in-kernel), div backward composed from Metal
  mul/div kernels in the bridge. LN/RMSNorm/
  softmax/CE backward rules are CPU tape rules (correct, verified);
  their f32 forwards already run on Metal kernels from Batch 1/2.
- Flint API: keryx/api/{nn,optim,train}.fl (kx_linear/mlp2/activations/
  norms/embedding/CE/BCE, AdamW+schedules+scaler, zero-grads/clip/
  atomic checkpoint save via tmp+rename). End-to-end proof:
  examples/metal_classifier.fl trains 8->16->2 on synthetic data to
  256/256 correct, loss 0.777 -> 1.8e-9 (JIT and AOT).

### Batch 6 - Compiler + memory planner (sections 3, 4B, 6; phase 5) (DONE)
- Eager mode stays default. Compiled mode: trace/capture, shape+dtype
  inference, constant folding, DCE, CSE, operator fusion (mapped onto
  Batch 1-2 fused kernels), layout + device placement, kernel selection,
  static-shape specialization with guarded dynamic fallback, graph cache.
- Memory pools per section 4A (parameter/activation/workspace/gradient/
  optimizer/KV-cache/dataset) with liveness-based reuse, in-place only
  when aliasing rules prove safety, activation checkpointing.

**Batch 6 results (measured; bench 59/59, gradcheck 147/147 ASan-clean,
all Flint gates pass):**
- Graph compiler (runtime/flint_graph.c): capture ancestor subgraph by
  creator links (binary search, output_id order = topological), CSE via
  open-addressing hash-consing, constant folding through the shared
  ag_forward_node dispatch (tape snapshot semantics preserved), DCE to
  fixpoint, fusion of [matmul+bias+act] onto the fused Metal kernel and
  [elem+act] chains (single-use checked), liveness memory planning with
  best-fit slot reuse (peak bytes computed exactly, slots reused across
  runs - zero allocation per run on hot paths), structural cache (8
  entries, hash + leaf identity) and guarded execution (shape/pointer
  mismatch returns NULL for eager fallback, never wrong results).
- Execution writes directly into slot tensors: Metal fused-linear and
  bridge matmul for f32, BLAS into slot for CPU matmul shapes,
  flt_elem_bin_into for elementwise, in-place bias+act. Exported
  ag_forward_node is shared with checkpoint restore (one forward
  implementation).
- Activation checkpointing on the training tape: ag_checkpoint_segment
  drops segment-internal operand snapshots (repacked, boundary kept),
  ag_backward recomputes the segment before traversal. Verified:
  snapshot bytes drop, gradients numeric-identical (gradcheck b5 ckpt
  cases pass under ASan).
- End-to-end gate (tests/test_metal_graph.sh): compiled MLP forward
  (512x1024 @ 1024x1024 gelu -> 256) agrees with eager (sum 641.04 both)
  and runs 99 ms vs 183 ms eager for 10 iterations (1.85x), fused=1,
  peak planned 2621440 bytes. A bug found here during development
  (const leaves materialize f64, fused exec fell back to a wrong plain
  op) is fixed by explicit mixed-dtype handling in the fused kernel -
  the small-case eager/graph values now match exactly.
- Flint surface: kx_compile / kx_graph_run / kx_graph_free + stats
  (kx_graph_fused/nodes/peak/runs/compilations/cache hits/guard fails).

### Batch 7 - Inference engine + formats (section 7; phase 7) (DONE)
- Pipeline: validate dir/file, inspect metadata, load arch+config,
  tokenizer/processor, map weights, quantize/select precision, compile,
  allocate weights/workspace/caches, prefill, decode, stream.
- Formats in spec order: Safetensors (primary; sharded + partial loads),
  GGUF quantized import, ONNX interchange, native .kx checkpoint,
  PyTorch .pt/.bin conversion only - never execute untrusted pickle.
- Hard rule (section 7A): weights without matching arch/config/tokenizer
  mapping = clear compatibility error, never silent load.
- LLM: paged/block KV cache, prefill/decode split, prefix caching,
  continuous batching, sampling kernels (top-k/top-p/temp/repetition),
  streaming, mmap/streamed weight loading, memory budgets + eviction.
- Model-family paths (section 7C): LLM, embedding, classifier/CNN, ViT,
  diffusion, audio, multimodal, tabular - specialized, not one generic path.
- Deployment API: generate/embed/predict/classify/transcribe/transform/
  stream/serve + info()/memory()/profile() (tokens/s, TTFT, peak memory).

**Batch 7 results (measured; bench 62/62, all Flint gates pass):**
- Formats (runtime/flint_formats.c): safetensors via mmap (sharded
  index supported, shard traversal rejected), GGUF v2/v3 with full KV
  parse + alignment, native KXCF (atomic tmp+rename writer). Every
  offset/length/count bounds+overflow checked; duplicate tensors,
  truncated files and bad magic are clean errors (gate-verified).
  Unified TensorSource feeds the loader; source closes after load
  (weights copied to owned buffers - no dangling mmap pointers).
- GGUF quantized GEMM kernels (Q8_0/Q4_0/Q4_1 block dequant in-kernel,
  bench-verified vs independent dequantizer) and CPU dequantizer
  fallback in the loader for any dtype/shape combination.
- Inference runtime (runtime/flint_infer.c): llama decoder (HF +
  GGUF name mapping, GQA, RoPE, RMSNorm, SwiGLU, tied embeddings) and
  bert encoder (post-LN, pooled embed); byte fallback tokenizer and
  tokenizer.json BPE (byte-level merges + added tokens); GGUF BPE
  tokenizer from kv arrays; block-pooled KV cache (16-token blocks,
  free-list reuse, byte budget from FLINT_KX_KV_BUDGET_MB default
  512MB) with 1-entry prefix snapshot reuse; sampling with temperature/
  top-k (quickselect)/top-p/repetition penalty and seeded xorshift RNG.
  Hot path is allocation-free: preallocated workspace buffers, packed
  quantized weights resident, Metal kernels via the bridge with CPU
  fallbacks. LoRA merge at load for unquantized bases (PEFT naming).
- Numeric gates (tests/test_metal_infer.sh, fixtures regenerated
  deterministically): safetensors AND gguf-q8_0 logits for prompt "A"
  match an independent numpy forward to <5e-3 rel (0.935336/0.945067
  first logits); generation deterministic across runs; bert pooled
  embed matches numpy reference; ONNX Gemm+Relu exact (4.5,0,3,0);
  serve() answers POST /generate over HTTP; bad paths/files fail
  cleanly with kx_last_error(). A fixture-writer offset bug found by
  the GGUF gate (offsets must skip alignment padding) was fixed in the
  generator; the C loader implements the spec correctly.
- ONNX: hand-written protobuf wire reader, initializer tensors,
  MatMul/Gemm/Add/Sub/Mul/Div/Relu/Sigmoid/Tanh/Exp/Log/Sqrt/Gelu/
  Silu/Softmax/Reshape/Flatten/Transpose/Concat/Identity executed on
  the Flint tensor runtime.

**Open-weight expansion (follow-up, all numerically gated):**
- BF16 end-to-end (safetensors + GGUF type 30): converted at load to
  f32; tiny_llama_bf16 logits match numpy bf16-rounded reference.
- Architectures: mistral/qwen2/qwen3 (incl. per-head QK-norm), phi
  (partial rotary), gemma (norm (1+w), embed sqrt(hidden) scale,
  logit/attention softcapping), falcon (parallel residual flag),
  mixtral + qwen2moe MoE (router softmax, top-k renormalized, expert
  FFN scatter-add over selected rows) - each with a tiny safetensors
  fixture whose logits match an independent numpy forward, including
  a 2-token Qwen case exercising QK-norm + RoPE + causal attention.
- GGUF K-quants Q2_K/Q3_K/Q4_K/Q5_K/Q6_K: C dequantizers written from
  the ggml layouts and verified element-for-element against gguf-py
  0.18 dequantize on identical packed bytes (max err ~1e-8); loader
  dequantizes K-quants at load (packed kernels remain for Q8_0/Q4_*).
  A tiny mixed Q4_K/Q5_K/Q6_K GGUF fixture matches numpy logits.
  The same ground-truth check caught and fixed a real Batch 7 bug:
  Q4_0/Q4_1 nibble layout is half-block interleaved (not sequential
  pairs) and Q4_1 is unsigned q*d+m - C dequantizer, Metal kernel and
  bench reference all corrected to the gguf spec.
- Tokenizers completed: SentencePiece unigram (Viterbi DP with byte
  fallback, GGUF llama tokens/scores) and WordPiece (tokenizer.json
  type dispatch), HF Unigram JSON vocab arrays. Fixtures gate exact
  encode ids for SP ("hello world" -> word pieces) and WordPiece
  ("hellos world" -> hello/##s/world) plus a WordPiece embed check.
- ASan harness (tests/infer_check.c, in the infer gate): every loader,
  generation, embed, ONNX and malformed-input path runs clean under
  AddressSanitizer.

### Batch 8 - Data, tokenizers, model ecosystem (sections 9, 12 priorities) (DONE - data pipelines)
- Data layer (runtime/flint_data.c, runtime/flint_media.c; gate
  tests/test_data.sh PASS, ASan+UBSan clean, AOT and JIT verified):
  streaming CSV (quoted fields, CRLF, blank-line skip), TSV (real tab
  delimiter), JSONL (DOM-backed scalar/object/array records), text and
  Parquet readers - one record resident at a time, malformed records
  error with the record index or are skipped+counted (skip_bad).
  Parquet decodes natively in runtime/flint_parquet.c (one row group
  resident at a time). No python3/pyarrow at runtime;
  verified against pyarrow-generated plain/snappy/dictionary/typed/
  nullable fixtures plus gzip-rejected and truncated cases.
- Batching/preprocessing: kx_read_batch streams f32 [rows,cols] with a
  checked 2^28-element cap, fixed-window shuffle reservoir (sticky
  base-error propagation, each row emitted exactly once), pad-to-len +
  attention mask, tensor row slicing (memcpy rows, shape/product
  validated before any read).
- Media: PPM P3/P6 (maxval 1..65535, streamed) and BMP 24/32-bit
  BI_RGB (bottom-up and top-down) decode natively; PNG/JPEG/video
  decode in an ffmpeg child over a pipe (ffprobe dimensions first,
  argv exec, no shell, no image-library ABI linked); bilinear resize,
  strict crop, (v/255-mean)/std normalize, horizontal flip. WAV
  PCM 8/16/24/32 + float32/64 (RIFF/RIFX, WAVE_FORMAT_EXTENSIBLE,
  1..8ch mono mix, chunk bounds checked against the real file length),
  linear resampling, and an iterative radix-2 FFT log-mel
  (Hann, HTK filterbank, log(E+1e-10); silence floor verified).
  Every allocation is dimension-checked against a 2^26-element cap
  BEFORE calling the unchecked tensor constructors; truncated,
  oversized and malformed inputs return NULL with kx_data_last_error()
  set, never clamp silently. Flint surface: 26 kx_* builtins
  (kx_open_csv/jsonl/text/parquet, kx_read_next/record_*, kx_read_batch,
  kx_reader_shuffle_wrap, kx_pad_ids, kx_attention_mask, kx_tensor_rows,
  kx_load_image/resize/crop/normalize/flip, kx_load_wav_tensor,
  kx_resample_audio, kx_mel_spectrogram, kx_load_video_frames).
- Tokenizers shipped in Batch 7 (BPE, SentencePiece unigram, WordPiece
  loaders + encode/decode/embed gates).
- Batch 8 follow-ups (same gate, all verified): augmentation
  (flip_v/rotate90/brightness/contrast/seeded random crop+flip,
  audio gain) and a threaded bounded prefetch reader (condvar queue,
  join-on-close, sticky errors); byte-level BPE trainer
  (runtime/flint_bpe.c: streaming line scanner, incremental pair
  counts + inverted index + lazy heap, deterministic tie-breaks,
  vocab.json/merges.txt/tokenizer.json export, byte-identical
  reruns verified); DDIM/DDPM schedulers (runtime/flint_sched.c,
  exact-step oracles); ViT + Whisper + diffusers-shaped UNet
  inference (runtime/flint_models.c) verified against independent
  NumPy oracle forwards on tiny safetensors fixtures (logits/encode/
  greedy-ids/UNet output all match).
- Regression sweep after Batch 8: test_ai 26/26, test_api PASS,
  test_metal 6/6, metal-autograd/train/graph fail=0, metal bench
  62/62, test_metal_infer fail=0, test_data PASS (ASan harness
  data-check: ok over CSV/TSV/JSONL/text/Parquet/PPM/BMP/PNG/JPEG/WAV/
  mel/video + malformed/truncated inputs), UBSan clean.

### Batch 9 - Production hardening (sections 10, 13; phase 9) (IN PROGRESS - gate landed)
- Gate tests/test_batch9.sh PASS: deterministic binary-parser fuzz
  replay (700 mutated cases over CSV/JSONL/text/Parquet/JSON/image/
  WAV/safetensors/GGUF/model/ONNX seeds under ASan+UBSan, zero
  findings), caps/sha checks via test_data, TSan-clean prefetch,
  RSS churn (ViT reload x12 delta 7MB, UNet forward x15 delta 0.1MB,
  bounds 64MB), seeded release gate, source audits.
- Parser fixes from the audit: ONNX numel overflow + data-length
  enforcement, Transpose perm / Concat axis / Flatten axis / Reshape
  shape validation (all were OOB paths); CSV field + JSONL/text line
  16MiB caps with resync; streaming SHA-256 file verification
  (flint_crypto ctx API + kx_sha256_file_hex/kx_verify_sha256_file).
- Supply-chain/serve hardening: package dep names/URLs validated
  before any filesystem use (traversal + git-option injection) and
  git clone uses --; kx_model_serve binds loopback by default
  (FLINT_KX_SERVE_BIND=0.0.0.0 opts out), client errors are generic
  (no kx_last_error reflection); Metal buffer pool capped (KX_METAL_POOL_MAX_MB,
  default 512MiB, drop-on-release, live handles untouched);
  kx_load_budget enforces a resident weight budget at load.
- No-python/no-shell audit: Batch 7-9 runtime libs spawn only
  argv-exec ffmpeg/ffprobe (media) - grep gate enforces it.

### Batch 10 - Tape completeness, Module/fit, DataFrame bridges, .pt + native serialization (DONE)
- Dropout tape op (AG_DROPOUT): forward draws the mask once from the
  runtime RNG and records it in the node extra; backward scales by
  the same mask and checkpoint replay reuses it (seeded runs
  reproduce bit-exactly). Conv tape (AG_CONV2D): dInput (transposed
  conv), dWeight and dBias from operand snapshots, stride/padding
  and no-bias supported. MAE and Huber (delta) tape losses join
  MSE/CE/BCE (MSE also gained a tape op). All finite-difference
  verified in tests/gradcheck.c run_batch10 (282 checks).
- Module/fit API (keryx/api/module.fl): kx_mlp2_new/forward/fit over
  tracked params + generic kx_model_fit(fwd: fn(ptr)->ptr, ...) for
  custom modules written as closures - Flint's idiom for the
  section-2 Module/fit shape (codegen still targets the real tape).
- Optimizer-state checkpoints: versioned KXAD/KXSG files (moments,
  velocities, hyperparams, step counter; count/size validated on
  load before any mutation) + kx_checkpoint_save_adam/sgd in
  train.fl. Resume is bit-identical (gradchecked). Also fixed SGD
  add_param wiping earlier velocities, and registered the existing
  ag_sub/ag_sum/ag_mean C wrappers for Flint.
- DataFrame bridges (std/dataframe.fl): df_read_jsonl/df_read_parquet
  stream the native C readers (JSONL gained first-object schema
  alignment + header accessors in flint_data.c) with CSV-parity type
  inference; df_train_test_split/df_split_stratified (seeded),
  df_scale_minmax/standard/robust, df_date_features (ISO dates,
  dow/doy). test_dataframe regression green.
- External inference: PyTorch .pt (zip torch.save) is a tensor
  source - STORE+DEFLATE (own inflate), bounded pickle-subset VM
  (no callable execution), storage persistent-ids, strided tensors
  de-interleaved, unaligned storage copied owned. tiny_llama_pt
  logits match the safetensors oracle exactly; malformed files are
  clean errors and ASan-fuzzed via the Batch 9 harness (pt seeds).
  Legacy non-zip .pt and TF SavedModel remain clean errors.
- Native model serialization: kx_save_native4 (named tensors +
  embedded config, atomic KXCF via kx_write_native) exposed to
  Flint (train.fl kx_model_save_native4, module.fl
  kx_mlp2_save_native); single-file KXCF loads standalone (embedded
  architectures[]/dims resolved from meta, KXCF record alignment
  copied owned). pt->KXCF conversion and logits verified in gate.
- Gate tests/test_batch10.sh PASS (ASan+UBSan C harness, gradcheck,
  module/DataFrame/.pt/KXCF Flint demos, dataframe regression).
### Batch 11 - Transformer training primitives + parameter registry (DONE)
- Attention tape op (AG_ATTENTION): 2-D projections with internal
  head split (GQA repeat supported), optional additive mask operand,
  full dQ/dK/dV backward; RoPE tape op (AG_ROPE, interleaved pairs).
  Graph capture rejects >3-input nodes to eager fallback (GXNode
  in[3] bound). Finite-difference verified incl. masked/GQA/rope.
- nn.fl: kx_attention/kx_rope/kx_causal_mask/kx_rope_tables +
  kx_transformer_block{,_rope} (pre-norm). module.fl: kx_params
  registry (new/add/track/zero/clip/register_adam/sgd) so custom
  architectures scale past the fixed-4 fit slots.
- Tiny GPT (tests/t_transformer.fl): 1 block, RoPE, tied vocab head
  trained by next-token CE overfits an 11-token sequence (loss
  3.34 -> 0.00018, 250 full-batch Adam steps). Gate
  tests/test_transformer.sh PASS.
- Root-cause bug found via the fixture: flt_srand seeded only C
  rand(), leaving the runtime xorshift (flint_rand_f64) at its zero
  fixed point - xavier/he fills were constant and dropout dropped
  every element. flt_srand now seeds both streams; runtime RNG
  default state is nonzero and zero-guarded. All gates re-run green.
- Next candidates (not started): pooling tape op + recurrent
  (RNN/GRU/LSTM) tape ops for full PyTorch-layer parity; named
  registry (kx_params_add_named) feeding KXCF state_dict save/load;
  minibatch fit helper over kx_tensor_rows; train/eval mode plumbing
  for dropout. LibTorch backend evaluated and deferred: ATen CPU
  matmul is BLAS underneath (already linked), while the C++ ABI pin,
  binary size, and AOT/JIT link surface cost more than they return
  today; revisit only behind a measured op-coverage gap. Metal
  investment stays targeted: large fp32 GEMM already routes to BLAS
  at the measured crossover; next gains are a fused SDPA kernel and
  compiled-mode command batching for small-op launch overhead.
### Batch 12 - PyTorch parity gaps + Metal SDPA/session batching (DONE)
- Pooling tape ops (AG_MAXPOOL2D/AG_AVGPOOL2D): argmax-routed and
  uniform backward, overlap supported, finite-difference verified.
- Recurrent cells in nn.fl composed from tape primitives (no new C
  ops needed): kx_rnn_cell, kx_gru_cell (PyTorch gate convention),
  kx_lstm_cell returning [h,c]. C oracle finite differences sweep
  every parameter element (gradcheck 801 checks). Flint BPTT smoke
  trains all three cell types in t_batch12.fl.
- Named registry → KXCF state_dict: kx_named_params_* in module.fl
  over C kx_save_state_dict/kx_load_state_dict (strict by-name load
  with shape checks and dtype conversion, duplicate-name rejection).
- Minibatch fit: kx_model_fit_minibatch (per-batch step, grads scaled
  1/bs, deterministic per-epoch LCG shuffle).
- Train/eval modes: kx_train_mode/kx_eval_mode/kx_is_training
  (process-global, fit helpers save/restore); kx_mlp2 dropout now
  mode-aware via kx_mlp2_set_dropout + kx_mlp2_train/eval.
- Metal fused SDPA: new kx_sdpa2d_f32 kernel (online softmax,
  GQA-aware, additive mask) behind flint_metal_attention; tape
  attention forward uses it for all-f32 operands, CPU fallback and
  CPU tape backward unchanged. Verified vs CPU oracle in
  batch12_check (f32 tolerance 2e-3).
- Metal session command batching: kx_metal_batch_begin/end route a
  run of host-pointer ops onto one retained command buffer with
  deferred copybacks and held (non-pooled) buffers - one commit+wait
  total. All 21 copyback sites converted to copyBackLocked. Proven
  in batch12_check (16 independent matmuls, results exact vs CPU).
  Remaining: graph executor slot tensors are host tensors, so
  dependent-chain batching there still needs device-resident slots
  (executor rewrite); session API is the enabling layer and is
  correct today for independent-op runs.
- Gate tests/test_batch12.sh PASS.
## Section 11 structure mapping
api/->B3/B5, core/{tensor,autograd,graph,types}->B3/B4/B6,
compiler/->B6, runtime/{scheduler,executor,memory}->B3/B6,
backends/{cpu,metal}->B1 (metal) + existing Flint CPU runtime,
kernels/{matrix,attention,convolution,quantization}->B1/B2,
models/->B8, training/->B5, inference/->B7, formats/->B7,
tokenizers/->B8, security/->B1(validation)+B9, profiler/->B3/B9,
tests/benchmarks/examples per batch.

## Precision (section 4C)
f32 reference + Batch 1 shipping; f16 Batch 2; bf16 + int8/int4
inference (Batch 1 kernels exist, calibration+quality gates Batch 7).
Mixed precision keeps sensitive ops in f32.

## Non-goals honored
No second DSL (section 2). No mandatory compilation (section 6). No
pickle execution by default (section 7). No safety checks traded for
speed (section 10). No fixed 16 GB assumption in framework code beyond
configurable budgets (section 14).
