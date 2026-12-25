// flint_sched.c - DDIM/DDPM schedulers. See flint_sched.h.

#include "flint_sched.h"
#include "flint_data.h"
#include "flint_tensor.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct KxScheduler {
    int64_t kind;
    int64_t prediction_type;
    double eta;
    int64_t T;
    int64_t steps;
    double* betas;          // [T]
    double* abar;           // [T] alphas_cumprod
    int64_t* timesteps;     // [steps] train timesteps, descending
    uint64_t rng_state;
    int has_spare;
    double spare;
};

static void _sch_err(const char* fmt, ...) {
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt ? fmt : "", ap);
    va_end(ap);
    kx_data_set_error("%s", tmp);
}

static uint64_t _sch_rng_next(uint64_t* st) {
    uint64_t x = *st;
    if (x == 0) x = 0x9E3779B97F4A7C15ULL;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    *st = x;
    return x * 0x2545F4914F6CDD1DULL;
}
static double _sch_gauss(KxScheduler* s) {
    if (s->has_spare) {
        s->has_spare = 0;
        return s->spare;
    }
    double u1, u2;
    do {
        u1 = (double)(_sch_rng_next(&s->rng_state) >> 11) * (1.0 / 9007199254740992.0);
    } while (u1 <= 0.0);
    u2 = (double)(_sch_rng_next(&s->rng_state) >> 11) * (1.0 / 9007199254740992.0);
    double r = sqrt(-2.0 * log(u1));
    double th = 2.0 * 3.14159265358979323846 * u2;
    s->spare = r * sin(th);
    s->has_spare = 1;
    return r * cos(th);
}

KxScheduler* kx_scheduler_create(int64_t kind,
                                 int64_t num_train_timesteps,
                                 double beta_start, double beta_end,
                                 int64_t beta_schedule,
                                 int64_t num_inference_steps,
                                 double eta,
                                 int64_t prediction_type,
                                 uint64_t seed) {
    if (kind != KX_SCHED_DDIM && kind != KX_SCHED_DDPM) {
        _sch_err("scheduler: kind must be 0 (DDIM) or 1 (DDPM)");
        return NULL;
    }
    if (num_train_timesteps < 2 || num_train_timesteps > 100000) {
        _sch_err("scheduler: num_train_timesteps must be in [2, 100000]");
        return NULL;
    }
    if (!(beta_start > 0.0) || !(beta_end < 1.0) || !(beta_start < beta_end) ||
        !isfinite(beta_start) || !isfinite(beta_end)) {
        _sch_err("scheduler: need 0 < beta_start < beta_end < 1");
        return NULL;
    }
    if (beta_schedule != KX_BETA_LINEAR && beta_schedule != KX_BETA_SCALED_LINEAR) {
        _sch_err("scheduler: beta_schedule must be 0 (linear) or 1 (scaled_linear)");
        return NULL;
    }
    if (prediction_type < 0 || prediction_type > 2) {
        _sch_err("scheduler: prediction_type must be 0 (epsilon), 1 (velocity) or 2 (sample)");
        return NULL;
    }
    if (!isfinite(eta) || eta < 0.0 || eta > 1.0) {
        _sch_err("scheduler: eta must be in [0, 1]");
        return NULL;
    }
    if (num_inference_steps < 1 || num_inference_steps > num_train_timesteps) {
        _sch_err("scheduler: num_inference_steps must be in [1, num_train_timesteps]");
        return NULL;
    }
    if (kind == KX_SCHED_DDPM && num_inference_steps != num_train_timesteps) {
        _sch_err("scheduler: DDPM ancestral requires steps == num_train_timesteps");
        return NULL;
    }
    KxScheduler* s = (KxScheduler*)calloc(1, sizeof(KxScheduler));
    if (!s) { _sch_err("scheduler: out of memory"); return NULL; }
    s->kind = kind;
    s->prediction_type = prediction_type;
    s->eta = eta;
    s->T = num_train_timesteps;
    s->steps = num_inference_steps;
    s->rng_state = seed ? seed : 0x9E3779B97F4A7C15ULL;
    s->betas = (double*)malloc((size_t)s->T * sizeof(double));
    s->abar = (double*)malloc((size_t)s->T * sizeof(double));
    s->timesteps = (int64_t*)malloc((size_t)s->steps * sizeof(int64_t));
    if (!s->betas || !s->abar || !s->timesteps) {
        _sch_err("scheduler: out of memory");
        kx_scheduler_free(s);
        return NULL;
    }
    for (int64_t i = 0; i < s->T; i++) {
        double frac = s->T == 1 ? 0.0 : (double)i / (double)(s->T - 1);
        double b;
        if (beta_schedule == KX_BETA_SCALED_LINEAR) {
            double v = sqrt(beta_start) + (sqrt(beta_end) - sqrt(beta_start)) * frac;
            b = v * v;
        } else {
            b = beta_start + (beta_end - beta_start) * frac;
        }
        if (!(b > 0.0) || !(b < 1.0)) {
            _sch_err("scheduler: beta schedule leaves (0,1) at t=%lld", (long long)i);
            kx_scheduler_free(s);
            return NULL;
        }
        s->betas[i] = b;
    }
    double prod = 1.0;
    for (int64_t i = 0; i < s->T; i++) {
        prod *= (1.0 - s->betas[i]);
        s->abar[i] = prod;
    }
    if (kind == KX_SCHED_DDPM) {
        for (int64_t i = 0; i < s->steps; i++) s->timesteps[i] = s->T - 1 - i;
    } else if (s->steps == 1) {
        s->timesteps[0] = s->T - 1;
    } else {
        for (int64_t i = 0; i < s->steps; i++) {
            double pos = (double)(s->steps - 1 - i) * (double)(s->T - 1) / (double)(s->steps - 1);
            s->timesteps[i] = (int64_t)llround(pos);
        }
    }
    return s;
}

