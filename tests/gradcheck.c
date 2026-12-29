// Gradient checker: compare the autograd tape against central finite differences,
// for BOTH element types.
//
//   analytic = d loss / d w                    (what ag_backward computes)
//   numeric  = (loss(w+h) - loss(w-h)) / 2h
//
// This is the standard verification (DeepLearning.AI's gradient-checking
// notebook, Cranmer's autodiff tutorial, demofox's dual-numbers post). An
// analytical gradient can pass every shape and type check and still be the
// wrong number; only a numerical comparison catches that.
//
// Why f32 needs its OWN check rather than reusing the f64 one: f32 has ~7
// decimal digits, so the analytic gradient it returns differs from the exact
// derivative by rounding. Comparing against an f64 finite difference at a 1e-5
// tolerance would fail on arithmetic that is correct to the last bit f32 can
// represent. So the f32 pass uses a tolerance sized to the format (~2e-3
// relative) and a larger perturbation step, since h must stay well above the
// f32 noise floor or the difference is dominated by rounding rather than by
// the derivative.
//
// The loss is rebuilt from scratch for each perturbation. Reusing one tape
// across forward passes double-counts, which is the usual reason a check like
// this "doesn't work".

#include "flint_tensor.h"
#include "flint_nn.h" // Batch 10: flt_conv2d forward for the numeric reference
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

static int failures = 0;
static int checks = 0;

// Loss for a 1-D affine map: L = sum((w*x + b - y)^2) / n.
// Small enough that every rule in the tape participates in one forward pass:
//   x, y are fixed; w and b are the parameters under test.
#define NIN 4
static const double XS[NIN] = {0.0, 0.0, 1.0, 1.0};
static const double YS[NIN] = {0.0, 1.0, 1.0, 0.0};   // XOR targets

// Evaluate the loss in f32 by rounding every input to float first, so the
// reference has the same rounding the tape's forward pass had. Comparing an f32
// gradient against an f64 reference would measure the format change instead of
// the gradient.
static double loss_f32(const float* w, float b) {
    double s = 0.0;
    for (int i = 0; i < NIN; i++) {
        float p = (float)(w[i] * (float)XS[i] + b);
        float d = (float)(p - (float)YS[i]);
        s += (double)(d * d);
    }
    return s / NIN;
}

static double loss_arr(const double* w, double b) {
    double s = 0.0;
    for (int i = 0; i < NIN; i++) {
        double p = w[i] * XS[i] + b;
        double d = p - YS[i];
        s += d * d;
    }
    return s / NIN;
}

// The same loss through the tape, with every tensor in the requested element
// type. Reads back d/dw and d/db.
static void tape_grads(int is_f32, double* dw, double* db) {
    ag_init();

    void* x = is_f32 ? flt_create_f32_1d(NIN) : flt_create_1d(NIN);
    for (int i = 0; i < NIN; i++) flt_set(x, i, XS[i]);
    void* y = is_f32 ? flt_create_f32_1d(NIN) : flt_create_1d(NIN);
    for (int i = 0; i < NIN; i++) flt_set(y, i, YS[i]);

    void* w = is_f32 ? flt_create_f32_1d(NIN) : flt_create_1d(NIN);
    for (int i = 0; i < NIN; i++) flt_set(w, i, 0.3 + 0.1 * i);
    void* b = is_f32 ? flt_create_f32_1d(1) : flt_create_1d(1);
    flt_set(b, 0, -0.2);

    int64_t wid = ag_track_tensor(w);
    int64_t bid = ag_track_tensor(b);

    void* wx = ag_mul(w, x);
    void* p  = ag_add(wx, b);
    void* d  = ag_sub(p, y);
    void* sq = ag_mul(d, d);
    void* tot = ag_sum(sq);

    // d/d(sum) = 1, so the loss is sum/N.
    ag_seed_scalar(ag_grad_id(tot), 1.0 / NIN);
    ag_backward(ag_grad_id(tot));

    for (int i = 0; i < NIN; i++) dw[i] = ag_grad_at(wid, i);
    db[0] = ag_grad_at(bid, 0);

    ag_cleanup();
    flt_destroy(w); flt_destroy(b); flt_destroy(x); flt_destroy(y);
    flt_destroy(wx); flt_destroy(p); flt_destroy(d);
    flt_destroy(sq); flt_destroy(tot);
}

static void compare(const char* label, double analytic, double numeric, double tol) {
    double denom = fabs(analytic) > fabs(numeric) ? fabs(analytic) : fabs(numeric);
    if (denom < 1e-9) denom = 1.0;
    double rel = fabs(analytic - numeric) / denom;
    checks++;
    if (rel > tol) {
        printf("FAIL %-12s analytic %14.8f  numeric %14.8f  rel %.2e > %.0e\n",
               label, analytic, numeric, rel, tol);
        failures++;
    } else {
        printf("PASS %-12s analytic %14.8f  numeric %14.8f  rel %.2e\n",
               label, analytic, numeric, rel);
    }
}

// One full pass. `tol` and `h` differ per element type: f32 needs a looser
// tolerance and a bigger step, for the reasons in the header comment.
static int run_pass(const char* name, int is_f32, double h, double tol) {
    printf("--- %s ---\n", name);
    double w[NIN], b = -0.2;
    double dw[NIN], db[1];

    for (int i = 0; i < NIN; i++) w[i] = 0.3 + 0.1 * i;

    tape_grads(is_f32, dw, db);

    for (int i = 0; i < NIN; i++) {
        char lbl[24];
        snprintf(lbl, sizeof lbl, "%s d/dw[%d]", name, i);
        double wp[NIN], wm[NIN];
        memcpy(wp, w, sizeof w); memcpy(wm, w, sizeof w);
        wp[i] += h; wm[i] -= h;
        // The reference loss must be evaluated in the SAME precision as the
        // forward pass, or the comparison measures the format change rather
        // than the gradient.
        double lp, lm;
        if (is_f32) {
            float a1[NIN], a2[NIN];
            for (int k = 0; k < NIN; k++) { a1[k] = (float)wp[k]; a2[k] = (float)wm[k]; }
            lp = loss_f32(a1, (float)b);      // b held FIXED: only w[i] moves
            lm = loss_f32(a2, (float)b);
        } else {
            lp = loss_arr(wp, b);
            lm = loss_arr(wm, b);
        }
        compare(lbl, dw[i], (lp - lm) / (2 * h), tol);
    }
    {
        char lbl[24];
        snprintf(lbl, sizeof lbl, "%s d/db", name);
        double lp, lm;
        if (is_f32) {
            float a1[NIN], a2[NIN];
            for (int k = 0; k < NIN; k++) { a1[k] = (float)w[k]; a2[k] = (float)w[k]; }
            lp = loss_f32(a1, (float)(b + h));
            lm = loss_f32(a2, (float)(b - h));
        } else {
            lp = loss_arr(w, b + h);
            lm = loss_arr(w, b - h);
        }
        compare(lbl, db[0], (lp - lm) / (2 * h), tol);
    }
    return failures;
}

// ---------------------------------------------------------------------------
// Widened coverage (2026-10-17): matmul first per the ledger order, then every
// unary op the tape header exposes (sigmoid/exp/tanh/log/relu/neg) plus mean
// as its own pass (the sum pass reused it only trivially). The relu offset is
// chosen so one operand set straddles the kink (-0.15 -> dead, dead, alive,
// alive): the dead-branch gradient (exactly 0) is as load-bearing as the
// alive one, and the numeric reference sees the same mixed table.
// ----------------------------------------------------------------------------

static double W2[4] = {0.3, -0.2, 0.5, 0.4};
static double X2[4] = {1.0, 2.0, 0.5, -1.0};   // exact in f32

static double loss_mmul(const double* w) {
    double s = 0.0;
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 2; j++) {
            double acc = 0.0;
            for (int k = 0; k < 2; k++) acc += w[i*2+k] * X2[k*2+j];
            s += acc;
        }
    return s;
}

static double loss_mmul_f32(const double* w) {
    float wf[4], xf[4];
    for (int i = 0; i < 4; i++) { wf[i] = (float)w[i]; xf[i] = (float)X2[i]; }
    double s = 0.0;
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 2; j++) {
            float acc = 0.0f;
            for (int k = 0; k < 2; k++) acc += wf[i*2+k] * xf[k*2+j];
            s += (double)acc;
        }
    return s;
}

static void tape_mmul_grads(int is_f32, double* dw) {
    ag_init();
    void* wt = is_f32 ? flt_create_f32_2d(2, 2) : flt_create_2d(2, 2);
    void* xt = is_f32 ? flt_create_f32_2d(2, 2) : flt_create_2d(2, 2);
    for (int i = 0; i < 4; i++) { flt_set(wt, i, W2[i]); flt_set(xt, i, X2[i]); }
    int64_t wid = ag_track_tensor(wt);
    void* m = ag_matmul(wt, xt);
    void* t = ag_sum(m);
    ag_seed_scalar(ag_grad_id(t), 1.0);
    ag_backward(ag_grad_id(t));
    for (int i = 0; i < 4; i++) dw[i] = ag_grad_at(wid, i);
    ag_cleanup();
    flt_destroy(wt); flt_destroy(xt); flt_destroy(m); flt_destroy(t);
}

// One generic pass: z_i = w_i * XS_i (+ b where noted); a unary chain maps z
// to the loss mean. kind 0 sigmoid(+b), 1 exp, 2 tanh, 3 log(+2.0), 4
// relu(+b=-0.15 kink), 5 neg, 6 plain mean. b is tracked when the pass asks
// for a db gradient (kinds 0 and 6).
static double loss_unary(int kind, const double* w, double b) {
    double s = 0.0;
    for (int i = 0; i < NIN; i++) {
        double a = w[i] * XS[i] + b;
        double v;
        switch (kind) {
            case 0: v = 1.0 / (1.0 + exp(-a)); break;
            case 1: v = exp(a); break;
            case 2: v = tanh(a); break;
            case 3: v = log(a); break;
            case 4: v = a > 0.0 ? a : 0.0; break;
            case 5: v = -a; break;
            default: v = a; break;
        }
        s += v;
    }
    return s / NIN;
}

static double loss_unary_f32(int kind, const double* w, double b) {
    double s = 0.0;
    for (int i = 0; i < NIN; i++) {
        float a = (float)w[i] * (float)XS[i] + (float)b;
        float v;
        switch (kind) {
            case 0: v = 1.0f / (1.0f + expf(-a)); break;
            case 1: v = expf(a); break;
            case 2: v = tanhf(a); break;
            case 3: v = logf(a); break;
            case 4: v = a > 0.0f ? a : 0.0f; break;
            case 5: v = -a; break;
            default: v = a; break;
        }
        s += (double)v;
    }
    return s / NIN;
}

