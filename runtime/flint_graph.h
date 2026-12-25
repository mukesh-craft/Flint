// flint_graph.h - Keryx graph compiler (Batch 6).
//
// Compiles a tape subgraph (the ancestors of an output tensor) into an
// optimized, reusable forward plan: CSE, constant folding, dead-code
// elimination, linear-block fusion onto the fused Metal kernels, and a
// liveness-based buffer-reuse memory plan. Execution replays the plan
// into preallocated slot tensors - no per-node allocation on the hot
// paths (matmul/elemwise/fused-linear), which is where the time goes.
//
// Semantics: eager tape execution stays the default and the fallback.
// A compiled graph is a specialization: it captures leaf tensor pointers
// and shapes at compile time and refuses to run (NULL) when they change -
// callers recompile or fall back to eager. Forward-only: training stays
// on the eager tape (which already dispatches backward to Metal).
#ifndef FLINT_GRAPH_H
#define FLINT_GRAPH_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct FlintGraph FlintGraph;

// Compile the ancestor subgraph of output_id (a tape grad_id). Cached by
// structural hash + leaf identity: compiling the same graph twice returns
// the same object. NULL on failure (unknown id, unsupported shape).
FlintGraph* flint_graph_compile(int64_t output_id);
// Convenience for Flint: compile from a tensor handle.
void* flint_graph_compile_tensor(void* tensor);
// Execute. Returns the graph-owned output tensor (valid until the next
// run or free), or NULL when captured inputs no longer match (guarded
// dynamic-shape fallback: recompile or run eager).
void* flint_graph_run(FlintGraph* g);
void flint_graph_free(FlintGraph* g);

// Profiler counters (spec sections 3/13).
int64_t flint_graph_compiled_count(void);
int64_t flint_graph_run_count(void);
int64_t flint_graph_cache_hits(void);
int64_t flint_graph_guard_failures(void);
int64_t flint_graph_node_count(FlintGraph* g);
int64_t flint_graph_fused_count(FlintGraph* g);
int64_t flint_graph_folded_count(FlintGraph* g);
int64_t flint_graph_peak_bytes(FlintGraph* g);

#ifdef __cplusplus
}
#endif
#endif // FLINT_GRAPH_H
