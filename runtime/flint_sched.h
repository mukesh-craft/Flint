// flint_sched.h - diffusion noise schedulers (Batch 8 follow-up).
//
// DDIM (eta in [0,1], subsampled timesteps) and DDPM ancestral
// (fixed-small variance, all train timesteps) schedulers as pure
// tensor-step functions, separable from any UNet forward. Prediction
// types: epsilon, velocity, sample (x0). Schedules: linear and
// scaled_linear betas. The internal RNG is splitmix64 + Box-Muller
// seeded at creation, so a NULL noise tensor still gives a
// deterministic sequence for a given seed and call order; a caller
// supplied noise tensor (same size/dtype as x) is used verbatim.
// Handles are opaque and owned by the caller (kx_scheduler_free).
// Incompatible shapes/dtypes, out-of-range parameters and exhausted
// step indices return NULL with kx_data_last_error() set.
#ifndef FLINT_SCHED_H
#define FLINT_SCHED_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct KxScheduler KxScheduler;

enum { KX_SCHED_DDIM = 0, KX_SCHED_DDPM = 1 };
enum { KX_BETA_LINEAR = 0, KX_BETA_SCALED_LINEAR = 1 };
enum { KX_PRED_EPSILON = 0, KX_PRED_VELOCITY = 1, KX_PRED_SAMPLE = 2 };

// Create. beta_start/beta_end must satisfy 0 < start < end < 1 for
// linear, or lie in (0,1) as sqrt-space endpoints for scaled_linear.
// DDIM: 1 <= steps <= num_train_timesteps. DDPM ancestral requires
// steps == num_train_timesteps (exact posterior). eta is DDIM-only
// in [0,1]. Returns NULL on invalid parameters.
KxScheduler* kx_scheduler_create(int64_t kind,
                                 int64_t num_train_timesteps,
                                 double beta_start, double beta_end,
                                 int64_t beta_schedule,
                                 int64_t num_inference_steps,
                                 double eta,
                                 int64_t prediction_type,
                                 uint64_t seed);
void kx_scheduler_free(KxScheduler* s);
int64_t kx_scheduler_num_steps(KxScheduler* s);
int64_t kx_scheduler_timestep(KxScheduler* s, int64_t step_idx); // train t or -1
double kx_scheduler_alpha_cumprod(KxScheduler* s, int64_t train_timestep); // NaN if invalid

// One sampling step at step_idx (0-based, in scheduler order).
// model_out and x must have identical size (and dtype); noise, when
// non-NULL, must match x's size and dtype. Returns a new tensor with
// x's shape/dtype (caller destroys with flt_destroy), or NULL.
void* kx_scheduler_step(KxScheduler* s, int64_t step_idx,
                        void* model_out, void* x, void* noise);

#ifdef __cplusplus
}
#endif
#endif // FLINT_SCHED_H