static void tape_unary_grads(int kind, int is_f32, double* dw, double* db) {
    ag_init();
    void* x = is_f32 ? flt_create_f32_1d(NIN) : flt_create_1d(NIN);
    void* w = is_f32 ? flt_create_f32_1d(NIN) : flt_create_1d(NIN);
    for (int i = 0; i < NIN; i++) { flt_set(x, i, XS[i]); flt_set(w, i, 0.3 + 0.1 * i); }
    int64_t wid = ag_track_tensor(w);
    double b = -0.2;
    void* bx = NULL;
    void* mulnode = ag_mul(w, x);
    void* added = NULL;
    void* cur = mulnode;
    switch (kind) {
        case 0:
            bx = is_f32 ? flt_create_f32_1d(1) : flt_create_1d(1);
            flt_set(bx, 0, b);
            ag_track_tensor(bx);
            added = ag_add(cur, bx);
            cur = ag_sigmoid(added);
            break;
        case 1: cur = ag_exp(cur); break;
        case 2: cur = ag_tanh(cur); break;
        case 3:
            bx = is_f32 ? flt_create_f32_1d(1) : flt_create_1d(1);
            flt_set(bx, 0, 2.0);
            ag_track_tensor(bx);
            added = ag_add(cur, bx);
            cur = ag_log(added);
            break;
        case 4:
            bx = is_f32 ? flt_create_f32_1d(1) : flt_create_1d(1);
            flt_set(bx, 0, -0.15);
            ag_track_tensor(bx);
            added = ag_add(cur, bx);
            cur = ag_relu(added);
            break;
        case 5: cur = ag_neg(cur); break;
        default:
            bx = is_f32 ? flt_create_f32_1d(1) : flt_create_1d(1);
            flt_set(bx, 0, b);
            ag_track_tensor(bx);
            added = ag_add(cur, bx);
            cur = added;
            break;
    }
    void* tot = ag_mean(cur);
    ag_seed_scalar(ag_grad_id(tot), 1.0);
    ag_backward(ag_grad_id(tot));
    for (int i = 0; i < NIN; i++) dw[i] = ag_grad_at(wid, i);
    if (db) db[0] = ag_grad_at(ag_grad_id(bx), 0);
    ag_cleanup();
    // Each handle corresponds to exactly one node: mulnode (w*x), added (a+b,
    // for the chains that have one), cur (the unary or, in the default arm,
    // the same node as added), tot (mean). Destroy each distinct handle once.
    flt_destroy(x); flt_destroy(w); flt_destroy(mulnode); flt_destroy(tot);
    if (added && added != cur) flt_destroy(added);
    if (cur && cur != mulnode) flt_destroy(cur);
    if (bx) flt_destroy(bx);
}

static int run_mmul(const char* name, int is_f32, double h, double tol) {
    printf("--- mmul %s ---\n", name);
    double dw[4];
    tape_mmul_grads(is_f32, dw);
    for (int i = 0; i < 4; i++) {
        double wp[4], wm[4];
        memcpy(wp, W2, sizeof W2); memcpy(wm, W2, sizeof W2);
        wp[i] += h; wm[i] -= h;
        double lp = is_f32 ? loss_mmul_f32(wp) : loss_mmul(wp);
        double lm = is_f32 ? loss_mmul_f32(wm) : loss_mmul(wm);
        char lbl[24];
        snprintf(lbl, sizeof lbl, "%s dw[%d]", name, i);
        compare(lbl, dw[i], (lp - lm) / (2 * h), tol);
    }
    return failures;
}

static int run_unary(int kind, const char* name, int is_f32, double h, double tol, double b, int want_db) {
    printf("--- %s ---\n", name);
    double w[NIN], dw[NIN], dbv[1];
    for (int i = 0; i < NIN; i++) w[i] = 0.3 + 0.1 * i;
    tape_unary_grads(kind, is_f32, dw, want_db ? dbv : NULL);
    for (int i = 0; i < NIN; i++) {
        double wp[NIN], wm[NIN];
        memcpy(wp, w, sizeof w); memcpy(wm, w, sizeof w);
        wp[i] += h; wm[i] -= h;
        double lp = is_f32 ? loss_unary_f32(kind, wp, b) : loss_unary(kind, wp, b);
        double lm = is_f32 ? loss_unary_f32(kind, wm, b) : loss_unary(kind, wm, b);
        char lbl[32];
        snprintf(lbl, sizeof lbl, "%s dw[%d]", name, i);
        compare(lbl, dw[i], (lp - lm) / (2 * h), tol);
    }
    if (want_db) {
        double lp = is_f32 ? loss_unary_f32(kind, w, b + h) : loss_unary(kind, w, b + h);
        double lm = is_f32 ? loss_unary_f32(kind, w, b - h) : loss_unary(kind, w, b - h);
        char lbl[32];
        snprintf(lbl, sizeof lbl, "%s db", name);
        compare(lbl, dbv[0], (lp - lm) / (2 * h), tol);
    }
    return failures;
}

// ---------------------------------------------------------------------------
// Batch 5 widened coverage: div/sqrt/pow/gelu/silu/softmax/transpose/reshape
// (generic sum(op(w) * C) chain), layernorm/rmsnorm (incl. gain/bias grads),
// cross-entropy, BCE-through-sigmoid, and embedding scatter-add. f64 only
// at tight tolerance; the f32 Metal backward paths are gated by
// bench_metal (kx level) and tests/test_metal_autograd.sh (tape level).
// ---------------------------------------------------------------------------

static const double GW0[6] = {0.5, 1.0, 2.0, 3.0, 0.7, 1.5};
static const double GC6[6] = {1.0, -0.5, 2.0, 0.3, 1.0, -1.0};
static const double GB6[6] = {2.0, 0.5, 1.0, 4.0, 2.0, 1.0};

typedef double (*LossFn6)(const double* w);

static double loss_div(const double* w) { double s=0; for(int i=0;i<6;i++) s += (w[i]/GB6[i])*GC6[i]; return s; }
static double loss_sqrt(const double* w) { double s=0; for(int i=0;i<6;i++) s += sqrt(w[i])*GC6[i]; return s; }
static double loss_pow(const double* w) { double s=0; for(int i=0;i<6;i++) s += pow(w[i],2.5)*GC6[i]; return s; }
static double loss_gelu(const double* w) { double s=0; for(int i=0;i<6;i++){ double x=w[i]; s += 0.5*x*(1.0+erf(x*0.70710678118654752))*GC6[i]; } return s; }
static double loss_silu(const double* w) { double s=0; for(int i=0;i<6;i++){ double x=w[i]; s += (x/(1.0+exp(-x)))*GC6[i]; } return s; }
static double loss_softmax(const double* w) {
    double s=0;
    for (int r=0;r<2;r++){
        double mx=w[r*3]; for(int j=1;j<3;j++) mx=fmax(mx,w[r*3+j]);
        double se=0; for(int j=0;j<3;j++) se+=exp(w[r*3+j]-mx);
        for(int j=0;j<3;j++) s += (exp(w[r*3+j]-mx)/se)*GC6[r*3+j];
    }
    return s;
}
static double loss_transpose(const double* w) { double s=0; for(int i=0;i<3;i++) for(int j=0;j<2;j++) s += w[j*3+i]*GC6[i*2+j]; return s; }
static double loss_reshape(const double* w) { double s=0; for(int i=0;i<6;i++) s += w[i]*GC6[i]; return s; }

static void* mk_d(const double* v, int64_t n, int64_t r, int64_t c_) {
    void* t = (r > 0) ? flt_create_2d(r, c_) : flt_create_1d(n);
    for (int64_t i = 0; i < n; i++) flt_set(t, i, v[i]);
    return t;
}

static void tape_kind_grads(int kind, double* dw) {
    ag_init();
    void* w = mk_d(GW0, 6, 2, 3);
    void* ct = (kind == 6 || kind == 7) ? mk_d(GC6, 6, 3, 2) : mk_d(GC6, 6, 2, 3);
    void* extra = NULL;
    void* out = NULL;
    int64_t wid = ag_track_tensor(w);
    switch (kind) {
        case 0: extra = mk_d(GB6, 6, 2, 3); out = ag_div(w, extra); break;
        case 1: out = ag_sqrt(w); break;
        case 2: out = ag_pow(w, 2.5); break;
        case 3: out = ag_gelu(w); break;
        case 4: out = ag_silu(w); break;
        case 5: out = ag_softmax(w); break;
        case 6: out = ag_transpose(w); break;
        case 7: out = ag_reshape2d(w, 3, 2); break;
        default: out = w; break;
    }
    void* m = ag_mul(out, ct);
    void* t = ag_sum(m);
    ag_seed_scalar(ag_grad_id(t), 1.0);
    ag_backward(ag_grad_id(t));
    for (int i = 0; i < 6; i++) dw[i] = ag_grad_at(wid, i);
    ag_cleanup();
    flt_destroy(w); flt_destroy(ct); flt_destroy(m); flt_destroy(t);
    if (out && out != w) flt_destroy(out);
    if (extra) flt_destroy(extra);
}

static void run_generic(const char* name, int kind, LossFn6 fn) {
    double dw[6];
    tape_kind_grads(kind, dw);
    for (int i = 0; i < 6; i++) {
        double wp[6], wm[6];
        memcpy(wp, GW0, sizeof wp); memcpy(wm, GW0, sizeof wm);
        wp[i] += 1e-6; wm[i] -= 1e-6;
        char lbl[40];
        snprintf(lbl, sizeof lbl, "%s dw[%d]", name, i);
        compare(lbl, dw[i], (fn(wp) - fn(wm)) / 2e-6, 1e-5);
    }
}

static double loss_ln(const double* w, const double* g, const double* b) {
    double s = 0.0;
    for (int r = 0; r < 2; r++) {
        double mean = 0.0, var = 0.0;
        for (int j = 0; j < 3; j++) mean += w[r*3+j];
        mean /= 3.0;
        for (int j = 0; j < 3; j++) { double d = w[r*3+j]-mean; var += d*d; }
        var /= 3.0;
        double inv = 1.0 / sqrt(var + 1e-5);
        for (int j = 0; j < 3; j++)
            s += ((w[r*3+j]-mean)*inv*g[j] + b[j]) * GC6[r*3+j];
    }
    return s;
}
static double loss_rms(const double* w, const double* g) {
    double s = 0.0;
    for (int r = 0; r < 2; r++) {
        double ms = 0.0;
        for (int j = 0; j < 3; j++) ms += w[r*3+j]*w[r*3+j];
        ms /= 3.0;
        double inv = 1.0 / sqrt(ms + 1e-5);
        for (int j = 0; j < 3; j++) s += (w[r*3+j]*inv*g[j]) * GC6[r*3+j];
    }
    return s;
}
static double loss_ce(const double* w) {
    static const double Y[6] = {0,1,0, 0,0,1};
    double total = 0.0;
    for (int r = 0; r < 2; r++) {
        double mx = w[r*3]; for(int j=1;j<3;j++) mx=fmax(mx,w[r*3+j]);
        double se = 0; for(int j=0;j<3;j++) se += exp(w[r*3+j]-mx);
        double lse = mx + log(se);
        for (int j = 0; j < 3; j++) total += Y[r*3+j]*(lse-w[r*3+j]);
    }
    return total / 2.0;
}
static double loss_bce_full(const double* w) {
    static const double Y[6] = {1,0,1,0,1,0};
    double s = 0.0;
    for (int i = 0; i < 6; i++) {
        double p = 1.0/(1.0+exp(-w[i]));
        double pc = p < 1e-7 ? 1e-7 : (p > 1.0-1e-7 ? 1.0-1e-7 : p);
        s += -(Y[i]*log(pc) + (1.0-Y[i])*log(1.0-pc));
    }
    return s / 6.0;
}
static const double EMB_T[8] = {0.5,-1.0, 2.0,0.3, 0.7,1.5, -0.4,0.9};
static const int EMB_I[4] = {0,2,2,1};
static const double EMB_C[8] = {1.0,-0.5,0.3,2.0, -1.0,0.7,0.5,1.2};
static double loss_emb(const double* t) {
    double s = 0.0;
    for (int k = 0; k < 4; k++)
        for (int d = 0; d < 2; d++) s += t[EMB_I[k]*2+d] * EMB_C[k*2+d];
    return s;
}