void kx_scheduler_free(KxScheduler* s) {
    if (!s) return;
    free(s->betas);
    free(s->abar);
    free(s->timesteps);
    free(s);
}

int64_t kx_scheduler_num_steps(KxScheduler* s) {
    return s ? s->steps : -1;
}

int64_t kx_scheduler_timestep(KxScheduler* s, int64_t step_idx) {
    if (!s || step_idx < 0 || step_idx >= s->steps) return -1;
    return s->timesteps[step_idx];
}

double kx_scheduler_alpha_cumprod(KxScheduler* s, int64_t train_timestep) {
    if (!s || train_timestep < 0 || train_timestep >= s->T) {
        _sch_err("scheduler: train timestep out of range");
        return NAN;
    }
    return s->abar[train_timestep];
}

static int _sch_tensor_ok(const FlintTensor* t) {
    if (!t || !t->shape || t->ndim < 1 || t->ndim > 5) return 0;
    if (t->dtype != FLT_F32 && t->dtype != FLT_F64) return 0;
    __int128 p = 1;
    for (int64_t i = 0; i < t->ndim; i++) {
        if (t->shape[i] < 0) return 0;
        p *= (__int128)t->shape[i];
        if (p > (__int128)INT64_MAX) return 0;
    }
    if ((int64_t)p != t->size) return 0;
    if (t->size > 0) {
        if (t->dtype == FLT_F32 && !t->data32) return 0;
        if (t->dtype == FLT_F64 && !t->data) return 0;
    }
    return 1;
}
static double _sch_get(const FlintTensor* t, int64_t i) {
    return t->dtype == FLT_F32 ? (double)t->data32[i] : t->data[i];
}