static double loss_ckpt(const double* w) {
    static const double C2[2] = {1.0, -0.5};
    double s = 0.0;
    for (int i = 0; i < 2; i++) {
        double out = 0.0;
        for (int j = 0; j < 2; j++) {
            double acc = 0.0;
            for (int k = 0; k < 2; k++) acc += w[i*2+k] * X2[k*2+j];
            double hv = acc > 0.0 ? acc : 0.0;
            out += hv * C2[j];
        }
        s += out;
    }
    return s;
}

static void run_batch5(void) {
    run_generic("b5 div", 0, loss_div);
    run_generic("b5 sqrt", 1, loss_sqrt);
    run_generic("b5 pow", 2, loss_pow);
    run_generic("b5 gelu", 3, loss_gelu);
    run_generic("b5 silu", 4, loss_silu);
    run_generic("b5 softmax", 5, loss_softmax);
    run_generic("b5 transpose", 6, loss_transpose);
    run_generic("b5 reshape", 7, loss_reshape);

    const double h = 1e-6;
    {   // layernorm: dw, dgain, dbias
        double gain[3] = {1.1, 0.9, 1.2}, bias[3] = {0.1, -0.2, 0.05};
        double dw[6], dg[3], db[3];
        ag_init();
        void* w = mk_d(GW0, 6, 2, 3);
        void* gt = mk_d(gain, 3, 0, 0);
        void* bt = mk_d(bias, 3, 0, 0);
        void* ct = mk_d(GC6, 6, 2, 3);
        int64_t wid = ag_track_tensor(w), gid = ag_track_tensor(gt), bid = ag_track_tensor(bt);
        void* y = ag_layernorm(w, gt, bt, 1e-5);
        void* m = ag_mul(y, ct);
        void* t = ag_sum(m);
        ag_seed_scalar(ag_grad_id(t), 1.0);
        ag_backward(ag_grad_id(t));
        for (int i = 0; i < 6; i++) dw[i] = ag_grad_at(wid, i);
        for (int i = 0; i < 3; i++) { dg[i] = ag_grad_at(gid, i); db[i] = ag_grad_at(bid, i); }
        ag_cleanup();
        flt_destroy(w); flt_destroy(gt); flt_destroy(bt); flt_destroy(ct);
        flt_destroy(y); flt_destroy(m); flt_destroy(t);
        for (int i = 0; i < 6; i++) {
            double wp[6], wm[6]; memcpy(wp, GW0, sizeof wp); memcpy(wm, GW0, sizeof wm);
            wp[i] += h; wm[i] -= h;
            char lbl[32]; snprintf(lbl, sizeof lbl, "b5 ln dw[%d]", i);
            compare(lbl, dw[i], (loss_ln(wp, gain, bias) - loss_ln(wm, gain, bias)) / (2*h), 1e-5);
        }
        for (int i = 0; i < 3; i++) {
            double gp[3], gm[3]; memcpy(gp, gain, sizeof gp); memcpy(gm, gain, sizeof gm);
            gp[i] += h; gm[i] -= h;
            char lbl[32]; snprintf(lbl, sizeof lbl, "b5 ln dg[%d]", i);
            compare(lbl, dg[i], (loss_ln(GW0, gp, bias) - loss_ln(GW0, gm, bias)) / (2*h), 1e-5);
            double bp[3], bm[3]; memcpy(bp, bias, sizeof bp); memcpy(bm, bias, sizeof bm);
            bp[i] += h; bm[i] -= h;
            snprintf(lbl, sizeof lbl, "b5 ln db[%d]", i);
            compare(lbl, db[i], (loss_ln(GW0, gain, bp) - loss_ln(GW0, gain, bm)) / (2*h), 1e-5);
        }
    }
    {   // rmsnorm: dw, dgain
        double gain[3] = {1.1, 0.9, 1.2};
        double dw[6], dg[3];
        ag_init();
        void* w = mk_d(GW0, 6, 2, 3);
        void* gt = mk_d(gain, 3, 0, 0);
        void* ct = mk_d(GC6, 6, 2, 3);
        int64_t wid = ag_track_tensor(w), gid = ag_track_tensor(gt);
        void* y = ag_rmsnorm(w, gt, 1e-5);
        void* m = ag_mul(y, ct);
        void* t = ag_sum(m);
        ag_seed_scalar(ag_grad_id(t), 1.0);
        ag_backward(ag_grad_id(t));
        for (int i = 0; i < 6; i++) dw[i] = ag_grad_at(wid, i);
        for (int i = 0; i < 3; i++) dg[i] = ag_grad_at(gid, i);
        ag_cleanup();
        flt_destroy(w); flt_destroy(gt); flt_destroy(ct); flt_destroy(y); flt_destroy(m); flt_destroy(t);
        for (int i = 0; i < 6; i++) {
            double wp[6], wm[6]; memcpy(wp, GW0, sizeof wp); memcpy(wm, GW0, sizeof wm);
            wp[i] += h; wm[i] -= h;
            char lbl[32]; snprintf(lbl, sizeof lbl, "b5 rms dw[%d]", i);
            compare(lbl, dw[i], (loss_rms(wp, gain) - loss_rms(wm, gain)) / (2*h), 1e-5);
        }
        for (int i = 0; i < 3; i++) {
            double gp[3], gm[3]; memcpy(gp, gain, sizeof gp); memcpy(gm, gain, sizeof gm);
            gp[i] += h; gm[i] -= h;
            char lbl[32]; snprintf(lbl, sizeof lbl, "b5 rms dg[%d]", i);
            compare(lbl, dg[i], (loss_rms(GW0, gp) - loss_rms(GW0, gm)) / (2*h), 1e-5);
        }
    }
    {   // cross-entropy dw (GW0 used as 2x3 logits: values 0.5..3.0 fine)
        double dw[6];
        static const double Y[6] = {0,1,0, 0,0,1};
        ag_init();
        void* w = mk_d(GW0, 6, 2, 3);
        void* yt = mk_d(Y, 6, 2, 3);
        int64_t wid = ag_track_tensor(w);
        void* loss = ag_cross_entropy(w, yt);
        ag_seed_scalar(ag_grad_id(loss), 1.0);
        ag_backward(ag_grad_id(loss));
        for (int i = 0; i < 6; i++) dw[i] = ag_grad_at(wid, i);
        ag_cleanup();
        flt_destroy(w); flt_destroy(yt); flt_destroy(loss);
        for (int i = 0; i < 6; i++) {
            double wp[6], wm[6]; memcpy(wp, GW0, sizeof wp); memcpy(wm, GW0, sizeof wm);
            wp[i] += h; wm[i] -= h;
            char lbl[32]; snprintf(lbl, sizeof lbl, "b5 ce dw[%d]", i);
            compare(lbl, dw[i], (loss_ce(wp) - loss_ce(wm)) / (2*h), 1e-5);
        }
    }
    {   // BCE through sigmoid dw
        double dw[6];
        static const double Y[6] = {1,0,1,0,1,0};
        ag_init();
        void* w = mk_d(GW0, 6, 2, 3);
        void* yt = mk_d(Y, 6, 2, 3);
        int64_t wid = ag_track_tensor(w);
        void* p = ag_sigmoid(w);
        void* loss = ag_bce(p, yt);
        ag_seed_scalar(ag_grad_id(loss), 1.0);
        ag_backward(ag_grad_id(loss));
        for (int i = 0; i < 6; i++) dw[i] = ag_grad_at(wid, i);
        ag_cleanup();
        flt_destroy(w); flt_destroy(yt); flt_destroy(p); flt_destroy(loss);
        for (int i = 0; i < 6; i++) {
            double wp[6], wm[6]; memcpy(wp, GW0, sizeof wp); memcpy(wm, GW0, sizeof wm);
            wp[i] += h; wm[i] -= h;
            char lbl[32]; snprintf(lbl, sizeof lbl, "b5 bce dw[%d]", i);
            compare(lbl, dw[i], (loss_bce_full(wp) - loss_bce_full(wm)) / (2*h), 1e-5);
        }
    }
    {   // embedding dtable (scatter-add; row 2 hit twice)
        double dt[8];
        ag_init();
        void* tt = mk_d(EMB_T, 8, 4, 2);
        double idxv[4] = {0, 2, 2, 1};
        void* it = mk_d(idxv, 4, 0, 0);
        void* ct = mk_d(EMB_C, 8, 4, 2);
        int64_t tid = ag_track_tensor(tt);
        void* e = ag_embedding(tt, it);
        void* m = ag_mul(e, ct);
        void* t = ag_sum(m);
        ag_seed_scalar(ag_grad_id(t), 1.0);
        ag_backward(ag_grad_id(t));
        for (int i = 0; i < 8; i++) dt[i] = ag_grad_at(tid, i);
        ag_cleanup();
        flt_destroy(tt); flt_destroy(it); flt_destroy(ct); flt_destroy(e); flt_destroy(m); flt_destroy(t);
        for (int i = 0; i < 8; i++) {
            double tp[8], tm[8]; memcpy(tp, EMB_T, sizeof tp); memcpy(tm, EMB_T, sizeof tm);
            tp[i] += h; tm[i] -= h;
            char lbl[32]; snprintf(lbl, sizeof lbl, "b5 emb dt[%d]", i);
            compare(lbl, dt[i], (loss_emb(tp) - loss_emb(tm)) / (2*h), 1e-5);
        }
    }
    {   // activation checkpointing: drop segment snapshots, recompute at backward
        double dw[4];
        static const double C2v[2] = {1.0, -0.5};
        ag_init();
        void* w = mk_d(W2, 4, 2, 2);
        void* xt = mk_d(X2, 4, 2, 2);
        void* ct = mk_d(C2v, 2, 2, 1);
        int64_t wid = ag_track_tensor(w);
        void* m = ag_matmul(w, xt);
        void* hv = ag_relu(m);
        int64_t before = ag_snapshot_bytes();
        int dropped = ag_checkpoint_segment(ag_grad_id(hv));
        int64_t after = ag_snapshot_bytes();
        checks++;
        if (!dropped || !(after < before)) {
            printf("FAIL b5 ckpt drop dropped=%d bytes %lld -> %lld\n", dropped,
                   (long long)before, (long long)after);
            failures++;
        } else {
            printf("PASS b5 ckpt snapshot drop %lld -> %lld bytes\n",
                   (long long)before, (long long)after);
        }
        void* y = ag_matmul(hv, ct);
        void* t = ag_sum(y);
        ag_seed_scalar(ag_grad_id(t), 1.0);
        ag_backward(ag_grad_id(t));
        for (int i = 0; i < 4; i++) dw[i] = ag_grad_at(wid, i);
        ag_cleanup();
        flt_destroy(w); flt_destroy(xt); flt_destroy(ct);
        flt_destroy(m); flt_destroy(hv); flt_destroy(y); flt_destroy(t);
        for (int i = 0; i < 4; i++) {
            double wp[4], wm[4]; memcpy(wp, W2, sizeof wp); memcpy(wm, W2, sizeof wm);
            wp[i] += h; wm[i] -= h;
            char lbl[32]; snprintf(lbl, sizeof lbl, "b5 ckpt dw[%d]", i);
            compare(lbl, dw[i], (loss_ckpt(wp) - loss_ckpt(wm)) / (2*h), 1e-5);
        }
    }
}

// ---------------- Batch 10: dropout / conv tape / MAE+Huber / opt state -------
static void* mk4(const double* v, int64_t a, int64_t b, int64_t c2, int64_t d) {
    void* t = flt_create_4d(a, b, c2, d);
    int64_t n = a * b * c2 * d;
    for (int64_t i = 0; i < n; i++) flt_set(t, i, v[i]);
    return t;
}
static double loss10_scalar(int kind, const double* pred, const double* tgt, int64_t n, double delta) {
    double s = 0.0;
    for (int64_t i = 0; i < n; i++) {
        double dd = pred[i] - tgt[i], ad = fabs(dd);
        if (kind == 0) s += dd * dd;
        else if (kind == 1) s += ad;
        else s += (ad <= delta) ? 0.5 * dd * dd : delta * (ad - 0.5 * delta);
    }
    return s / (double)n;
}
static double loss_conv10(const double* iv, const double* wv, const double* bv,
                          int64_t stride, int64_t pad, const double* coeff) {
    void* ti = mk4(iv, 1, 2, 3, 3);
    void* tw = mk4(wv, 2, 2, 2, 2);
    void* tb = bv ? flt_create_1d(2) : NULL;
    if (tb) { flt_set(tb, 0, bv[0]); flt_set(tb, 1, bv[1]); }
    void* out = flt_conv2d(ti, tw, tb, stride, pad);
    double s = 0.0;
    int64_t n = flt_size(out);
    for (int64_t i = 0; i < n; i++) s += flt_get(out, i) * coeff[i];
    flt_destroy(ti); flt_destroy(tw);
    if (tb) flt_destroy(tb);
    flt_destroy(out);
    return s;
}
static void run_batch10(void) {
    double h = 1e-6;
    // Losses (MSE tape op, MAE, Huber delta=0.5): grads vs central diff.
    {
        static const double P3[3] = {1.2, -0.4, 2.0};
        static const double T3[3] = {0.5, 0.3, 1.0};
        const char* names[3] = {"mse", "mae", "huber"};
        for (int kind = 0; kind < 3; kind++) {
            ag_init();
            void* p = flt_create_1d(3);
            void* t = flt_create_1d(3);
            for (int i = 0; i < 3; i++) { flt_set(p, i, P3[i]); flt_set(t, i, T3[i]); }
            int64_t pid = ag_track_tensor(p);
            void* loss = (kind == 0) ? ag_mse(p, t) : (kind == 1) ? ag_mae(p, t) : ag_huber(p, t, 0.5);
            checks++;
            double want_fwd = loss10_scalar(kind, P3, T3, 3, 0.5);
            if (!loss || fabs(flt_get(loss, 0) - want_fwd) > 1e-12) {
                printf("FAIL b10 %s forward got %.8f want %.8f\n", names[kind], loss ? flt_get(loss, 0) : 0.0, want_fwd);
                failures++;
            }
            ag_backward(ag_grad_id(loss));
            for (int i = 0; i < 3; i++) {
                double pp[3], pm[3];
                memcpy(pp, P3, sizeof pp); memcpy(pm, P3, sizeof pm);
                pp[i] += h; pm[i] -= h;
                char lbl[40]; snprintf(lbl, sizeof lbl, "b10 %s dp[%d]", names[kind], i);
                compare(lbl, ag_grad_at(pid, i),
                        (loss10_scalar(kind, pp, T3, 3, 0.5) - loss10_scalar(kind, pm, T3, 3, 0.5)) / (2 * h), 1e-5);
            }
            ag_cleanup();
            flt_destroy(p); flt_destroy(t); flt_destroy(loss);
        }
        // Huber delta validation.
        ag_init();
        void* p = flt_create_1d(1);
        int64_t bad = ag_huber(p, p, 0.0) == NULL;
        checks++;
        if (!bad) { printf("FAIL b10 huber delta=0 accepted\n"); failures++; }
        else printf("PASS b10 huber delta=0 rejected\n");
        ag_cleanup();
        flt_destroy(p);
    }
    // Dropout: recorded mask scales backward; seeded draw reproduces.
    {
        static const double XV[6] = {1.0, -2.0, 3.0, -4.0, 5.0, -6.0};
        ag_init();
        void* x = flt_create_1d(6);
        for (int i = 0; i < 6; i++) flt_set(x, i, XV[i]);
        int64_t xid = ag_track_tensor(x);
        flt_srand(1234);
        void* out = ag_dropout(x, 0.5);
        void* tot = ag_sum(out);
        ag_backward(ag_grad_id(tot));
        for (int i = 0; i < 6; i++) {
            char lbl[40]; snprintf(lbl, sizeof lbl, "b10 dropout dx[%d]", i);
            double expect = flt_get(out, i) != 0.0 ? 2.0 : 0.0;
            compare(lbl, ag_grad_at(xid, i), expect, 1e-9);
        }
        flt_srand(1234);
        void* out2 = ag_dropout(x, 0.5);
        checks++;
        int repro = 1;
        for (int i = 0; i < 6; i++) if (flt_get(out2, i) != flt_get(out, i)) repro = 0;
        if (!repro) { printf("FAIL b10 dropout seeded reproducibility\n"); failures++; }
        else printf("PASS b10 dropout seeded reproducibility\n");
        int rejected = ag_dropout(x, 1.0) == NULL && ag_dropout(x, -0.1) == NULL;
        checks++;
        if (!rejected) { printf("FAIL b10 dropout p validation\n"); failures++; }
        else printf("PASS b10 dropout p validation\n");
        ag_cleanup();
        flt_destroy(x); flt_destroy(out); flt_destroy(out2); flt_destroy(tot);
    }
    // Conv2d tape: dIn/dW/dBias vs finite differences, (stride,pad) in
    // {(1,1),(2,0)} plus a no-bias (1,0) variant.
    {
        double iv[18], wv[16], bv[2] = {0.3, -0.7};
        for (int i = 0; i < 18; i++) iv[i] = ((i * 37) % 11 - 5) * 0.23;
        for (int i = 0; i < 16; i++) wv[i] = ((i * 29) % 9 - 4) * 0.31;
        static const int64_t SP[3][2] = {{1, 1}, {2, 0}, {1, 0}};
        for (int variant = 0; variant < 3; variant++) {
            int64_t stride = SP[variant][0], pad = SP[variant][1];
            int has_bias = variant != 2;
            int64_t OH = (3 + 2 * pad - 2) / stride + 1;
            int64_t OW = OH;
            int64_t n_out = 2 * OH * OW;
            double coeff[32];
            for (int64_t i = 0; i < n_out; i++) coeff[i] = ((i * 13) % 7 - 3) * 0.19 + 0.05;
            ag_init();
            void* ti = mk4(iv, 1, 2, 3, 3);
            void* tw = mk4(wv, 2, 2, 2, 2);
            void* tb = has_bias ? flt_create_1d(2) : NULL;
            if (tb) { flt_set(tb, 0, bv[0]); flt_set(tb, 1, bv[1]); }
            void* tc = mk4(coeff, 1, 2, OH, OW);
            (void)n_out;
            int64_t iid = ag_track_tensor(ti);
            int64_t wid = ag_track_tensor(tw);
            int64_t bid = has_bias ? ag_track_tensor(tb) : -1;
            void* out = ag_conv2d(ti, tw, tb, stride, pad);
            void* m = ag_mul(out, tc);
            void* tot = ag_sum(m);
            ag_seed_scalar(ag_grad_id(tot), 1.0);
            ag_backward(ag_grad_id(tot));
            char lbl[48];
            for (int i = 0; i < 18; i++) {
                double a[18], b2[18];
                memcpy(a, iv, sizeof a); memcpy(b2, iv, sizeof b2);
                a[i] += h; b2[i] -= h;
                snprintf(lbl, sizeof lbl, "b10 conv v%d dI[%d]", variant, i);
                compare(lbl, ag_grad_at(iid, i),
                        (loss_conv10(a, wv, has_bias ? bv : NULL, stride, pad, coeff) -
                         loss_conv10(b2, wv, has_bias ? bv : NULL, stride, pad, coeff)) / (2 * h), 1e-5);
            }
            for (int i = 0; i < 16; i++) {
                double a[16], b2[16];
                memcpy(a, wv, sizeof a); memcpy(b2, wv, sizeof b2);
                a[i] += h; b2[i] -= h;
                snprintf(lbl, sizeof lbl, "b10 conv v%d dW[%d]", variant, i);
                compare(lbl, ag_grad_at(wid, i),
                        (loss_conv10(iv, a, has_bias ? bv : NULL, stride, pad, coeff) -
                         loss_conv10(iv, b2, has_bias ? bv : NULL, stride, pad, coeff)) / (2 * h), 1e-5);
            }
            if (has_bias) {
                for (int i = 0; i < 2; i++) {
                    double a[2], b2[2];
                    memcpy(a, bv, sizeof a); memcpy(b2, bv, sizeof b2);
                    a[i] += h; b2[i] -= h;
                    snprintf(lbl, sizeof lbl, "b10 conv v%d dB[%d]", variant, i);
                    compare(lbl, ag_grad_at(bid, i),
                            (loss_conv10(iv, wv, a, stride, pad, coeff) -
                             loss_conv10(iv, wv, b2, stride, pad, coeff)) / (2 * h), 1e-5);
                }
            }
            ag_cleanup();
            flt_destroy(ti); flt_destroy(tw); flt_destroy(tc); flt_destroy(out); flt_destroy(m); flt_destroy(tot);
            if (tb) flt_destroy(tb);
        }
    }
    // Optimizer-state checkpoints: Adam moments resume bit-identically;
    // SGD velocities survive (plus the add_param wipe regression).
    {
        ag_init();
        void* w1 = flt_create_1d(2);
        void* w2 = flt_create_1d(2);
        flt_set(w1, 0, 0.7); flt_set(w1, 1, -0.4);
        flt_set(w2, 0, 0.7); flt_set(w2, 1, -0.4);
        int64_t id1 = ag_track_tensor(w1);
        int64_t id2 = ag_track_tensor(w2);
        AdamState* o1 = adam_create(0.01);
        adam_set_lr(o1, 0.123);
        adam_add_param(o1, id1, 2);
        AdamState* o2 = adam_create(0.01);
        adam_add_param(o2, id2, 2);
        static const double G[2] = {0.3, -0.6};
        for (int s = 0; s < 3; s++) {
            double* g1 = ag_get_grad(id1);
            g1[0] = G[0]; g1[1] = G[1];
            adam_step(o1);
        }
        int saved = adam_save_state("kx_b10_adam.opt", o1) == 1;
        // Resume also restores the checkpoint weights into w2.
        flt_set(w2, 0, flt_get(w1, 0));
        flt_set(w2, 1, flt_get(w1, 1));
        int loaded = adam_load_state("kx_b10_adam.opt", o2) == 1;
        checks += 2;
        if (!saved || !loaded) { printf("FAIL b10 adam save/load saved=%d loaded=%d\n", saved, loaded); failures++; }
        double* g1 = ag_get_grad(id1); g1[0] = G[0]; g1[1] = G[1];
        double* g2 = ag_get_grad(id2); g2[0] = G[0]; g2[1] = G[1];
        adam_step(o1);
        adam_step(o2);
        double d0 = fabs(flt_get(w1, 0) - flt_get(w2, 0));
        double d1 = fabs(flt_get(w1, 1) - flt_get(w2, 1));
        checks++;
        if (d0 > 1e-12 || d1 > 1e-12 || adam_get_lr(o2) != 0.123) {
            printf("FAIL b10 adam resume diverges d=(%.3g,%.3g) lr=%.4f\n", d0, d1, adam_get_lr(o2));
            failures++;
        } else printf("PASS b10 adam save/load resume identical\n");
        AdamState* o_bad = adam_create(0.01);
        int rejected = adam_load_state("kx_b10_adam.opt", o_bad) == 0;
        checks++;
        if (!rejected) { printf("FAIL b10 adam load accepted wrong param count\n"); failures++; }
        else printf("PASS b10 adam load rejects param mismatch\n");
        adam_destroy(o_bad);
        // SGD: velocity survives adding a second parameter later.
        SGDState* sg = sgd_create(0.1, 0.9);
        sgd_add_param(sg, id1, 2);
        double* gs = ag_get_grad(id1);
        gs[0] = 1.0; gs[1] = 0.0;
        sgd_step(sg); // vel=[1,0], w1[0] -= 0.1
        double before = flt_get(w1, 0);
        sgd_add_param(sg, id2, 2);
        gs[0] = 0.0; gs[1] = 0.0;
        double* gs2 = ag_get_grad(id2);
        gs2[0] = 0.0; gs2[1] = 0.0;
        sgd_step(sg); // vel=[0.9,0], w1[0] -= 0.09 (wiped velocity would move 0)
        double moved = before - flt_get(w1, 0);
        checks++;
        if (fabs(moved - 0.09) > 1e-12) {
            printf("FAIL b10 sgd velocity wiped by add_param moved=%.6f want 0.09\n", moved);
            failures++;
        } else printf("PASS b10 sgd velocity preserved across add_param\n");
        int ssaved = sgd_save_state("kx_b10_sgd.opt", sg) == 1;
        SGDState* sg2 = sgd_create(0.1, 0.9);
        sgd_add_param(sg2, id1, 2);
        sgd_add_param(sg2, id2, 2);
        int sloaded = sgd_load_state("kx_b10_sgd.opt", sg2) == 1;
        checks += 2;
        if (!ssaved || !sloaded) { printf("FAIL b10 sgd save/load ssaved=%d sloaded=%d\n", ssaved, sloaded); failures++; }
        before = flt_get(w1, 0);
        gs[0] = 0.0; gs[1] = 0.0; gs2[0] = 0.0; gs2[1] = 0.0;
        sgd_step(sg2);
        moved = before - flt_get(w1, 0);
        checks++;
        if (fabs(moved - 0.081) > 1e-12) {
            printf("FAIL b10 sgd resume moved=%.6f want 0.081\n", moved);
            failures++;
        } else printf("PASS b10 sgd save/load resume\n");
        sgd_destroy(sg);
        sgd_destroy(sg2);
        adam_destroy(o1);
        adam_destroy(o2);
        ag_cleanup();
        flt_destroy(w1); flt_destroy(w2);
    }
}