void* kx_scheduler_step(KxScheduler* s, int64_t step_idx,
                        void* model_out_, void* x_, void* noise_) {
    FlintTensor* model_out = (FlintTensor*)model_out_;
    FlintTensor* x = (FlintTensor*)x_;
    FlintTensor* noise = (FlintTensor*)noise_;
    if (!s) { _sch_err("scheduler step: null scheduler"); return NULL; }
    if (step_idx < 0 || step_idx >= s->steps) {
        _sch_err("scheduler step: step index %lld out of range [0,%lld)",
                 (long long)step_idx, (long long)s->steps);
        return NULL;
    }
    if (!_sch_tensor_ok(x) || !_sch_tensor_ok(model_out)) {
        _sch_err("scheduler step: model_out and x must be valid tensors");
        return NULL;
    }
    if (x->size != model_out->size || x->dtype != model_out->dtype) {
        _sch_err("scheduler step: model_out and x must share size and dtype");
        return NULL;
    }
    if (noise && (!_sch_tensor_ok(noise) || noise->size != x->size || noise->dtype != x->dtype)) {
        _sch_err("scheduler step: noise must match x size and dtype");
        return NULL;
    }
    int64_t t = s->timesteps[step_idx];
    double at = s->abar[t];
    double aprev;
    if (s->kind == KX_SCHED_DDIM) {
        aprev = (step_idx + 1 < s->steps) ? s->abar[s->timesteps[step_idx + 1]] : 1.0;
    } else {
        aprev = t > 0 ? s->abar[t - 1] : 1.0;
    }
    FlintTensor* out = (FlintTensor*)flt_empty(x->ndim, x->shape, x->dtype == FLT_F32);
    if (!out) { _sch_err("scheduler step: out of memory"); return NULL; }
    double sqrt_at = sqrt(at);
    double sqrt_1mat = sqrt(1.0 - at);
    // DDIM sigma (0 when eta == 0 or on the final step).
    double sigma = 0.0;
    if (s->kind == KX_SCHED_DDIM && s->eta > 0.0) {
        double ratio = 1.0 - at / aprev;
        if (ratio < 0.0) ratio = 0.0;
        sigma = s->eta * sqrt((1.0 - aprev) / (1.0 - at)) * sqrt(ratio);
    }
    double coef_x0 = 0.0, coef_xt = 0.0, noise_scale = 0.0;
    if (s->kind == KX_SCHED_DDPM) {
        double beta_t = s->betas[t];
        double alpha_t = 1.0 - beta_t;
        coef_x0 = sqrt(aprev) * beta_t / (1.0 - at);
        coef_xt = sqrt(alpha_t) * (1.0 - aprev) / (1.0 - at);
        if (t > 0) noise_scale = sqrt(beta_t * (1.0 - aprev) / (1.0 - at));
    }
    for (int64_t i = 0; i < x->size; i++) {
        double xv = _sch_get(x, i);
        double mv = _sch_get(model_out, i);
        double x0, eps;
        if (s->prediction_type == KX_PRED_SAMPLE) {
            x0 = mv;
            eps = (xv - sqrt_at * x0) / sqrt_1mat;
        } else if (s->prediction_type == KX_PRED_VELOCITY) {
            x0 = sqrt_at * xv - sqrt_1mat * mv;
            eps = sqrt_at * mv + sqrt_1mat * xv;
        } else {
            eps = mv;
            x0 = (xv - sqrt_at * eps) / sqrt_1mat;
        }
        double result;
        if (s->kind == KX_SCHED_DDIM) {
            double dir = 1.0 - aprev - sigma * sigma;
            if (dir < 0.0) dir = 0.0;
            result = sqrt(aprev) * x0 + sqrt(dir) * eps;
            if (sigma > 0.0) {
                double z = noise ? _sch_get(noise, i) : _sch_gauss(s);
                result += sigma * z;
            }
        } else {
            result = coef_x0 * x0 + coef_xt * xv;
            if (noise_scale > 0.0) {
                double z = noise ? _sch_get(noise, i) : _sch_gauss(s);
                result += noise_scale * z;
            }
        }
        if (!isfinite(result)) {
            _sch_err("scheduler step: non-finite result (check schedule/prediction)");
            flt_destroy(out);
            return NULL;
        }
        if (out->dtype == FLT_F32) out->data32[i] = (float)result;
        else out->data[i] = result;
    }
    return out;
}