// ---------------- Batch 11: attention + RoPE tape ops -------------------------
static double loss_attn11(const double* qv, const double* kv, const double* vv,
                          const double* mv, int64_t Tq, int64_t Tk,
                          int64_t Dq, int64_t Dk, int64_t hd, const double* coeff) {
    int64_t Hq = Dq / hd, Hk = Dk / hd, rep = Hq / Hk;
    double scale = 1.0 / sqrt((double)hd);
    double total = 0.0;
    for (int64_t h = 0; h < Hq; h++) {
        int64_t hk = h / rep;
        for (int64_t i = 0; i < Tq; i++) {
            double S[64];
            double mx = -1e300;
            for (int64_t j = 0; j < Tk; j++) {
                double acc = 0.0;
                for (int64_t d = 0; d < hd; d++) acc += qv[i * Dq + h * hd + d] * kv[j * Dk + hk * hd + d];
                S[j] = acc * scale + (mv ? mv[i * Tk + j] : 0.0);
                if (S[j] > mx) mx = S[j];
            }
            double se = 0.0;
            for (int64_t j = 0; j < Tk; j++) { S[j] = exp(S[j] - mx); se += S[j]; }
            for (int64_t d = 0; d < hd; d++) {
                double acc = 0.0;
                for (int64_t j = 0; j < Tk; j++) acc += (S[j] / se) * vv[j * Dk + hk * hd + d];
                total += acc * coeff[i * Dq + h * hd + d];
            }
        }
    }
    return total;
}
static void* mk2d11(const double* v, int64_t r, int64_t c_) {
    void* t = flt_create_2d(r, c_);
    for (int64_t i = 0; i < r * c_; i++) flt_set(t, i, v[i]);
    return t;
}
static void run_batch11(void) {
    double h = 1e-6;
    // Attention variants: (plain, masked, GQA).
    struct AttnCase { int64_t Tq, Tk, Dq, Dk, hd; int has_mask; int variant; };
    static const struct AttnCase AC[3] = {
        {3, 2, 4, 4, 2, 0, 0},
        {3, 2, 4, 4, 2, 1, 1},
        {2, 3, 4, 2, 2, 0, 2},
    };
    for (int ci = 0; ci < 3; ci++) {
        int64_t Tq = AC[ci].Tq, Tk = AC[ci].Tk, Dq = AC[ci].Dq, Dk = AC[ci].Dk, hd = AC[ci].hd;
        int64_t nq = Tq * Dq, nk = Tk * Dk;
        double qv[32], kv[32], vv[32], mv[32], coeff[32];
        for (int64_t i = 0; i < nq; i++) qv[i] = ((i * 31) % 9 - 4) * 0.27 + 0.05;
        for (int64_t i = 0; i < nk; i++) { kv[i] = ((i * 41) % 8 - 3) * 0.33; vv[i] = ((i * 23) % 10 - 5) * 0.19 + 0.11; }
        for (int64_t i = 0; i < nq; i++) coeff[i] = ((i * 17) % 7 - 3) * 0.21;
        for (int64_t i = 0; i < Tq * Tk; i++) mv[i] = (i % 2 == 0) ? 0.0 : -30.0;
        const double* pmask = AC[ci].has_mask ? mv : NULL;
        ag_init();
        void* tq = mk2d11(qv, Tq, Dq);
        void* tk = mk2d11(kv, Tk, Dk);
        void* tv = mk2d11(vv, Tk, Dk);
        void* tm = pmask ? mk2d11(mv, Tq, Tk) : NULL;
        void* tc = mk2d11(coeff, Tq, Dq);
        int64_t qid = ag_track_tensor(tq);
        int64_t kid = ag_track_tensor(tk);
        int64_t vid = ag_track_tensor(tv);
        void* out = ag_attention(tq, tk, tv, tm, hd);
        checks++;
        double fwd_err = 0.0;
        if (!out) fwd_err = 1e30;
        else {
            // forward value via the oracle: loss with coeff=out is not
            // direct, so compare dot(out, coeff) against oracle total.
            double dot = 0.0;
            for (int64_t i = 0; i < nq; i++) dot += flt_get(out, i) * coeff[i];
            fwd_err = fabs(dot - loss_attn11(qv, kv, vv, pmask, Tq, Tk, Dq, Dk, hd, coeff));
        }
        if (fwd_err > 1e-9) { printf("FAIL b11 attn v%d forward err %.3g\n", AC[ci].variant, fwd_err); failures++; }
        void* m = ag_mul(out, tc);
        void* tot = ag_sum(m);
        ag_seed_scalar(ag_grad_id(tot), 1.0);
        ag_backward(ag_grad_id(tot));
        char lbl[48];
        for (int64_t i = 0; i < nq; i++) {
            double a[32], b2[32];
            memcpy(a, qv, sizeof(double) * (size_t)nq); memcpy(b2, qv, sizeof(double) * (size_t)nq);
            a[i] += h; b2[i] -= h;
            snprintf(lbl, sizeof lbl, "b11 attn v%d dQ[%lld]", AC[ci].variant, (long long)i);
            compare(lbl, ag_grad_at(qid, i),
                    (loss_attn11(a, kv, vv, pmask, Tq, Tk, Dq, Dk, hd, coeff) -
                     loss_attn11(b2, kv, vv, pmask, Tq, Tk, Dq, Dk, hd, coeff)) / (2 * h), 1e-5);
        }
        for (int64_t i = 0; i < nk; i++) {
            double a[32], b2[32];
            memcpy(a, kv, sizeof(double) * (size_t)nk); memcpy(b2, kv, sizeof(double) * (size_t)nk);
            a[i] += h; b2[i] -= h;
            snprintf(lbl, sizeof lbl, "b11 attn v%d dK[%lld]", AC[ci].variant, (long long)i);
            compare(lbl, ag_grad_at(kid, i),
                    (loss_attn11(qv, a, vv, pmask, Tq, Tk, Dq, Dk, hd, coeff) -
                     loss_attn11(qv, b2, vv, pmask, Tq, Tk, Dq, Dk, hd, coeff)) / (2 * h), 1e-5);
            memcpy(a, vv, sizeof(double) * (size_t)nk); memcpy(b2, vv, sizeof(double) * (size_t)nk);
            a[i] += h; b2[i] -= h;
            snprintf(lbl, sizeof lbl, "b11 attn v%d dV[%lld]", AC[ci].variant, (long long)i);
            compare(lbl, ag_grad_at(vid, i),
                    (loss_attn11(qv, kv, a, pmask, Tq, Tk, Dq, Dk, hd, coeff) -
                     loss_attn11(qv, kv, b2, pmask, Tq, Tk, Dq, Dk, hd, coeff)) / (2 * h), 1e-5);
        }
        ag_cleanup();
        flt_destroy(tq); flt_destroy(tk); flt_destroy(tv); flt_destroy(tc); flt_destroy(out); flt_destroy(m); flt_destroy(tot);
        if (tm) flt_destroy(tm);
    }
    // RoPE: dX vs finite differences of the rotation formula.
    {
        static const double XV[12] = {1.0, -0.5, 0.3, 2.0, -1.0, 0.7, 0.2, -0.9, 0.4, 1.3, -0.6, 0.8};
        static const double CV[3] = {0.9, 0.7, 0.8};
        static const double SV[3] = {0.44, 0.71, -0.6};
        static const double CF[12] = {0.3, -0.7, 1.1, 0.5, -0.2, 0.9, -1.3, 0.4, 0.8, -0.5, 0.6, -1.0};
        ag_init();
        void* tx = mk2d11(XV, 3, 4);
        void* tc2 = mk2d11(CV, 3, 1);
        void* ts2 = mk2d11(SV, 3, 1);
        void* tc3 = mk2d11(CF, 3, 4);
        int64_t xid = ag_track_tensor(tx);
        void* out = ag_rope(tx, tc2, ts2, 2);
        void* m = ag_mul(out, tc3);
        void* tot = ag_sum(m);
        ag_seed_scalar(ag_grad_id(tot), 1.0);
        ag_backward(ag_grad_id(tot));
        for (int i = 0; i < 12; i++) {
            double a[12], b2[12];
            memcpy(a, XV, sizeof a); memcpy(b2, XV, sizeof b2);
            a[i] += h; b2[i] -= h;
            // numeric via the tape forward on perturbed copies is wrong
            // (fresh tape nodes), so evaluate the rotation directly.
            double lp = 0.0, lm = 0.0;
            for (int t = 0; t < 3; t++)
                for (int hd2 = 0; hd2 < 2; hd2++)
                    for (int pr = 0; pr < 1; pr++) {
                        int base = t * 4 + hd2 * 2 + pr * 2;
                        double co = CV[t], si = SV[t];
                        lp += (a[base] * co - a[base + 1] * si) * CF[base] + (a[base + 1] * co + a[base] * si) * CF[base + 1];
                        lm += (b2[base] * co - b2[base + 1] * si) * CF[base] + (b2[base + 1] * co + b2[base] * si) * CF[base + 1];
                    }
            char lbl[40]; snprintf(lbl, sizeof lbl, "b11 rope dx[%d]", i);
            compare(lbl, ag_grad_at(xid, i), (lp - lm) / (2 * h), 1e-6);
        }
        ag_cleanup();
        flt_destroy(tx); flt_destroy(tc2); flt_destroy(ts2); flt_destroy(tc3); flt_destroy(out); flt_destroy(m); flt_destroy(tot);
    }
}

// ---------------- Batch 12: pooling tape + recurrent cells ------------------
static double loss_pool11(const double* xv, const double* coeff, int64_t k, int64_t s, int want_max) {
    int64_t H = 4, W = 4, C = 2;
    int64_t OH = (H - k) / s + 1, OW = (W - k) / s + 1;
    double total = 0.0;
    for (int64_t c = 0; c < C; c++)
        for (int64_t oh = 0; oh < OH; oh++)
            for (int64_t ow = 0; ow < OW; ow++) {
                double acc = want_max ? -1e300 : 0.0;
                for (int64_t kh = 0; kh < k; kh++)
                    for (int64_t kw = 0; kw < k; kw++) {
                        double v = xv[((c * H) + oh * s + kh) * W + ow * s + kw];
                        if (want_max) { if (v > acc) acc = v; }
                        else acc += v;
                    }
                if (!want_max) acc /= (double)(k * k);
                total += acc * coeff[((c * OH) + oh) * OW + ow];
            }
    return total;
}
static double sig11(double x) { return 1.0 / (1.0 + exp(-x)); }
// Plain-double recurrent cells (oracle for the tape compositions).
static void rnn_step_plain(const double* x, const double* h, const double* Wx, const double* Wh, const double* b, int64_t In, int64_t H, double* out) {
    for (int64_t j = 0; j < H; j++) {
        double acc = b[j];
        for (int64_t i = 0; i < In; i++) acc += x[i] * Wx[i * H + j];
        for (int64_t i = 0; i < H; i++) acc += h[i] * Wh[i * H + j];
        out[j] = tanh(acc);
    }
}
static void gru_step_plain(const double* x, const double* h,
                           const double* Wir, const double* Wiz, const double* Win,
                           const double* Whr, const double* Whz, const double* Whn,
                           const double* bir, const double* biz, const double* bin_,
                           const double* bhr, const double* bhz, const double* bhn,
                           int64_t In, int64_t H, double* out) {
    for (int64_t j = 0; j < H; j++) {
        double ar = bir[j] + bhr[j], az = biz[j] + bhz[j];
        double ax = bin_[j], ah = bhn[j];
        for (int64_t i = 0; i < In; i++) { ar += x[i] * Wir[i * H + j]; az += x[i] * Wiz[i * H + j]; ax += x[i] * Win[i * H + j]; }
        for (int64_t i = 0; i < H; i++) { ar += h[i] * Whr[i * H + j]; az += h[i] * Whz[i * H + j]; ah += h[i] * Whn[i * H + j]; }
        double r = sig11(ar), z = sig11(az);
        double n = tanh(ax + r * ah);
        out[j] = (1.0 - z) * n + z * h[j];
    }
}
static void lstm_step_plain(const double* x, const double* h, const double* c,
                            const double* Wxi, const double* Wxf, const double* Wxg, const double* Wxo,
                            const double* Whi, const double* Whf, const double* Whg, const double* Who,
                            const double* bi, const double* bf, const double* bg, const double* bo,
                            const double* bhi, const double* bhf, const double* bhg, const double* bho,
                            int64_t In, int64_t H, double* hout, double* cout) {
    for (int64_t j = 0; j < H; j++) {
        double ai = bi[j] + bhi[j], af = bf[j] + bhf[j], ag = bg[j] + bhg[j], ao = bo[j] + bho[j];
        for (int64_t i = 0; i < In; i++) { ai += x[i] * Wxi[i * H + j]; af += x[i] * Wxf[i * H + j]; ag += x[i] * Wxg[i * H + j]; ao += x[i] * Wxo[i * H + j]; }
        for (int64_t i = 0; i < H; i++) { ai += h[i] * Whi[i * H + j]; af += h[i] * Whf[i * H + j]; ag += h[i] * Whg[i * H + j]; ao += h[i] * Who[i * H + j]; }
        double ii = sig11(ai), ff = sig11(af), gg = tanh(ag), oo = sig11(ao);
        cout[j] = ff * c[j] + ii * gg;
        hout[j] = oo * tanh(cout[j]);
    }
}
static void* biased11(void* acc, void* b) { return ag_add(acc, b); }
static void run_batch12(void) {
    double h = 1e-6;
    // Pooling: max/avg, non-overlap (2,2) and overlap (2,1).
    {
        double xv[32], coeff[32];
        for (int i = 0; i < 32; i++) xv[i] = ((i * 37) % 13 - 6) * 0.41 + (i % 3) * 0.07;
        static const int64_t KS[2][2] = {{2, 2}, {2, 1}};
        for (int variant = 0; variant < 2; variant++) {
            int64_t kk = KS[variant][0], ss = KS[variant][1];
            int64_t OH = (4 - kk) / ss + 1, OW = OH;
            for (int i = 0; i < 32; i++) coeff[i] = ((i * 19) % 7 - 3) * 0.23;
            for (int want_max = 0; want_max <= 1; want_max++) {
                ag_init();
                void* tx = flt_create_4d(1, 2, 4, 4);
                for (int i = 0; i < 32; i++) flt_set(tx, i, xv[i]);
                void* tc = flt_create_4d(1, 2, OH, OW);
                for (int64_t i = 0; i < 2 * OH * OW; i++) flt_set(tc, i, coeff[i]);
                int64_t xid = ag_track_tensor(tx);
                void* out = want_max ? ag_maxpool2d(tx, kk, ss) : ag_avgpool2d(tx, kk, ss);
                void* m = ag_mul(out, tc);
                void* tot = ag_sum(m);
                ag_seed_scalar(ag_grad_id(tot), 1.0);
                ag_backward(ag_grad_id(tot));
                for (int i = 0; i < 32; i++) {
                    double a[32], b2[32];
                    memcpy(a, xv, sizeof a); memcpy(b2, xv, sizeof b2);
                    a[i] += h; b2[i] -= h;
                    char lbl[44];
                    snprintf(lbl, sizeof lbl, "b12 %spool v%d dx[%d]", want_max ? "max" : "avg", variant, i);
                    compare(lbl, ag_grad_at(xid, i),
                            (loss_pool11(a, coeff, kk, ss, want_max) - loss_pool11(b2, coeff, kk, ss, want_max)) / (2 * h), 1e-5);
                }
                ag_cleanup();
                flt_destroy(tx); flt_destroy(tc); flt_destroy(out); flt_destroy(m); flt_destroy(tot);
            }
        }
    }
    // Recurrent cells composed from ag_* primitives (mirrors nn.fl).
    {
        enum { IN = 3, HD = 4, TSTEPS = 2 };
        double xs[TSTEPS][IN] = {{0.5, -1.0, 0.3}, {1.2, 0.4, -0.6}};
        double h0v[HD] = {0.1, -0.2, 0.05, 0.3};
        double coeff[HD] = {0.7, -1.1, 0.4, 0.9};
        char lbl[48];
        // RNN
        {
            double Wx[IN * HD], Wh[HD * HD], bv[HD];
            for (int i = 0; i < IN * HD; i++) Wx[i] = ((i * 29) % 9 - 4) * 0.21;
            for (int i = 0; i < HD * HD; i++) Wh[i] = ((i * 31) % 8 - 3) * 0.17;
            for (int i = 0; i < HD; i++) bv[i] = ((i * 13) % 5 - 2) * 0.1;
            ag_init();
            void* tWx = mk2d11(Wx, IN, HD);
            void* tWh = mk2d11(Wh, HD, HD);
            void* tbv = mk2d11(bv, 1, HD);
            void* tc = mk2d11(coeff, 1, HD);
            int64_t idWx = ag_track_tensor(tWx);
            int64_t idWh = ag_track_tensor(tWh);
            int64_t idb = ag_track_tensor(tbv);
            void* hh = mk2d11(h0v, 1, HD);
            int64_t idh = ag_track_tensor(hh);
            for (int s = 0; s < TSTEPS; s++) {
                void* xt = mk2d11(xs[s], 1, IN);
                hh = biased11(ag_add(ag_matmul(xt, tWx), ag_matmul(hh, tWh)), tbv);
                hh = ag_tanh(hh);
                flt_destroy(xt);
            }
            void* tot = ag_sum(ag_mul(hh, tc));
            ag_seed_scalar(ag_grad_id(tot), 1.0);
            ag_backward(ag_grad_id(tot));
            double gw[64];
            int64_t* ids3[3] = {&idWx, &idWh, &idb};
            (void)ids3;
            // numeric over Wx, Wh, b, h0 concatenated via lambda-ish loops
            double* arrs[4] = {Wx, Wh, bv, h0v};
            int64_t ns[4] = {IN * HD, HD * HD, HD, HD};
            int64_t idsel[4] = {idWx, idWh, idb, idh};
            const char* anm[4] = {"Wx", "Wh", "b", "h0"};
            for (int a = 0; a < 4; a++) {
                for (int64_t i = 0; i < ns[a]; i++) {
                    double save = arrs[a][i];
                    double lp, lm;
                    double hh1[HD], hh2[HD];
                    arrs[a][i] = save + h;
                    rnn_step_plain(xs[0], h0v, Wx, Wh, bv, IN, HD, hh1);
                    rnn_step_plain(xs[1], hh1, Wx, Wh, bv, IN, HD, hh2);
                    lp = 0; for (int j = 0; j < HD; j++) lp += hh2[j] * coeff[j];
                    arrs[a][i] = save - h;
                    rnn_step_plain(xs[0], h0v, Wx, Wh, bv, IN, HD, hh1);
                    rnn_step_plain(xs[1], hh1, Wx, Wh, bv, IN, HD, hh2);
                    lm = 0; for (int j = 0; j < HD; j++) lm += hh2[j] * coeff[j];
                    arrs[a][i] = save;
                    snprintf(lbl, sizeof lbl, "b12 rnn d%s[%lld]", anm[a], (long long)i);
                    compare(lbl, ag_grad_at(idsel[a], i), (lp - lm) / (2 * h), 1e-5);
                }
            }
            (void)gw;
            ag_cleanup();
            flt_destroy(tWx); flt_destroy(tWh); flt_destroy(tbv); flt_destroy(tc); flt_destroy(hh); flt_destroy(tot);
        }
        // GRU + LSTM: tape compositions checked against the plain oracles
        // over a subset of representative parameter elements (full sweep
        // would be O(params) tape rebuilds; the RNN case above already
        // sweeps every element of the shared machinery).
        {
            double Wir[IN * HD], Wiz[IN * HD], Win[IN * HD], Whr[HD * HD], Whz[HD * HD], Whn[HD * HD];
            double bir[HD], biz[HD], binv[HD], bhr[HD], bhz[HD], bhn[HD];
            for (int i = 0; i < IN * HD; i++) { Wir[i] = ((i * 37) % 7 - 3) * 0.19; Wiz[i] = ((i * 41) % 9 - 4) * 0.15; Win[i] = ((i * 43) % 8 - 3) * 0.17; }
            for (int i = 0; i < HD * HD; i++) { Whr[i] = ((i * 31) % 7 - 3) * 0.13; Whz[i] = ((i * 47) % 9 - 4) * 0.11; Whn[i] = ((i * 53) % 8 - 3) * 0.16; }
            for (int i = 0; i < HD; i++) { bir[i] = 0.1 * i - 0.2; biz[i] = 0.3 - 0.1 * i; binv[i] = ((i * 7) % 3 - 1) * 0.2; bhr[i] = 0.05 * i; bhz[i] = -0.08 * i; bhn[i] = ((i * 11) % 4 - 1) * 0.15; }
            double cc[HD] = {0.3, -0.5, 0.8, -0.2};
            ag_init();
            void* tWir = mk2d11(Wir, IN, HD); void* tWiz = mk2d11(Wiz, IN, HD); void* tWin = mk2d11(Win, IN, HD);
            void* tWhr = mk2d11(Whr, HD, HD); void* tWhz = mk2d11(Whz, HD, HD); void* tWhn = mk2d11(Whn, HD, HD);
            void* tbir = mk2d11(bir, 1, HD); void* tbiz = mk2d11(biz, 1, HD); void* tbin = mk2d11(binv, 1, HD);
            void* tbhr = mk2d11(bhr, 1, HD); void* tbhz = mk2d11(bhz, 1, HD); void* tbhn = mk2d11(bhn, 1, HD);
            void* tc = mk2d11(coeff, 1, HD);
            void* tcc = mk2d11(cc, 1, HD);
            int64_t ids_g[12];
            void* tt_g[12] = {tWir, tWiz, tWin, tWhr, tWhz, tWhn, tbir, tbiz, tbin, tbhr, tbhz, tbhn};
            for (int i = 0; i < 12; i++) ids_g[i] = ag_track_tensor(tt_g[i]);
            void* hh = mk2d11(h0v, 1, HD);
            int64_t idh_g = ag_track_tensor(hh);
            void* c1 = flt_create_2d(1, HD);
            flt_fill(c1, 1.0);
            flt_destroy(c1);
            // GRU tape (mirrors kx_gru_cell): const-ones built per step.
            for (int s = 0; s < TSTEPS; s++) {
                void* xt = mk2d11(xs[s], 1, IN);
                void* ones = flt_create_2d(1, HD);
                flt_fill(ones, 1.0);
                void* r = ag_sigmoid(ag_add(ag_add(ag_add(ag_matmul(xt, tWir), tbir), ag_matmul(hh, tWhr)), tbhr));
                void* z = ag_sigmoid(ag_add(ag_add(ag_add(ag_matmul(xt, tWiz), tbiz), ag_matmul(hh, tWhz)), tbhz));
                void* n = ag_tanh(ag_add(ag_add(ag_matmul(xt, tWin), tbin), ag_mul(r, ag_add(ag_matmul(hh, tWhn), tbhn))));
                hh = ag_add(ag_mul(ag_sub(ones, z), n), ag_mul(z, hh));
                flt_destroy(xt); flt_destroy(ones);
            }
            void* tot = ag_sum(ag_mul(hh, tc));
            ag_seed_scalar(ag_grad_id(tot), 1.0);
            ag_backward(ag_grad_id(tot));
            double* arrs_g[12] = {Wir, Wiz, Win, Whr, Whz, Whn, bir, biz, binv, bhr, bhz, bhn};
            const char* anm_g[12] = {"Wir", "Wiz", "Win", "Whr", "Whz", "Whn", "bir", "biz", "bin", "bhr", "bhz", "bhn"};
            int64_t ns_g[12] = {IN * HD, IN * HD, IN * HD, HD * HD, HD * HD, HD * HD, HD, HD, HD, HD, HD, HD};
            for (int a = 0; a < 12; a++) {
                for (int64_t i = 0; i < ns_g[a]; i++) {
                    double save = arrs_g[a][i];
                    double lp, lm, h1[HD], h2[HD];
                    arrs_g[a][i] = save + h;
                    gru_step_plain(xs[0], h0v, Wir, Wiz, Win, Whr, Whz, Whn, bir, biz, binv, bhr, bhz, bhn, IN, HD, h1);
                    gru_step_plain(xs[1], h1, Wir, Wiz, Win, Whr, Whz, Whn, bir, biz, binv, bhr, bhz, bhn, IN, HD, h2);
                    lp = 0; for (int j = 0; j < HD; j++) lp += h2[j] * coeff[j];
                    arrs_g[a][i] = save - h;
                    gru_step_plain(xs[0], h0v, Wir, Wiz, Win, Whr, Whz, Whn, bir, biz, binv, bhr, bhz, bhn, IN, HD, h1);
                    gru_step_plain(xs[1], h1, Wir, Wiz, Win, Whr, Whz, Whn, bir, biz, binv, bhr, bhz, bhn, IN, HD, h2);
                    lm = 0; for (int j = 0; j < HD; j++) lm += h2[j] * coeff[j];
                    arrs_g[a][i] = save;
                    snprintf(lbl, sizeof lbl, "b12 gru d%s[%lld]", anm_g[a], (long long)i);
                    compare(lbl, ag_grad_at(ids_g[a], i), (lp - lm) / (2 * h), 1e-5);
                }
            }
            for (int i = 0; i < HD; i++) {
                double sv = h0v[i], lp, lm, h1[HD], h2[HD];
                h0v[i] = sv + h;
                gru_step_plain(xs[0], h0v, Wir, Wiz, Win, Whr, Whz, Whn, bir, biz, binv, bhr, bhz, bhn, IN, HD, h1);
                gru_step_plain(xs[1], h1, Wir, Wiz, Win, Whr, Whz, Whn, bir, biz, binv, bhr, bhz, bhn, IN, HD, h2);
                lp = 0; for (int j = 0; j < HD; j++) lp += h2[j] * coeff[j];
                h0v[i] = sv - h;
                gru_step_plain(xs[0], h0v, Wir, Wiz, Win, Whr, Whz, Whn, bir, biz, binv, bhr, bhz, bhn, IN, HD, h1);
                gru_step_plain(xs[1], h1, Wir, Wiz, Win, Whr, Whz, Whn, bir, biz, binv, bhr, bhz, bhn, IN, HD, h2);
                lm = 0; for (int j = 0; j < HD; j++) lm += h2[j] * coeff[j];
                h0v[i] = sv;
                snprintf(lbl, sizeof lbl, "b12 gru dh0[%d]", i);
                compare(lbl, ag_grad_at(idh_g, i), (lp - lm) / (2 * h), 1e-5);
            }
            ag_cleanup();
            for (int i = 0; i < 12; i++) flt_destroy(tt_g[i]);
            flt_destroy(tc); flt_destroy(tcc); flt_destroy(hh); flt_destroy(tot);
            (void)cc;
        }
        // LSTM tape: two steps, loss on h and c.
        {
            double Wxi[IN * HD], Wxf[IN * HD], Wxg[IN * HD], Wxo[IN * HD];
            double Whi[HD * HD], Whf[HD * HD], Whg[HD * HD], Who[HD * HD];
            double bi[HD], bf[HD], bg[HD], bo[HD], bhi[HD], bhf[HD], bhg[HD], bho[HD];
            for (int i = 0; i < IN * HD; i++) { Wxi[i] = ((i * 37) % 7 - 3) * 0.18; Wxf[i] = ((i * 41) % 9 - 4) * 0.14; Wxg[i] = ((i * 43) % 8 - 3) * 0.16; Wxo[i] = ((i * 47) % 7 - 3) * 0.15; }
            for (int i = 0; i < HD * HD; i++) { Whi[i] = ((i * 31) % 7 - 3) * 0.12; Whf[i] = ((i * 53) % 9 - 4) * 0.1; Whg[i] = ((i * 59) % 8 - 3) * 0.15; Who[i] = ((i * 61) % 7 - 3) * 0.13; }
            for (int i = 0; i < HD; i++) { bi[i] = 0.1 * i - 0.1; bf[i] = 0.2 - 0.05 * i; bg[i] = ((i * 7) % 3 - 1) * 0.2; bo[i] = 0.15 - 0.1 * i; bhi[i] = 0.04 * i; bhf[i] = -0.06 * i; bhg[i] = ((i * 11) % 4 - 1) * 0.12; bho[i] = 0.03 * i; }
            double c0v[HD] = {0.2, -0.1, 0.15, -0.05};
            double cc2[HD] = {0.3, -0.5, 0.8, -0.2};
            ag_init();
            void* tWxi = mk2d11(Wxi, IN, HD); void* tWxf = mk2d11(Wxf, IN, HD); void* tWxg = mk2d11(Wxg, IN, HD); void* tWxo = mk2d11(Wxo, IN, HD);
            void* tWhi = mk2d11(Whi, HD, HD); void* tWhf = mk2d11(Whf, HD, HD); void* tWhg = mk2d11(Whg, HD, HD); void* tWho = mk2d11(Who, HD, HD);
            void* tbi = mk2d11(bi, 1, HD); void* tbf = mk2d11(bf, 1, HD); void* tbg = mk2d11(bg, 1, HD); void* tbo = mk2d11(bo, 1, HD);
            void* tbhi = mk2d11(bhi, 1, HD); void* tbhf = mk2d11(bhf, 1, HD); void* tbhg = mk2d11(bhg, 1, HD); void* tbho = mk2d11(bho, 1, HD);
            void* tc = mk2d11(coeff, 1, HD);
            void* tcc = mk2d11(cc2, 1, HD);
            void* tt_l[16] = {tWxi, tWxf, tWxg, tWxo, tWhi, tWhf, tWhg, tWho, tbi, tbf, tbg, tbo, tbhi, tbhf, tbhg, tbho};
            int64_t ids_l[16];
            for (int i = 0; i < 16; i++) ids_l[i] = ag_track_tensor(tt_l[i]);
            void* hh = mk2d11(h0v, 1, HD);
            void* ccv = mk2d11(c0v, 1, HD);
            int64_t idh_l = ag_track_tensor(hh);
            int64_t idc_l = ag_track_tensor(ccv);
            // h0v was perturbed by the GRU sweep above but restored after
            // each element; reset to the canonical init to be safe.
            for (int s = 0; s < TSTEPS; s++) {
                void* xt = mk2d11(xs[s], 1, IN);
                void* gi_ = ag_sigmoid(ag_add(ag_add(ag_add(ag_matmul(xt, tWxi), tbi), ag_matmul(hh, tWhi)), tbhi));
                void* gf_ = ag_sigmoid(ag_add(ag_add(ag_add(ag_matmul(xt, tWxf), tbf), ag_matmul(hh, tWhf)), tbhf));
                void* gg_ = ag_tanh(ag_add(ag_add(ag_add(ag_matmul(xt, tWxg), tbg), ag_matmul(hh, tWhg)), tbhg));
                void* go_ = ag_sigmoid(ag_add(ag_add(ag_add(ag_matmul(xt, tWxo), tbo), ag_matmul(hh, tWho)), tbho));
                ccv = ag_add(ag_mul(gf_, ccv), ag_mul(gi_, gg_));
                hh = ag_mul(go_, ag_tanh(ccv));
                flt_destroy(xt);
            }
            void* tot = ag_add(ag_sum(ag_mul(hh, tc)), ag_sum(ag_mul(ccv, tcc)));
            ag_seed_scalar(ag_grad_id(tot), 1.0);
            ag_backward(ag_grad_id(tot));
            double* arrs_l[16] = {Wxi, Wxf, Wxg, Wxo, Whi, Whf, Whg, Who, bi, bf, bg, bo, bhi, bhf, bhg, bho};
            const char* anm_l[16] = {"Wxi", "Wxf", "Wxg", "Wxo", "Whi", "Whf", "Whg", "Who", "bi", "bf", "bg", "bo", "bhi", "bhf", "bhg", "bho"};
            int64_t ns_l[16] = {IN * HD, IN * HD, IN * HD, IN * HD, HD * HD, HD * HD, HD * HD, HD * HD, HD, HD, HD, HD, HD, HD, HD, HD};
            for (int a = 0; a < 16; a++) {
                for (int64_t i = 0; i < ns_l[a]; i++) {
                    double save = arrs_l[a][i];
                    double lp, lm, h1[HD], h2[HD], c1_[HD], c2_[HD];
                    arrs_l[a][i] = save + h;
                    lstm_step_plain(xs[0], h0v, c0v, Wxi, Wxf, Wxg, Wxo, Whi, Whf, Whg, Who, bi, bf, bg, bo, bhi, bhf, bhg, bho, IN, HD, h1, c1_);
                    lstm_step_plain(xs[1], h1, c1_, Wxi, Wxf, Wxg, Wxo, Whi, Whf, Whg, Who, bi, bf, bg, bo, bhi, bhf, bhg, bho, IN, HD, h2, c2_);
                    lp = 0; for (int j = 0; j < HD; j++) lp += h2[j] * coeff[j] + c2_[j] * cc2[j];
                    arrs_l[a][i] = save - h;
                    lstm_step_plain(xs[0], h0v, c0v, Wxi, Wxf, Wxg, Wxo, Whi, Whf, Whg, Who, bi, bf, bg, bo, bhi, bhf, bhg, bho, IN, HD, h1, c1_);
                    lstm_step_plain(xs[1], h1, c1_, Wxi, Wxf, Wxg, Wxo, Whi, Whf, Whg, Who, bi, bf, bg, bo, bhi, bhf, bhg, bho, IN, HD, h2, c2_);
                    lm = 0; for (int j = 0; j < HD; j++) lm += h2[j] * coeff[j] + c2_[j] * cc2[j];
                    arrs_l[a][i] = save;
                    snprintf(lbl, sizeof lbl, "b12 lstm d%s[%lld]", anm_l[a], (long long)i);
                    compare(lbl, ag_grad_at(ids_l[a], i), (lp - lm) / (2 * h), 1e-5);
                }
            }
            for (int i = 0; i < HD; i++) {
                double sv = h0v[i], lp, lm, h1[HD], h2[HD], c1_[HD], c2_[HD];
                h0v[i] = sv + h;
                lstm_step_plain(xs[0], h0v, c0v, Wxi, Wxf, Wxg, Wxo, Whi, Whf, Whg, Who, bi, bf, bg, bo, bhi, bhf, bhg, bho, IN, HD, h1, c1_);
                lstm_step_plain(xs[1], h1, c1_, Wxi, Wxf, Wxg, Wxo, Whi, Whf, Whg, Who, bi, bf, bg, bo, bhi, bhf, bhg, bho, IN, HD, h2, c2_);
                lp = 0; for (int j = 0; j < HD; j++) lp += h2[j] * coeff[j] + c2_[j] * cc2[j];
                h0v[i] = sv - h;
                lstm_step_plain(xs[0], h0v, c0v, Wxi, Wxf, Wxg, Wxo, Whi, Whf, Whg, Who, bi, bf, bg, bo, bhi, bhf, bhg, bho, IN, HD, h1, c1_);
                lstm_step_plain(xs[1], h1, c1_, Wxi, Wxf, Wxg, Wxo, Whi, Whf, Whg, Who, bi, bf, bg, bo, bhi, bhf, bhg, bho, IN, HD, h2, c2_);
                lm = 0; for (int j = 0; j < HD; j++) lm += h2[j] * coeff[j] + c2_[j] * cc2[j];
                h0v[i] = sv;
                snprintf(lbl, sizeof lbl, "b12 lstm dh0[%d]", i);
                compare(lbl, ag_grad_at(idh_l, i), (lp - lm) / (2 * h), 1e-5);
            }
            for (int i = 0; i < HD; i++) {
                double sv = c0v[i], lp, lm, h1[HD], h2[HD], c1_[HD], c2_[HD];
                c0v[i] = sv + h;
                lstm_step_plain(xs[0], h0v, c0v, Wxi, Wxf, Wxg, Wxo, Whi, Whf, Whg, Who, bi, bf, bg, bo, bhi, bhf, bhg, bho, IN, HD, h1, c1_);
                lstm_step_plain(xs[1], h1, c1_, Wxi, Wxf, Wxg, Wxo, Whi, Whf, Whg, Who, bi, bf, bg, bo, bhi, bhf, bhg, bho, IN, HD, h2, c2_);
                lp = 0; for (int j = 0; j < HD; j++) lp += h2[j] * coeff[j] + c2_[j] * cc2[j];
                c0v[i] = sv - h;
                lstm_step_plain(xs[0], h0v, c0v, Wxi, Wxf, Wxg, Wxo, Whi, Whf, Whg, Who, bi, bf, bg, bo, bhi, bhf, bhg, bho, IN, HD, h1, c1_);
                lstm_step_plain(xs[1], h1, c1_, Wxi, Wxf, Wxg, Wxo, Whi, Whf, Whg, Who, bi, bf, bg, bo, bhi, bhf, bhg, bho, IN, HD, h2, c2_);
                lm = 0; for (int j = 0; j < HD; j++) lm += h2[j] * coeff[j] + c2_[j] * cc2[j];
                c0v[i] = sv;
                snprintf(lbl, sizeof lbl, "b12 lstm dc0[%d]", i);
                compare(lbl, ag_grad_at(idc_l, i), (lp - lm) / (2 * h), 1e-5);
            }
            ag_cleanup();
            for (int i = 0; i < 16; i++) flt_destroy(tt_l[i]);
            flt_destroy(tc); flt_destroy(tcc); flt_destroy(hh); flt_destroy(ccv); flt_destroy(tot);
        }
    }
}

int main(void) {
    // f64: h well inside double precision, tight tolerance.
    run_pass("f64", 0, 1e-6, 1e-5);

    // f32: h must clear the single-precision noise floor (1e-7 relative) by
    // a wide margin or the difference is pure rounding, and the tolerance is
    // sized to what f32 can represent (~1e-7) with room for accumulated
    // error through six ops.
    run_pass("f32", 1, 1e-2, 2e-3);

    // Widened rules. matmul first (ledger order); f64 tight, f32 loose.
    run_mmul("f64mm", 0, 1e-6, 1e-5);
    run_mmul("f32mm", 1, 1e-2, 2e-3);

    // Unaries + mean over f64 at the same tight settings.
    static const struct { int kind; const char* nm; double b; int want_db; } P[] = {
        {0, "f64 sigmoid", -0.2, 1}, {1, "f64 exp", 0.0, 0}, {2, "f64 tanh", 0.0, 0},
        {3, "f64 log", 2.0, 0}, {4, "f64 relu", -0.15, 0}, {5, "f64 neg", 0.0, 0},
        {6, "f64 mean", -0.2, 1},
    };
    for (size_t p = 0; p < sizeof P / sizeof P[0]; p++)
        run_unary(P[p].kind, P[p].nm, 0, 1e-6, 1e-5, P[p].b, P[p].want_db);

    // f32 composite through the SAME kind-0 chain (sigmoid of w*x+b, mean) --
    // verifies the f32 narrowing happens at the same rounding points the
    // numeric reference modeled above.
    run_unary(0, "f32 sigmoid", 1, 1e-2, 2e-3, -0.2, 1);

    run_batch5();
    run_batch10();
    run_batch11();
    run_batch12();
    printf("gradcheck: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}