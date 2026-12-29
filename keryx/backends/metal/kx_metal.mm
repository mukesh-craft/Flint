// kx_metal.mm - Keryx Metal backend host runtime (Batch 1).
//
// Owns the MTLDevice, one command queue, the pipeline cache and the
// reusable unified-memory buffer pool described in spec sections 4A/4B/4D.
// This is the ONLY file that talks to Metal objects; everything above it
// sees the plain C ABI in kx_metal.h. All public entry points are
// serialized on one mutex: dispatch is cheap to serialize here, and it
// makes pool/handle lifetimes trivially safe (spec section 10,
// concurrency). A lock-free fast path is a later batch concern, measured
// only if profiling demands it.
//
// Library loading order: precompiled .metallib (production; the Makefile
// builds it when the metal tool exists) then runtime source compilation
// from kernels.metal (development; works with Command Line Tools only).

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <mach-o/dyld.h>
#import <dlfcn.h>

#include "kx_metal.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace {

// ---- parameter structs: must match kernels.metal exactly -----------------
struct GemmParams  { uint32_t M, K, N; int32_t act; uint32_t has_bias; };
struct BatchParams { uint32_t M, K, N; int32_t act; uint32_t has_bias;
                     uint32_t strideA, strideB, strideC; };
struct GemvParams  { uint32_t K; int32_t act; uint32_t has_bias, vec4, pad; };
struct QuantParams { uint32_t M, K, N; int32_t act; uint32_t has_bias, kHalf, pad0, pad1; };
struct VecParams   { uint32_t n; };
struct ActParams   { uint32_t n; int32_t mode; uint32_t pad0, pad1; };
struct BiasActParams { uint32_t M, N; int32_t act; uint32_t pad; };
struct SumParams   { uint32_t n, nGroups, stride, pad; };
struct RowParams   { uint32_t cols; float scale; float eps; uint32_t has_second, pad; };
struct EmbParams   { uint32_t num, dim, pad0, pad1; };
struct AttnParams  { uint32_t S, D; float scale; uint32_t causal, pad0, pad1, pad2; };
struct Sdpa2dParams { uint32_t Tq, Tk, Dq, Dk, hd, rep; float scale; uint32_t has_mask; };
struct ConvParams  { uint32_t N, Cin, H, W, Cout, KH, KW, Ho, Wo, stride, pad, act, has_bias; };
struct UnaryBwdParams { uint32_t n; int32_t mode; uint32_t pad0, pad1; float aux; };
struct ColSumParams { uint32_t M, N, pad0, pad1; };

struct Ctx {
    std::mutex mtx;
    bool tried = false;
    bool ok = false;
    id<MTLDevice> dev = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLLibrary> lib = nil;
    id<MTLBuffer> dummy = nil;
    std::string libSource;
    std::string devName;
    std::string infoStr;
    std::string lastErr = "no error";
    double lastGpuMs = 0.0;
    std::map<std::string, id<MTLComputePipelineState>> pipes;
    std::map<size_t, std::vector<id<MTLBuffer>>> pool;
    size_t poolBytes = 0;
    std::map<uint64_t, id<MTLBuffer>> handles;
    std::map<uint64_t, size_t> handleBytes;
    uint64_t nextHandle = 1;
    struct Batch {
        id<MTLCommandBuffer> cb = nil;
        std::vector<id<MTLBuffer>> retained;
        struct CopyBack { void* dst; id<MTLBuffer> src; size_t bytes; };
        std::vector<CopyBack> copybacks;
    };
    std::map<uint64_t, Batch> batches;
    uint64_t nextBatch = 1;
    // Batch 12 session: one retained command buffer for a run of
    // host-pointer ops; copybacks defer to kx_metal_batch_end.
    id<MTLCommandBuffer> sessionCb = nil;
    std::vector<id<MTLBuffer>> sessionHeld;
    struct SessionCopy { void* dst; id<MTLBuffer> src; size_t bytes; };
    std::vector<SessionCopy> sessionCopies;
};

Ctx& CX() { static Ctx c; return c; }

bool fail(const std::string& msg) { CX().lastErr = msg; return false; }

bool fileExists(const std::string& p) {
    return [[NSFileManager defaultManager] fileExistsAtPath:[NSString stringWithUTF8String:p.c_str()]];
}

std::string exeDir() {
    char buf[4096];
    uint32_t sz = sizeof(buf);
    if (_NSGetExecutablePath(buf, &sz) != 0) return ".";
    std::string p(buf);
    size_t slash = p.find_last_of('/');
    return slash == std::string::npos ? "." : p.substr(0, slash);
}

bool initLocked() {
    Ctx& c = CX();
    if (c.tried) return c.ok;
    c.tried = true;
    @autoreleasepool {
        c.dev = MTLCreateSystemDefaultDevice();
        if (!c.dev) return fail("kx_metal: no Metal device available");
        c.devName = [c.dev.name UTF8String];
        c.queue = [c.dev newCommandQueue];
        if (!c.queue) return fail("kx_metal: could not create command queue");
        c.dummy = [c.dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        if (!c.dummy) return fail("kx_metal: could not create dummy buffer");
        std::vector<std::string> libPaths, srcPaths;
        const char* envLib = getenv("KX_METAL_LIB");
        const char* envSrc = getenv("KX_METAL_SOURCE");
        std::string ed = exeDir();
        if (envLib && *envLib) libPaths.push_back(envLib);
        libPaths.push_back(ed + "/default.metallib");
        libPaths.push_back(ed + "/kernels.metallib");
        libPaths.push_back("default.metallib");
        libPaths.push_back("kernels.metallib");
        libPaths.push_back("backends/metal/default.metallib");
        if (envSrc && *envSrc) srcPaths.push_back(envSrc);
        {
            Dl_info kxInfo;
            if (dladdr((void*)&initLocked, &kxInfo) && kxInfo.dli_fname) {
                std::string libPathStr(kxInfo.dli_fname);
                size_t sl = libPathStr.find_last_of('/');
                std::string libDir = (sl == std::string::npos) ? "." : libPathStr.substr(0, sl);
                srcPaths.push_back(libDir + "/kernels.metal");
                srcPaths.push_back(libDir + "/keryx/backends/metal/kernels.metal");
                srcPaths.push_back(libDir + "/../../keryx/backends/metal/kernels.metal");
            }
        }
        srcPaths.push_back(ed + "/kernels.metal");
        srcPaths.push_back("kernels.metal");
        srcPaths.push_back("backends/metal/kernels.metal");
        srcPaths.push_back("keryx/backends/metal/kernels.metal");
        srcPaths.push_back(ed + "/../../keryx/backends/metal/kernels.metal");
        NSError* err = nil;
        for (auto& p : libPaths) {
            if (!fileExists(p)) continue;
            c.lib = [c.dev newLibraryWithURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:p.c_str()]] error:&err];
            if (c.lib) { c.libSource = "metallib:" + p; break; }
            fail(std::string("kx_metal: metallib load failed: ") + (err ? [[err localizedDescription] UTF8String] : "?"));
            err = nil;
        }
        if (!c.lib) {
            for (auto& p : srcPaths) {
                if (!fileExists(p)) continue;
                NSError* readErr = nil;
                NSString* src = [NSString stringWithContentsOfFile:[NSString stringWithUTF8String:p.c_str()] encoding:NSUTF8StringEncoding error:&readErr];
                if (!src) continue;
                c.lib = [c.dev newLibraryWithSource:src options:nil error:&err];
                if (c.lib) { c.libSource = "runtime-source:" + p; break; }
                fail(std::string("kx_metal: kernel compile failed: ") + (err ? [[err localizedDescription] UTF8String] : "?"));
                err = nil;
            }
        }
        if (!c.lib) {
            if (c.lastErr == "no error")
                fail("kx_metal: no metallib and no kernels.metal found (set KX_METAL_LIB or KX_METAL_SOURCE)");
            return false;
        }
        c.ok = true;
        return true;
    }
}

id<MTLComputePipelineState> pipeline(const std::string& name) {
    Ctx& c = CX();
    auto it = c.pipes.find(name);
    if (it != c.pipes.end()) return it->second;
    id<MTLFunction> fn = [c.lib newFunctionWithName:[NSString stringWithUTF8String:name.c_str()]];
    if (!fn) { fail("kx_metal: kernel not found: " + name); return nil; }
    NSError* err = nil;
    id<MTLComputePipelineState> ps = [c.dev newComputePipelineStateWithFunction:fn error:&err];
    if (!ps) {
        fail("kx_metal: pipeline creation failed for " + name + ": " + (err ? [[err localizedDescription] UTF8String] : "?"));
        return nil;
    }
    c.pipes[name] = ps;
    return ps;
}

size_t roundUp(size_t v, size_t a) { return ((v + a - 1) / a) * a; }

// ---- validation (spec section 10) ------------------------------------------
bool checkedBytes(uint64_t elems, uint64_t elemSize, size_t& bytes, const char* what) {
    __uint128_t b = (__uint128_t)elems * elemSize;
    if (b == 0 || b > (__uint128_t)SIZE_MAX) {
        char buf[160];
        snprintf(buf, sizeof(buf), "kx_metal: %s size overflow (%llu elems)", what, (unsigned long long)elems);
        return fail(buf);
    }
    bytes = (size_t)b;
    if (CX().dev && bytes > [CX().dev maxBufferLength]) {
        char buf[160];
        snprintf(buf, sizeof(buf), "kx_metal: %s of %zu bytes exceeds device maxBufferLength", what, bytes);
        return fail(buf);
    }
    return true;
}

bool needPtr(const void* p, const char* what) {
    if (!p) return fail(std::string("kx_metal: NULL ") + what + " pointer");
    return true;
}

bool validAct(int act) {
    if (act < 0 || act > 5) return fail("kx_metal: activation mode out of range 0..5");
    return true;
}

// ---- buffer pool -------------------------------------------------------------
id<MTLBuffer> acquireLocked(size_t bytes) {
    Ctx& c = CX();
    size_t cls = roundUp(bytes, 256);
    if (c.sessionCb) {
        // Session buffers are never pooled/reused mid-session: a
        // deferred copyback may still read them at batch end.
        id<MTLBuffer> b = [c.dev newBufferWithLength:cls options:MTLResourceStorageModeShared];
        if (!b) fail("kx_metal: buffer allocation failed");
        else c.sessionHeld.push_back(b);
        return b;
    }
    auto it = c.pool.find(cls);
    if (it != c.pool.end() && !it->second.empty()) {
        id<MTLBuffer> b = it->second.back();
        it->second.pop_back();
        c.poolBytes -= cls;
        return b;
    }
    id<MTLBuffer> b = [c.dev newBufferWithLength:cls options:MTLResourceStorageModeShared];
    if (!b) fail("kx_metal: buffer allocation failed");
    return b;
}

static size_t poolCapBytes() {
    // Pooled (cached, free-list) bytes cap: buffers released beyond
    // the cap are deallocated instead of pooled (Batch 9 memory
    // budget). Env KX_METAL_POOL_MAX_MB: >0 = MiB cap, 0 = unlimited,
    // default 512 MiB. Live handles are never evicted.
    static const size_t cap = []() -> size_t {
        const char* e = getenv("KX_METAL_POOL_MAX_MB");
        if (e) {
            long v = atol(e);
            if (v > 0) return (size_t)v << 20;
            if (v == 0) return SIZE_MAX;
        }
        return (size_t)512 << 20;
    }();
    return cap;
}

void releaseLocked(id<MTLBuffer> b) {
    if (!b) return;
    Ctx& c = CX();
    if (c.sessionCb) return; // held until kx_metal_batch_end
    size_t cls = (size_t)[b length];
    size_t cap = poolCapBytes();
    if (cap != SIZE_MAX && c.poolBytes + cls > cap) return; // drop: ARC releases it
    c.pool[cls].push_back(b);
    c.poolBytes += cls;
}

// Host copyback of a GPU result buffer. Inside a session the copy
// is deferred to kx_metal_batch_end (the GPU has not run yet);
// outside, it copies immediately after the per-op wait.
void copyBackLocked(id<MTLBuffer> buf, void* dst, size_t bytes) {
    if (!buf || !dst || !bytes) return;
    Ctx& c = CX();
    if (c.sessionCb) {
        c.sessionCopies.push_back({dst, buf, bytes});
        return;
    }
    memcpy(dst, [buf contents], bytes);
}

id<MTLBuffer> uploadLocked(const void* src, size_t bytes) {
    id<MTLBuffer> b = acquireLocked(bytes);
    if (!b) return nil;
    memcpy([b contents], src, bytes);
    return b;
}

// ---- dispatch ------------------------------------------------------------------
using EncodeFn = void (^)(id<MTLComputeCommandEncoder>);

bool runLocked(const std::string& name, MTLSize groups, MTLSize threads, EncodeFn encode, id<MTLCommandBuffer> batchCb = nil) {
    Ctx& c = CX();
    id<MTLComputePipelineState> ps = pipeline(name);
    if (!ps) return false;
    if ([ps maxTotalThreadsPerThreadgroup] < threads.width * threads.height * threads.depth) {
        fail("kx_metal: threadgroup size exceeds pipeline limit for " + name);
        return false;
    }
    @autoreleasepool {
        id<MTLCommandBuffer> useCb = batchCb ? batchCb : c.sessionCb;
        if (useCb) {
            id<MTLComputeCommandEncoder> enc = [useCb computeCommandEncoder];
            [enc setComputePipelineState:ps];
            encode(enc);
            [enc dispatchThreadgroups:groups threadsPerThreadgroup:threads];
            [enc endEncoding];
            return true;
        }
        id<MTLCommandBuffer> cb = [c.queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:ps];
        encode(enc);
        [enc dispatchThreadgroups:groups threadsPerThreadgroup:threads];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status == MTLCommandBufferStatusError) {
            fail(std::string("kx_metal: command buffer error in ") + name + ": " + (cb.error ? [[cb.error localizedDescription] UTF8String] : "?"));
            return false;
        }
        double gs = cb.GPUStartTime, ge = cb.GPUEndTime;
        if (ge > gs && gs > 0) c.lastGpuMs = (ge - gs) * 1000.0;
        return true;
    }
}

MTLSize grid64(uint32_t M, uint32_t N) {
    return MTLSizeMake((N + 63) / 64, (M + 63) / 64, 1);
}

bool gemmLocked(uint32_t M, uint32_t K, uint32_t N, id<MTLBuffer> A, id<MTLBuffer> B,
                id<MTLBuffer> bias, id<MTLBuffer> C, int transB, int act,
                int kernelVer = 0, id<MTLCommandBuffer> batchCb = nil) {
    Ctx& c = CX();
    GemmParams p{M, K, N, act, bias ? 1u : 0u};
    int ver = kernelVer;
    if (ver == 0) ver = (M >= 2048 && N >= 2048) ? 2 : 1;  // measured crossover (bench v1 vs v2)
    std::string name;
    MTLSize groups;
    if (ver == 3) {
        bool vec4ok = (K % 4 == 0) && (transB || (N % 4 == 0));
        if (vec4ok) {
            name = transB ? "kx_matmul_tiled_vec4_transb_f32" : "kx_matmul_tiled_vec4_f32";
            groups = grid64(M, N);
        } else {
            name = transB ? "kx_matmul_tiled_transb_f32" : "kx_matmul_tiled_f32";
            groups = grid64(M, N);
        }
    } else if (ver == 2) {
        name = transB ? "kx_matmul_128x64_transb_f32" : "kx_matmul_128x64_f32";
        groups = MTLSizeMake((N + 63) / 64, (M + 127) / 128, 1);
    } else {
        name = transB ? "kx_matmul_tiled_transb_f32" : "kx_matmul_tiled_f32";
        groups = grid64(M, N);
    }
    return runLocked(name, groups, MTLSizeMake(16, 16, 1), ^(id<MTLComputeCommandEncoder> enc) {
        [enc setBuffer:A offset:0 atIndex:0];
        [enc setBuffer:B offset:0 atIndex:1];
        [enc setBuffer:(bias ?: c.dummy) offset:0 atIndex:2];
        [enc setBuffer:C offset:0 atIndex:3];
        [enc setBytes:&p length:sizeof(p) atIndex:4];
    }, batchCb);
}

bool gemvLocked(uint32_t rows, uint32_t K, id<MTLBuffer> W, id<MTLBuffer> x,
                id<MTLBuffer> bias, id<MTLBuffer> y, int act,
                id<MTLCommandBuffer> batchCb = nil) {
    Ctx& c = CX();
    GemvParams p{K, act, bias ? 1u : 0u, (K % 4 == 0) ? 1u : 0u, 0};
    return runLocked("kx_gemv_f32", MTLSizeMake(rows, 1, 1), MTLSizeMake(32, 1, 1),
                     ^(id<MTLComputeCommandEncoder> enc) {
        [enc setBuffer:W offset:0 atIndex:0];
        [enc setBuffer:x offset:0 atIndex:1];
        [enc setBuffer:(bias ?: c.dummy) offset:0 atIndex:2];
        [enc setBuffer:y offset:0 atIndex:3];
        [enc setBytes:&p length:sizeof(p) atIndex:4];
    }, batchCb);
}

} // namespace

extern "C" {

int kx_metal_init(void) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    return initLocked() ? 1 : 0;
}

int kx_metal_available(void) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    return initLocked() ? 1 : 0;
}

const char* kx_metal_device_name(void) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    initLocked();
    return CX().devName.c_str();
}

const char* kx_metal_backend_info(void) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    initLocked();
    Ctx& c = CX();
    char buf[512];
    snprintf(buf, sizeof(buf), "metal device=%s lib=%s pipelines=%zu pool_cached=%zuB",
             c.devName.c_str(), c.libSource.c_str(), c.pipes.size(), c.poolBytes);
    c.infoStr = buf;
    return c.infoStr.c_str();
}

const char* kx_metal_last_error(void) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    return CX().lastErr.c_str();
}

double kx_metal_last_gpu_ms(void) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    return CX().lastGpuMs;
}

void kx_metal_synchronize(void) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    @autoreleasepool {
        if (CX().queue) {
            id<MTLCommandBuffer> cb = [CX().queue commandBuffer];
            [cb commit];
            [cb waitUntilCompleted];
        }
    }
}

size_t kx_metal_pool_cached_bytes(void) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    return CX().poolBytes;
}

void kx_metal_clear_pool(void) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    Ctx& c = CX();
    c.pool.clear();
    c.handles.clear();
    c.handleBytes.clear();
    c.poolBytes = 0;
}

uint64_t kx_buf_new(size_t bytes) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked() || bytes == 0) return 0;
    size_t cls = roundUp(bytes, 256);
    id<MTLBuffer> b = [CX().dev newBufferWithLength:cls options:MTLResourceStorageModeShared];
    if (!b) { fail("kx_metal: kx_buf_new allocation failed"); return 0; }
    uint64_t h = CX().nextHandle++;
    CX().handles[h] = b;
    CX().handleBytes[h] = bytes;
    return h;
}

static id<MTLBuffer> resolveHandle(uint64_t h) {
    auto it = CX().handles.find(h);
    return it == CX().handles.end() ? nil : it->second;
}

int kx_buf_write(uint64_t h, const void* src, size_t bytes) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    id<MTLBuffer> b = resolveHandle(h);
    if (!b || !src || bytes > CX().handleBytes[h]) { fail("kx_metal: kx_buf_write bad handle/args"); return 0; }
    memcpy([b contents], src, bytes);
    return 1;
}

int kx_buf_read(uint64_t h, void* dst, size_t bytes) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    id<MTLBuffer> b = resolveHandle(h);
    if (!b || !dst || bytes > CX().handleBytes[h]) { fail("kx_metal: kx_buf_read bad handle/args"); return 0; }
    copyBackLocked(b, dst, bytes);
    return 1;
}

void* kx_buf_host_ptr(uint64_t h) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    id<MTLBuffer> b = resolveHandle(h);
    return b ? [b contents] : nullptr;
}

void kx_buf_free(uint64_t h) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    CX().handles.erase(h);
    CX().handleBytes.erase(h);
}

int kx_metal_matmul_buf(uint32_t M, uint32_t K, uint32_t N,
                        uint64_t A, uint64_t B, const float* bias, uint64_t C,
                        int transB, int act) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked() || !validAct(act) || !M || !K || !N) { fail("kx_metal: matmul_buf bad dims/act"); return 0; }
    id<MTLBuffer> aB = resolveHandle(A), bB = resolveHandle(B), cB = resolveHandle(C);
    if (!aB || !bB || !cB) { fail("kx_metal: matmul_buf bad handle"); return 0; }
    id<MTLBuffer> biasB = nil;
    if (bias) {
        biasB = uploadLocked(bias, (size_t)N * sizeof(float));
        if (!biasB) return 0;
    }
    bool ok = gemmLocked(M, K, N, aB, bB, biasB, cB, transB, act);
    if (biasB) releaseLocked(biasB);
    return ok ? 1 : 0;
}

static int matmulHost(uint32_t M, uint32_t K, uint32_t N, const float* A, const float* B,
                      const float* bias, float* C, int transB, int act) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked() || !validAct(act)) return 0;
    if (!M || !K || !N) { fail("kx_metal: matmul zero dimension"); return 0; }
    if (!needPtr(A, "A") || !needPtr(B, "B") || !needPtr(C, "C")) return 0;
    size_t aBytes, bBytes, cBytes;
    bool t = transB != 0;
    if (!checkedBytes((uint64_t)M * K, 4, aBytes, "A") ||
        !checkedBytes(t ? (uint64_t)N * K : (uint64_t)K * N, 4, bBytes, "B") ||
        !checkedBytes((uint64_t)M * N, 4, cBytes, "C")) return 0;
    id<MTLBuffer> aB = uploadLocked(A, aBytes);
    id<MTLBuffer> bB = uploadLocked(B, bBytes);
    id<MTLBuffer> cB = acquireLocked(cBytes);
    id<MTLBuffer> biasB = nil;
    if (bias) biasB = uploadLocked(bias, (size_t)N * sizeof(float));
    if (!aB || !bB || !cB || (bias && !biasB)) {
        releaseLocked(aB); releaseLocked(bB); releaseLocked(cB);
        if (biasB) releaseLocked(biasB);
        return 0;
    }
    bool ok = gemmLocked(M, K, N, aB, bB, biasB, cB, t, act);
    if (ok) copyBackLocked(cB, C, cBytes);
    releaseLocked(aB); releaseLocked(bB); releaseLocked(cB);
    if (biasB) releaseLocked(biasB);
    return ok ? 1 : 0;
}

int kx_metal_matmul_f32(uint32_t M, uint32_t K, uint32_t N,
                        const float* A, const float* B, float* C, int transB) {
    return matmulHost(M, K, N, A, B, nullptr, C, transB, KX_ACT_NONE);
}

int kx_metal_matmul_bias_act_f32(uint32_t M, uint32_t K, uint32_t N,
                                 const float* A, const float* B,
                                 const float* bias, float* C, int transB, int act) {
    return matmulHost(M, K, N, A, B, bias, C, transB, act);
}

int kx_metal_batched_matmul_f32(uint32_t batch, uint32_t M, uint32_t K, uint32_t N,
                                const float* A, const float* B, float* C,
                                uint32_t strideA, uint32_t strideB, uint32_t strideC,
                                int transB) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked()) return 0;
    if (!batch || !M || !K || !N) { fail("kx_metal: batched matmul zero dimension"); return 0; }
    if (!needPtr(A, "A") || !needPtr(B, "B") || !needPtr(C, "C")) return 0;
    uint64_t aElems = (uint64_t)(batch - 1) * strideA + (uint64_t)M * K;
    uint64_t bElems = (uint64_t)(batch - 1) * strideB + (transB ? (uint64_t)N * K : (uint64_t)K * N);
    uint64_t cElems = (uint64_t)(batch - 1) * strideC + (uint64_t)M * N;
    size_t aBytes, bBytes, cBytes;
    if (!checkedBytes(aElems, 4, aBytes, "A") || !checkedBytes(bElems, 4, bBytes, "B") ||
        !checkedBytes(cElems, 4, cBytes, "C")) return 0;
    id<MTLBuffer> aB = uploadLocked(A, aBytes);
    id<MTLBuffer> bB = uploadLocked(B, bBytes);
    id<MTLBuffer> cB = acquireLocked(cBytes);
    if (!aB || !bB || !cB) return 0;
    BatchParams p{M, K, N, KX_ACT_NONE, 0, strideA, strideB, strideC};
    std::string name = transB ? "kx_batched_matmul_transb_f32" : "kx_batched_matmul_f32";
    MTLSize groups = grid64(M, N);
    groups.depth = batch;
    bool ok = runLocked(name, groups, MTLSizeMake(16, 16, 1), ^(id<MTLComputeCommandEncoder> enc) {
        [enc setBuffer:aB offset:0 atIndex:0];
        [enc setBuffer:bB offset:0 atIndex:1];
        [enc setBuffer:CX().dummy offset:0 atIndex:2];
        [enc setBuffer:cB offset:0 atIndex:3];
        [enc setBytes:&p length:sizeof(p) atIndex:4];
    });
    if (ok) copyBackLocked(cB, C, cBytes);
    releaseLocked(aB); releaseLocked(bB); releaseLocked(cB);
    return ok ? 1 : 0;
}

int kx_metal_gemv_buf(uint32_t rows, uint32_t K, uint64_t W, uint64_t x,
                      const float* bias, uint64_t y, int act) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked() || !validAct(act) || !rows || !K) { fail("kx_metal: gemv_buf bad dims/act"); return 0; }
    id<MTLBuffer> wB = resolveHandle(W), xB = resolveHandle(x), yB = resolveHandle(y);
    if (!wB || !xB || !yB) { fail("kx_metal: gemv_buf bad handle"); return 0; }
    id<MTLBuffer> biasB = nil;
    if (bias) biasB = uploadLocked(bias, (size_t)rows * sizeof(float));
    bool ok = gemvLocked(rows, K, wB, xB, biasB, yB, act);
    if (biasB) releaseLocked(biasB);
    return ok ? 1 : 0;
}

int kx_metal_gemv_f32(uint32_t rows, uint32_t K, const float* W, const float* x,
                      const float* bias, float* y, int act) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked() || !validAct(act)) return 0;
    if (!rows || !K) { fail("kx_metal: gemv zero dimension"); return 0; }
    if (!needPtr(W, "W") || !needPtr(x, "x") || !needPtr(y, "y")) return 0;
    size_t wBytes, xBytes, yBytes;
    if (!checkedBytes((uint64_t)rows * K, 4, wBytes, "W") ||
        !checkedBytes(K, 4, xBytes, "x") || !checkedBytes(rows, 4, yBytes, "y")) return 0;
    id<MTLBuffer> wB = uploadLocked(W, wBytes);
    id<MTLBuffer> xB = uploadLocked(x, xBytes);
    id<MTLBuffer> yB = acquireLocked(yBytes);
    id<MTLBuffer> biasB = nil;
    if (bias) biasB = uploadLocked(bias, yBytes);
    if (!wB || !xB || !yB || (bias && !biasB)) return 0;
    bool ok = gemvLocked(rows, K, wB, xB, biasB, yB, act);
    if (ok) copyBackLocked(yB, y, yBytes);
    releaseLocked(wB); releaseLocked(xB); releaseLocked(yB);
    if (biasB) releaseLocked(biasB);
    return ok ? 1 : 0;
}

static int quantHost(uint32_t M, uint32_t K, uint32_t N, const float* A,
                     const void* W, const float* scale,
                     const float* bias, float* C, int act, bool is4) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked() || !validAct(act)) return 0;
    if (!M || !K || !N) { fail("kx_metal: quantized matmul zero dimension"); return 0; }
    if (!needPtr(A, "A") || !needPtr(W, "W") || !needPtr(scale, "scale") || !needPtr(C, "C")) return 0;
    uint32_t kHalf = (K + 1) / 2;
    size_t aBytes, wBytes, cBytes;
    if (!checkedBytes((uint64_t)M * K, 4, aBytes, "A") ||
        !checkedBytes(is4 ? (uint64_t)N * kHalf : (uint64_t)N * K, 1, wBytes, "W") ||
        !checkedBytes((uint64_t)M * N, 4, cBytes, "C")) return 0;
    id<MTLBuffer> aB = uploadLocked(A, aBytes);
    id<MTLBuffer> wB = uploadLocked(W, wBytes);
    id<MTLBuffer> sB = uploadLocked(scale, (size_t)N * sizeof(float));
    id<MTLBuffer> cB = acquireLocked(cBytes);
    id<MTLBuffer> biasB = nil;
    if (bias) biasB = uploadLocked(bias, (size_t)N * sizeof(float));
    if (!aB || !wB || !sB || !cB || (bias && !biasB)) return 0;
    QuantParams p{M, K, N, act, bias ? 1u : 0u, kHalf, 0, 0};
    bool ok = runLocked(is4 ? "kx_matmul_w4a32_f32" : "kx_matmul_w8a32_f32",
                        grid64(M, N), MTLSizeMake(16, 16, 1),
                        ^(id<MTLComputeCommandEncoder> enc) {
        [enc setBuffer:aB offset:0 atIndex:0];
        [enc setBuffer:wB offset:0 atIndex:1];
        [enc setBuffer:sB offset:0 atIndex:2];
        [enc setBuffer:(biasB ?: CX().dummy) offset:0 atIndex:3];
        [enc setBuffer:cB offset:0 atIndex:4];
        [enc setBytes:&p length:sizeof(p) atIndex:5];
    });
    if (ok) copyBackLocked(cB, C, cBytes);
    releaseLocked(aB); releaseLocked(wB); releaseLocked(sB); releaseLocked(cB);
    if (biasB) releaseLocked(biasB);
    return ok ? 1 : 0;
}

int kx_metal_matmul_w8_f32(uint32_t M, uint32_t K, uint32_t N,
                           const float* A, const int8_t* W, const float* scale,
                           const float* bias, float* C, int act) {
    return quantHost(M, K, N, A, W, scale, bias, C, act, false);
}

int kx_metal_matmul_w4_f32(uint32_t M, uint32_t K, uint32_t N,
                           const float* A, const uint8_t* W, const float* scale,
                           const float* bias, float* C, int act) {
    return quantHost(M, K, N, A, W, scale, bias, C, act, true);
}

static int binaryHost(const char* name, uint32_t n, const float* a, const float* b, float* o) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked()) return 0;
    if (!n) { fail("kx_metal: elementwise zero length"); return 0; }
    if (!needPtr(a, "a") || !needPtr(b, "b") || !needPtr(o, "o")) return 0;
    size_t bytes;
    if (!checkedBytes(n, 4, bytes, "elementwise")) return 0;
    id<MTLBuffer> aB = uploadLocked(a, bytes);
    id<MTLBuffer> bB = uploadLocked(b, bytes);
    id<MTLBuffer> oB = acquireLocked(bytes);
    if (!aB || !bB || !oB) return 0;
    VecParams p{n};
    std::string nm(name);
    bool ok = runLocked(nm, MTLSizeMake((n + 255) / 256, 1, 1), MTLSizeMake(256, 1, 1),
                        ^(id<MTLComputeCommandEncoder> enc) {
        [enc setBuffer:aB offset:0 atIndex:0];
        [enc setBuffer:bB offset:0 atIndex:1];
        [enc setBuffer:oB offset:0 atIndex:2];
        [enc setBytes:&p length:sizeof(p) atIndex:3];
    });
    if (ok) copyBackLocked(oB, o, bytes);
    releaseLocked(aB); releaseLocked(bB); releaseLocked(oB);
    return ok ? 1 : 0;
}

int kx_metal_add_f32(uint32_t n, const float* a, const float* b, float* o) { return binaryHost("kx_add_f32", n, a, b, o); }
int kx_metal_sub_f32(uint32_t n, const float* a, const float* b, float* o) { return binaryHost("kx_sub_f32", n, a, b, o); }
int kx_metal_mul_f32(uint32_t n, const float* a, const float* b, float* o) { return binaryHost("kx_mul_f32", n, a, b, o); }
int kx_metal_div_f32(uint32_t n, const float* a, const float* b, float* o) { return binaryHost("kx_div_f32", n, a, b, o); }

int kx_metal_act_f32(uint32_t n, const float* a, float* o, int act) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked() || !validAct(act)) return 0;
    if (!n) { fail("kx_metal: act zero length"); return 0; }
    if (!needPtr(a, "a") || !needPtr(o, "o")) return 0;
    size_t bytes;
    if (!checkedBytes(n, 4, bytes, "act")) return 0;
    id<MTLBuffer> aB = uploadLocked(a, bytes);
    id<MTLBuffer> oB = acquireLocked(bytes);
    if (!aB || !oB) return 0;
    ActParams p{n, act, 0, 0};
    bool ok = runLocked("kx_act_f32", MTLSizeMake((n + 255) / 256, 1, 1), MTLSizeMake(256, 1, 1),
                        ^(id<MTLComputeCommandEncoder> enc) {
        [enc setBuffer:aB offset:0 atIndex:0];
        [enc setBuffer:oB offset:0 atIndex:1];
        [enc setBytes:&p length:sizeof(p) atIndex:2];
    });
    if (ok) copyBackLocked(oB, o, bytes);
    releaseLocked(aB); releaseLocked(oB);
    return ok ? 1 : 0;
}

int kx_metal_add_bias_act_f32(uint32_t M, uint32_t N, const float* x,
                              const float* bias, float* o, int act) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked() || !validAct(act)) return 0;
    if (!M || !N) { fail("kx_metal: bias_act zero dimension"); return 0; }
    if (!needPtr(x, "x") || !needPtr(bias, "bias") || !needPtr(o, "o")) return 0;
    size_t bytes;
    if (!checkedBytes((uint64_t)M * N, 4, bytes, "bias_act")) return 0;
    id<MTLBuffer> xB = uploadLocked(x, bytes);
    id<MTLBuffer> bB = uploadLocked(bias, (size_t)N * sizeof(float));
    id<MTLBuffer> oB = acquireLocked(bytes);
    if (!xB || !bB || !oB) return 0;
    BiasActParams p{M, N, act, 0};
    bool ok = runLocked("kx_add_bias_act_f32", MTLSizeMake((N + 15) / 16, (M + 15) / 16, 1),
                        MTLSizeMake(16, 16, 1), ^(id<MTLComputeCommandEncoder> enc) {
        [enc setBuffer:xB offset:0 atIndex:0];
        [enc setBuffer:bB offset:0 atIndex:1];
        [enc setBuffer:oB offset:0 atIndex:2];
        [enc setBytes:&p length:sizeof(p) atIndex:3];
    });
    if (ok) copyBackLocked(oB, o, bytes);
    releaseLocked(xB); releaseLocked(bB); releaseLocked(oB);
    return ok ? 1 : 0;
}

int kx_metal_sum_f32(uint32_t n, const float* a, float* out) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked()) return 0;
    if (!n) { fail("kx_metal: sum zero length"); return 0; }
    if (!needPtr(a, "a") || !needPtr(out, "out")) return 0;
    size_t bytes;
    if (!checkedBytes(n, 4, bytes, "sum")) return 0;
    const uint32_t stride = 16384;
    uint32_t nGroups = (n + stride - 1) / stride;
    id<MTLBuffer> aB = uploadLocked(a, bytes);
    id<MTLBuffer> pB = acquireLocked((size_t)nGroups * sizeof(float));
    id<MTLBuffer> oB = acquireLocked(sizeof(float));
    if (!aB || !pB || !oB) return 0;
    SumParams p1{n, nGroups, stride, 0};
    bool ok = runLocked("kx_sum_partial_f32", MTLSizeMake(nGroups, 1, 1), MTLSizeMake(256, 1, 1),
                        ^(id<MTLComputeCommandEncoder> enc) {
        [enc setBuffer:aB offset:0 atIndex:0];
        [enc setBuffer:pB offset:0 atIndex:1];
        [enc setBytes:&p1 length:sizeof(p1) atIndex:2];
    });
    if (ok) {
        SumParams p2 = p1;
        ok = runLocked("kx_sum_final_f32", MTLSizeMake(1, 1, 1), MTLSizeMake(32, 1, 1),
                       ^(id<MTLComputeCommandEncoder> enc) {
            [enc setBuffer:pB offset:0 atIndex:0];
            [enc setBuffer:oB offset:0 atIndex:1];
            [enc setBytes:&p2 length:sizeof(p2) atIndex:2];
        });
    }
    if (ok) copyBackLocked(oB, out, sizeof(float));
    releaseLocked(aB); releaseLocked(pB); releaseLocked(oB);
    return ok ? 1 : 0;
}

static int rowOpHost(const char* name, uint32_t M, uint32_t N, const float* x,
                     const float* second, const float* third, float scale, float eps,
                     uint32_t hasSecond, float* out, bool isLayerNorm) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked()) return 0;
    if (!M || !N) { fail("kx_metal: row op zero dimension"); return 0; }
    if (!needPtr(x, "x") || !needPtr(out, "out")) return 0;
    size_t bytes;
    if (!checkedBytes((uint64_t)M * N, 4, bytes, "row op")) return 0;
    id<MTLBuffer> xB = uploadLocked(x, bytes);
    id<MTLBuffer> oB = acquireLocked(bytes);
    id<MTLBuffer> sB = nil, tB = nil;
    std::string nm(name);
    bool isSoftmax = !isLayerNorm && nm == "kx_softmax_rows_f32";
    if (isLayerNorm) {
        if (second || third) {
            std::vector<float> g(N, 1.0f), b(N, 0.0f);
            if (second) memcpy(g.data(), second, (size_t)N * sizeof(float));
            if (third) memcpy(b.data(), third, (size_t)N * sizeof(float));
            sB = uploadLocked(g.data(), (size_t)N * sizeof(float));
            tB = uploadLocked(b.data(), (size_t)N * sizeof(float));
        }
    } else if (second) {
        sB = uploadLocked(second, (size_t)N * sizeof(float));
    }
    if (!xB || !oB || (hasSecond && !isSoftmax && sB == nil)) return 0;
    RowParams p{N, scale, eps, hasSecond, 0};
    bool ok = runLocked(nm, MTLSizeMake(M, 1, 1), MTLSizeMake(32, 1, 1),
                        ^(id<MTLComputeCommandEncoder> enc) {
        [enc setBuffer:xB offset:0 atIndex:0];
        if (isLayerNorm) {
            [enc setBuffer:(sB ?: CX().dummy) offset:0 atIndex:1];
            [enc setBuffer:(tB ?: CX().dummy) offset:0 atIndex:2];
            [enc setBuffer:oB offset:0 atIndex:3];
            [enc setBytes:&p length:sizeof(p) atIndex:4];
        } else if (isSoftmax) {
            [enc setBuffer:oB offset:0 atIndex:1];
            [enc setBytes:&p length:sizeof(p) atIndex:2];
        } else {
            [enc setBuffer:(sB ?: CX().dummy) offset:0 atIndex:1];
            [enc setBuffer:oB offset:0 atIndex:2];
            [enc setBytes:&p length:sizeof(p) atIndex:3];
        }
    });
    if (ok) copyBackLocked(oB, out, bytes);
    releaseLocked(xB); releaseLocked(oB);
    if (sB) releaseLocked(sB);
    if (tB) releaseLocked(tB);
    return ok ? 1 : 0;
}

int kx_metal_softmax_rows_f32(uint32_t M, uint32_t N, const float* x, float* out, float scale) {
    return rowOpHost("kx_softmax_rows_f32", M, N, x, nullptr, nullptr, scale, 0.0f, 0, out, false);
}

int kx_metal_layernorm_f32(uint32_t M, uint32_t N, const float* x,
                           const float* gain, const float* bias, float eps, float* out) {
    uint32_t has = (gain || bias) ? 1 : 0;
    return rowOpHost("kx_layernorm_f32", M, N, x, gain, bias, 1.0f, eps, has, out, true);
}

int kx_metal_rmsnorm_f32(uint32_t M, uint32_t N, const float* x,
                         const float* gain, float eps, float* out) {
    return rowOpHost("kx_rmsnorm_f32", M, N, x, gain, nullptr, 1.0f, eps, gain ? 1 : 0, out, false);
}

int kx_metal_embedding_f32(uint32_t num, uint32_t dim, uint32_t tableRows,
                           const float* table, const int32_t* idx, float* out) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked()) return 0;
    if (!num || !dim || !tableRows) { fail("kx_metal: embedding zero dimension"); return 0; }
    if (!needPtr(table, "table") || !needPtr(idx, "idx") || !needPtr(out, "out")) return 0;
    for (uint32_t i = 0; i < num; i++) {
        if (idx[i] < 0 || idx[i] >= (int32_t)tableRows) { fail("kx_metal: embedding index out of range"); return 0; }
    }
    size_t tableBytes, outBytes;
    if (!checkedBytes((uint64_t)tableRows * dim, 4, tableBytes, "table") ||
        !checkedBytes((uint64_t)num * dim, 4, outBytes, "embedding out")) return 0;
    id<MTLBuffer> tB = uploadLocked(table, tableBytes);
    std::vector<uint32_t> uidx(num);
    for (uint32_t i = 0; i < num; i++) uidx[i] = (uint32_t)idx[i];
    id<MTLBuffer> iB = uploadLocked(uidx.data(), (size_t)num * sizeof(uint32_t));
    id<MTLBuffer> oB = acquireLocked(outBytes);
    if (!tB || !iB || !oB) return 0;
    EmbParams p{num, dim, 0, 0};
    bool ok = runLocked("kx_embedding_f32", MTLSizeMake((dim + 15) / 16, (num + 15) / 16, 1),
                        MTLSizeMake(16, 16, 1), ^(id<MTLComputeCommandEncoder> enc) {
        [enc setBuffer:tB offset:0 atIndex:0];
        [enc setBuffer:iB offset:0 atIndex:1];
        [enc setBuffer:oB offset:0 atIndex:2];
        [enc setBytes:&p length:sizeof(p) atIndex:3];
    });
    if (ok) copyBackLocked(oB, out, outBytes);
    releaseLocked(tB); releaseLocked(iB); releaseLocked(oB);
    return ok ? 1 : 0;
}


// ---- Batch 2 public API -------------------------------------------------------

int kx_metal_matmul_buf_ex(uint32_t M, uint32_t K, uint32_t N,
                           uint64_t A, uint64_t B, const float* bias, uint64_t C,
                           int transB, int act, int kernelVer) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked() || !validAct(act) || !M || !K || !N) { fail("kx_metal: matmul_buf_ex bad dims/act"); return 0; }
    if (kernelVer < 0 || kernelVer > 3) { fail("kx_metal: matmul_buf_ex bad kernelVer"); return 0; }
    id<MTLBuffer> aB = resolveHandle(A), bB = resolveHandle(B), cB = resolveHandle(C);
    if (!aB || !bB || !cB) { fail("kx_metal: matmul_buf_ex bad handle"); return 0; }
    id<MTLBuffer> biasB = nil;
    if (bias) {
        biasB = uploadLocked(bias, (size_t)N * sizeof(float));
        if (!biasB) return 0;
    }
    bool ok = gemmLocked(M, K, N, aB, bB, biasB, cB, transB, act, kernelVer);
    if (biasB) releaseLocked(biasB);
    return ok ? 1 : 0;
}

int kx_metal_matmul_f16(uint32_t M, uint32_t K, uint32_t N,
                        const uint16_t* A, const uint16_t* B, float* C, int transB) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked()) return 0;
    if (!M || !K || !N) { fail("kx_metal: f16 matmul zero dimension"); return 0; }
    if (!needPtr(A, "A") || !needPtr(B, "B") || !needPtr(C, "C")) return 0;
    size_t aBytes, bBytes, cBytes;
    bool t = transB != 0;
    if (!checkedBytes((uint64_t)M * K, 2, aBytes, "A") ||
        !checkedBytes(t ? (uint64_t)N * K : (uint64_t)K * N, 2, bBytes, "B") ||
        !checkedBytes((uint64_t)M * N, 4, cBytes, "C")) return 0;
    id<MTLBuffer> aB = uploadLocked(A, aBytes);
    id<MTLBuffer> bB = uploadLocked(B, bBytes);
    id<MTLBuffer> cB = acquireLocked(cBytes);
    if (!aB || !bB || !cB) return 0;
    GemmParams prm{M, K, N, KX_ACT_NONE, 0};
    // v4 simdgroup-mma path first (fastest on Apple Silicon, edge-safe via
    // scratch-store tiles); tiled kernels remain the fallback.
    auto encodeF16 = ^(id<MTLComputeCommandEncoder> enc) {
        [enc setBuffer:aB offset:0 atIndex:0];
        [enc setBuffer:bB offset:0 atIndex:1];
        [enc setBuffer:CX().dummy offset:0 atIndex:2];
        [enc setBuffer:cB offset:0 atIndex:3];
        [enc setBytes:&prm length:sizeof(prm) atIndex:4];
    };
    bool ok = runLocked(t ? "kx_matmul_sg16_transb_f32" : "kx_matmul_sg16_f32",
                        MTLSizeMake((N + 63) / 64, (M + 63) / 64, 1), MTLSizeMake(128, 1, 1), encodeF16);
    if (!ok)
        ok = runLocked(t ? "kx_matmul_tiled_f16in_transb_f32out" : "kx_matmul_tiled_f16in_f32out",
                       grid64(M, N), MTLSizeMake(16, 16, 1), encodeF16);
    if (ok) copyBackLocked(cB, C, cBytes);
    releaseLocked(aB); releaseLocked(bB); releaseLocked(cB);
    return ok ? 1 : 0;
}

int kx_metal_attention_f32(uint32_t BH, uint32_t S, uint32_t D,
                           const float* Q, const float* K, const float* V,
                           float* O, float scale, int causal) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked()) return 0;
    if (!BH || !S || !D) { fail("kx_metal: attention zero dimension"); return 0; }
    if (D > 128) { fail("kx_metal: attention D>128 not supported in Batch 2 kernel"); return 0; }
    if (!needPtr(Q, "Q") || !needPtr(K, "K") || !needPtr(V, "V") || !needPtr(O, "O")) return 0;
    size_t bytes;
    if (!checkedBytes((uint64_t)BH * S * D, 4, bytes, "attention tensor")) return 0;
    id<MTLBuffer> qB = uploadLocked(Q, bytes);
    id<MTLBuffer> kB = uploadLocked(K, bytes);
    id<MTLBuffer> vB = uploadLocked(V, bytes);
    id<MTLBuffer> oB = acquireLocked(bytes);
    if (!qB || !kB || !vB || !oB) return 0;
    float sc = scale > 0 ? scale : (float)(1.0 / sqrt((double)D));
    AttnParams prm{S, D, sc, causal ? 1u : 0u, 0, 0, 0};
    bool ok = runLocked("kx_attention_f32", MTLSizeMake(S, BH, 1), MTLSizeMake(32, 1, 1),
                        ^(id<MTLComputeCommandEncoder> enc) {
        [enc setBuffer:qB offset:0 atIndex:0];
        [enc setBuffer:kB offset:0 atIndex:1];
        [enc setBuffer:vB offset:0 atIndex:2];
        [enc setBuffer:oB offset:0 atIndex:3];
        [enc setBytes:&prm length:sizeof(prm) atIndex:4];
    });
    if (ok) copyBackLocked(oB, O, bytes);
    releaseLocked(qB); releaseLocked(kB); releaseLocked(vB); releaseLocked(oB);
    return ok ? 1 : 0;
}

int kx_metal_sdpa2d_f32(uint32_t Tq, uint32_t Tk, uint32_t Dq, uint32_t Dk, uint32_t hd,
                          const float* Q, const float* K, const float* V,
                          const float* Mask, float* O) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked()) return 0;
    if (!Tq || !Tk || !Dq || !Dk || !hd) { fail("kx_metal: sdpa2d zero dimension"); return 0; }
    if (hd > 128) { fail("kx_metal: sdpa2d head_dim>128 not supported"); return 0; }
    if (Dq % hd != 0 || Dk % hd != 0) { fail("kx_metal: sdpa2d head_dim must divide Dq/Dk"); return 0; }
    uint32_t Hq = Dq / hd, Hk = Dk / hd;
    if (Hq % Hk != 0) { fail("kx_metal: sdpa2d kv heads must divide q heads"); return 0; }
    if (!needPtr(Q, "Q") || !needPtr(K, "K") || !needPtr(V, "V") || !needPtr(O, "O")) return 0;
    size_t bQ, bK, bM;
    if (!checkedBytes((uint64_t)Tq * Dq, 4, bQ, "sdpa2d Q") ||
        !checkedBytes((uint64_t)Tk * Dk, 4, bK, "sdpa2d K") ||
        (Mask && !checkedBytes((uint64_t)Tq * Tk, 4, bM, "sdpa2d mask"))) return 0;
    id<MTLBuffer> qB = uploadLocked(Q, bQ);
    id<MTLBuffer> kB = uploadLocked(K, bK);
    id<MTLBuffer> vB = uploadLocked(V, bK);
    id<MTLBuffer> mB = Mask ? uploadLocked(Mask, bM) : CX().dummy;
    id<MTLBuffer> oB = acquireLocked(bQ);
    if (!qB || !kB || !vB || !oB || (Mask && !mB)) return 0;
    Sdpa2dParams prm{Tq, Tk, Dq, Dk, hd, Hq / Hk, (float)(1.0 / sqrt((double)hd)), Mask ? 1u : 0u};
    bool ok = runLocked("kx_sdpa2d_f32", MTLSizeMake(Tq, Hq, 1), MTLSizeMake(32, 1, 1),
                        ^(id<MTLComputeCommandEncoder> enc) {
        [enc setBuffer:qB offset:0 atIndex:0];
        [enc setBuffer:kB offset:0 atIndex:1];
        [enc setBuffer:vB offset:0 atIndex:2];
        [enc setBuffer:mB offset:0 atIndex:3];
        [enc setBuffer:oB offset:0 atIndex:4];
        [enc setBytes:&prm length:sizeof(prm) atIndex:5];
    });
    if (ok) copyBackLocked(oB, O, bQ);
    releaseLocked(qB); releaseLocked(kB); releaseLocked(vB);
    if (Mask) releaseLocked(mB);
    releaseLocked(oB);
    return ok ? 1 : 0;
}

int kx_metal_conv2d_f32(uint32_t N, uint32_t Cin, uint32_t H, uint32_t W,
                        uint32_t Cout, uint32_t KH, uint32_t KW,
                        uint32_t stride, uint32_t pad,
                        const float* X, const float* Wt, const float* bias,
                        float* O, int act) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked() || !validAct(act)) return 0;
    if (!N || !Cin || !H || !W || !Cout || !KH || !KW || !stride) { fail("kx_metal: conv2d zero dimension"); return 0; }
    if (!needPtr(X, "X") || !needPtr(Wt, "Wt") || !needPtr(O, "O")) return 0;
    int64_t hh = (int64_t)H + 2 * (int64_t)pad - (int64_t)KH;
    int64_t ww = (int64_t)W + 2 * (int64_t)pad - (int64_t)KW;
    if (hh < 0 || ww < 0) { fail("kx_metal: conv2d kernel larger than padded input"); return 0; }
    uint32_t Ho = (uint32_t)(hh / stride + 1), Wo = (uint32_t)(ww / stride + 1);
    size_t xBytes, wBytes, oBytes;
    if (!checkedBytes((uint64_t)N * Cin * H * W, 4, xBytes, "conv X") ||
        !checkedBytes((uint64_t)Cout * Cin * KH * KW, 4, wBytes, "conv Wt") ||
        !checkedBytes((uint64_t)N * Cout * Ho * Wo, 4, oBytes, "conv O")) return 0;
    id<MTLBuffer> xB = uploadLocked(X, xBytes);
    id<MTLBuffer> wB = uploadLocked(Wt, wBytes);
    id<MTLBuffer> bB = nil;
    if (bias) bB = uploadLocked(bias, (size_t)Cout * sizeof(float));
    id<MTLBuffer> oB = acquireLocked(oBytes);
    if (!xB || !wB || !oB || (bias && !bB)) return 0;
    ConvParams prm{N, Cin, H, W, Cout, KH, KW, Ho, Wo, stride, pad, (uint32_t)act, bias ? 1u : 0u};
    bool ok = runLocked("kx_conv2d_f32",
                        MTLSizeMake((Wo + 15) / 16, (Ho + 15) / 16, N * Cout),
                        MTLSizeMake(16, 16, 1), ^(id<MTLComputeCommandEncoder> enc) {
        [enc setBuffer:xB offset:0 atIndex:0];
        [enc setBuffer:wB offset:0 atIndex:1];
        [enc setBuffer:(bB ?: CX().dummy) offset:0 atIndex:2];
        [enc setBuffer:oB offset:0 atIndex:3];
        [enc setBytes:&prm length:sizeof(prm) atIndex:4];
    });
    if (ok) copyBackLocked(oB, O, oBytes);
    releaseLocked(xB); releaseLocked(wB); releaseLocked(oB);
    if (bB) releaseLocked(bB);
    return ok ? 1 : 0;
}

// ---- command-buffer batching ----------------------------------------------------

uint64_t kx_batch_new(void) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked()) return 0;
    @autoreleasepool {
        Ctx::Batch b;
        b.cb = [[CX().queue commandBuffer] retain]; // autorelease pool must not kill it before commit
        if (!b.cb) { fail("kx_metal: batch command buffer failed"); return 0; }
        uint64_t bid = CX().nextBatch++;
        CX().batches[bid] = b;
        return bid;
    }
}

int kx_batch_matmul(uint64_t batch, uint32_t M, uint32_t K, uint32_t N,
                    const float* A, const float* B, const float* bias,
                    float* C, int transB, int act) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked() || !validAct(act)) return 0;
    auto it = CX().batches.find(batch);
    if (it == CX().batches.end()) { fail("kx_metal: batch_matmul bad batch handle"); return 0; }
    if (!M || !K || !N) { fail("kx_metal: batch matmul zero dimension"); return 0; }
    if (!needPtr(A, "A") || !needPtr(B, "B") || !needPtr(C, "C")) return 0;
    size_t aBytes, bBytes, cBytes;
    bool t = transB != 0;
    if (!checkedBytes((uint64_t)M * K, 4, aBytes, "A") ||
        !checkedBytes(t ? (uint64_t)N * K : (uint64_t)K * N, 4, bBytes, "B") ||
        !checkedBytes((uint64_t)M * N, 4, cBytes, "C")) return 0;
    Ctx::Batch& b = it->second;
    id<MTLBuffer> aB = uploadLocked(A, aBytes);
    id<MTLBuffer> bB = uploadLocked(B, bBytes);
    id<MTLBuffer> cB = acquireLocked(cBytes);
    id<MTLBuffer> biasB = nil;
    if (bias) biasB = uploadLocked(bias, (size_t)N * sizeof(float));
    if (!aB || !bB || !cB || (bias && !biasB)) return 0;
    bool ok = gemmLocked(M, K, N, aB, bB, biasB, cB, t, act, 0, b.cb);
    if (!ok) return 0;
    b.retained.push_back(aB);
    b.retained.push_back(bB);
    b.retained.push_back(cB);
    if (biasB) b.retained.push_back(biasB);
    b.copybacks.push_back({C, cB, cBytes});
    return 1;
}

int kx_batch_act(uint64_t batch, uint32_t n, const float* a, float* o, int act) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked() || !validAct(act)) return 0;
    auto it = CX().batches.find(batch);
    if (it == CX().batches.end()) { fail("kx_metal: batch_act bad batch handle"); return 0; }
    if (!n) { fail("kx_metal: batch_act zero length"); return 0; }
    if (!needPtr(a, "a") || !needPtr(o, "o")) return 0;
    size_t bytes;
    if (!checkedBytes(n, 4, bytes, "batch_act")) return 0;
    Ctx::Batch& b = it->second;
    id<MTLBuffer> aB = uploadLocked(a, bytes);
    id<MTLBuffer> oB = acquireLocked(bytes);
    if (!aB || !oB) return 0;
    ActParams prm{n, act, 0, 0};
    bool ok = runLocked("kx_act_f32", MTLSizeMake((n + 255) / 256, 1, 1), MTLSizeMake(256, 1, 1),
                        ^(id<MTLComputeCommandEncoder> enc) {
        [enc setBuffer:aB offset:0 atIndex:0];
        [enc setBuffer:oB offset:0 atIndex:1];
        [enc setBytes:&prm length:sizeof(prm) atIndex:2];
    }, b.cb);
    if (!ok) return 0;
    b.retained.push_back(aB);
    b.retained.push_back(oB);
    b.copybacks.push_back({o, oB, bytes});
    return 1;
}

static int batchFinish(uint64_t batch, bool copyBack) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    auto it = CX().batches.find(batch);
    if (it == CX().batches.end()) { fail("kx_metal: batch commit bad handle"); return 0; }
    Ctx::Batch b = it->second;
    CX().batches.erase(it);
    @autoreleasepool {
        [b.cb commit];
        [b.cb waitUntilCompleted];
        if (b.cb.status == MTLCommandBufferStatusError) {
            fail(std::string("kx_metal: batch command buffer error: ") +
                 (b.cb.error ? [[b.cb.error localizedDescription] UTF8String] : "?"));
            [b.cb release];
            for (id<MTLBuffer> buf : b.retained) releaseLocked(buf);
            return 0;
        }
        double gs = b.cb.GPUStartTime, ge = b.cb.GPUEndTime;
        if (ge > gs && gs > 0) CX().lastGpuMs = (ge - gs) * 1000.0;
    }
    [b.cb release];
    if (copyBack) {
        for (auto& cbk : b.copybacks) memcpy(cbk.dst, [cbk.src contents], cbk.bytes);
    }
    for (id<MTLBuffer> buf : b.retained) releaseLocked(buf);
    return 1;
}

int kx_batch_commit(uint64_t batch) { return batchFinish(batch, true); }
void kx_batch_cancel(uint64_t batch) { batchFinish(batch, false); }

// ---- Batch 12 session batching ------------------------------------------
// kx_metal_batch_begin() routes subsequent host-pointer ops onto one
// retained command buffer: one commit+wait total instead of one per
// op. Buffers are freshly allocated and held (never pool-reused
// mid-session) and result copybacks defer to kx_metal_batch_end, so
// results are NOT readable until end returns 1. Correct uses are
// runs of independent ops (or GPU-chained multi-dispatch ops); ops
// that read host memory between dispatches must end the session
// first. Do not mix with kx_batch_* handles or kx_buf_host_ptr reads.
int kx_metal_batch_begin(void) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked()) return 0;
    Ctx& c = CX();
    if (c.sessionCb) { fail("kx_metal: batch session already active"); return 0; }
    c.sessionCb = [[c.queue commandBuffer] retain];
    if (!c.sessionCb) { fail("kx_metal: session command buffer failed"); return 0; }
    c.sessionHeld.clear();
    c.sessionCopies.clear();
    return 1;
}

int kx_metal_batch_end(void) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    Ctx& c = CX();
    if (!c.sessionCb) { fail("kx_metal: no active batch session"); return 0; }
    id<MTLCommandBuffer> cb = c.sessionCb;
    c.sessionCb = nil;
    std::vector<id<MTLBuffer>> held = c.sessionHeld;
    std::vector<Ctx::SessionCopy> copies = c.sessionCopies;
    c.sessionHeld.clear();
    c.sessionCopies.clear();
    @autoreleasepool {
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status == MTLCommandBufferStatusError) {
            fail(std::string("kx_metal: session command buffer error: ") +
                 (cb.error ? [[cb.error localizedDescription] UTF8String] : "?"));
            [cb release];
            for (id<MTLBuffer> buf : held) releaseLocked(buf);
            return 0;
        }
        double gs = cb.GPUStartTime, ge = cb.GPUEndTime;
        if (ge > gs && gs > 0) c.lastGpuMs = (ge - gs) * 1000.0;
    }
    [cb release];
    for (auto& cp : copies) memcpy(cp.dst, [cp.src contents], cp.bytes);
    for (id<MTLBuffer> buf : held) releaseLocked(buf);
    return 1;
}


// ---- Batch 4 public API -------------------------------------------------------

int kx_metal_matmul_op_f32(uint32_t M, uint32_t K, uint32_t N,
                           const float* A, const float* B, float* C,
                           int transA, int transB) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked()) return 0;
    if (!M || !K || !N) { fail("kx_metal: matmul_op zero dimension"); return 0; }
    if (!needPtr(A, "A") || !needPtr(B, "B") || !needPtr(C, "C")) return 0;
    size_t aBytes, bBytes, cBytes;
    if (!checkedBytes((uint64_t)M * K, 4, aBytes, "A") ||
        !checkedBytes((uint64_t)K * N, 4, bBytes, "B") ||
        !checkedBytes((uint64_t)M * N, 4, cBytes, "C")) return 0;
    id<MTLBuffer> aB = uploadLocked(A, aBytes);
    id<MTLBuffer> bB = uploadLocked(B, bBytes);
    id<MTLBuffer> cB = acquireLocked(cBytes);
    if (!aB || !bB || !cB) return 0;
    GemmParams prm{M, K, N, KX_ACT_NONE, 0};
    const char* name = transA ? (transB ? "kx_matmul_op_tt_f32" : "kx_matmul_op_tn_f32")
                              : (transB ? "kx_matmul_op_nt_f32" : "kx_matmul_op_nn_f32");
    bool ok = runLocked(name, grid64(M, N), MTLSizeMake(16, 16, 1), ^(id<MTLComputeCommandEncoder> enc) {
        [enc setBuffer:aB offset:0 atIndex:0];
        [enc setBuffer:bB offset:0 atIndex:1];
        [enc setBuffer:CX().dummy offset:0 atIndex:2];
        [enc setBuffer:cB offset:0 atIndex:3];
        [enc setBytes:&prm length:sizeof(prm) atIndex:4];
    });
    if (ok) copyBackLocked(cB, C, cBytes);
    releaseLocked(aB); releaseLocked(bB); releaseLocked(cB);
    return ok ? 1 : 0;
}

int kx_metal_unary_bwd_f32(uint32_t n, const float* grad, const float* x,
                           float* out, int mode) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked()) return 0;
    if (mode < 0 || mode > 5) { fail("kx_metal: unary_bwd bad mode"); return 0; }
    if (!n) { fail("kx_metal: unary_bwd zero length"); return 0; }
    if (!needPtr(grad, "grad") || !needPtr(out, "out")) return 0;
    if (mode != KX_BWD_NEG && !needPtr(x, "x")) return 0;
    size_t bytes;
    if (!checkedBytes(n, 4, bytes, "unary_bwd")) return 0;
    id<MTLBuffer> gB = uploadLocked(grad, bytes);
    id<MTLBuffer> xB = nil;
    if (mode != KX_BWD_NEG) xB = uploadLocked(x, bytes);
    id<MTLBuffer> oB = acquireLocked(bytes);
    if (!gB || !oB || (mode != KX_BWD_NEG && !xB)) return 0;
    UnaryBwdParams prm{n, mode, 0, 0, 0.0f};
    bool ok = runLocked("kx_unary_bwd_f32", MTLSizeMake((n + 255) / 256, 1, 1), MTLSizeMake(256, 1, 1),
                        ^(id<MTLComputeCommandEncoder> enc) {
        [enc setBuffer:gB offset:0 atIndex:0];
        [enc setBuffer:(xB ?: CX().dummy) offset:0 atIndex:1];
        [enc setBuffer:oB offset:0 atIndex:2];
        [enc setBytes:&prm length:sizeof(prm) atIndex:3];
    });
    if (ok) copyBackLocked(oB, out, bytes);
    releaseLocked(gB); releaseLocked(oB);
    if (xB) releaseLocked(xB);
    return ok ? 1 : 0;
}


int kx_metal_unary_bwd_ex(uint32_t n, const float* grad, const float* x,
                          float* out, int mode, float aux) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked()) return 0;
    if (mode < 0 || mode > 9) { fail("kx_metal: unary_bwd_ex bad mode"); return 0; }
    if (!n) { fail("kx_metal: unary_bwd_ex zero length"); return 0; }
    if (!needPtr(grad, "grad") || !needPtr(out, "out")) return 0;
    if (mode != KX_BWD_NEG && !needPtr(x, "x")) return 0;
    size_t bytes;
    if (!checkedBytes(n, 4, bytes, "unary_bwd_ex")) return 0;
    id<MTLBuffer> gB = uploadLocked(grad, bytes);
    id<MTLBuffer> xB = nil;
    if (mode != KX_BWD_NEG) xB = uploadLocked(x, bytes);
    id<MTLBuffer> oB = acquireLocked(bytes);
    if (!gB || !oB || (mode != KX_BWD_NEG && !xB)) return 0;
    UnaryBwdParams prm{n, mode, 0, 0, aux};
    bool ok = runLocked("kx_unary_bwd_f32", MTLSizeMake((n + 255) / 256, 1, 1), MTLSizeMake(256, 1, 1),
                        ^(id<MTLComputeCommandEncoder> enc) {
        [enc setBuffer:gB offset:0 atIndex:0];
        [enc setBuffer:(xB ?: CX().dummy) offset:0 atIndex:1];
        [enc setBuffer:oB offset:0 atIndex:2];
        [enc setBytes:&prm length:sizeof(prm) atIndex:3];
    });
    if (ok) copyBackLocked(oB, out, bytes);
    releaseLocked(gB); releaseLocked(oB);
    if (xB) releaseLocked(xB);
    return ok ? 1 : 0;
}

int kx_metal_colsum_f32(uint32_t M, uint32_t N, const float* in, float* out) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked()) return 0;
    if (!M || !N) { fail("kx_metal: colsum zero dimension"); return 0; }
    if (!needPtr(in, "in") || !needPtr(out, "out")) return 0;
    size_t inBytes, outBytes;
    if (!checkedBytes((uint64_t)M * N, 4, inBytes, "colsum in") ||
        !checkedBytes(N, 4, outBytes, "colsum out")) return 0;
    id<MTLBuffer> iB = uploadLocked(in, inBytes);
    id<MTLBuffer> oB = acquireLocked(outBytes);
    if (!iB || !oB) return 0;
    ColSumParams prm{M, N, 0, 0};
    bool ok = runLocked("kx_colsum_f32", MTLSizeMake(N, 1, 1), MTLSizeMake(32, 1, 1),
                        ^(id<MTLComputeCommandEncoder> enc) {
        [enc setBuffer:iB offset:0 atIndex:0];
        [enc setBuffer:oB offset:0 atIndex:1];
        [enc setBytes:&prm length:sizeof(prm) atIndex:2];
    });
    if (ok) copyBackLocked(oB, out, outBytes);
    releaseLocked(iB); releaseLocked(oB);
    return ok ? 1 : 0;
}


int kx_metal_matmul_ggufq_f32(uint32_t M, uint32_t K, uint32_t N,
                              const float* A, const uint8_t* W,
                              const float* bias, float* C, int act, int kind) {
    std::lock_guard<std::mutex> lock(CX().mtx);
    if (!initLocked() || !validAct(act)) return 0;
    if (!M || !K || !N) { fail("kx_metal: ggufq matmul zero dimension"); return 0; }
    if (K % 32 != 0) { fail("kx_metal: ggufq matmul K must be multiple of 32"); return 0; }
    if (kind < 0 || kind > 2) { fail("kx_metal: ggufq matmul bad kind"); return 0; }
    if (!needPtr(A, "A") || !needPtr(W, "W") || !needPtr(C, "C")) return 0;
    static const uint32_t block_bytes_tab[3] = {34, 18, 20};
    uint32_t bb = block_bytes_tab[kind];
    uint32_t blocks_per_row = K / 32;
    size_t aBytes, wBytes, cBytes;
    if (!checkedBytes((uint64_t)M * K, 4, aBytes, "A") ||
        !checkedBytes((uint64_t)N * blocks_per_row * bb, 1, wBytes, "W") ||
        !checkedBytes((uint64_t)M * N, 4, cBytes, "C")) return 0;
    id<MTLBuffer> aB = uploadLocked(A, aBytes);
    id<MTLBuffer> wB = uploadLocked(W, wBytes);
    id<MTLBuffer> cB = acquireLocked(cBytes);
    id<MTLBuffer> biasB = nil;
    if (bias) biasB = uploadLocked(bias, (size_t)N * sizeof(float));
    if (!aB || !wB || !cB || (bias && !biasB)) return 0;
    QuantParams prm{M, K, N, act, bias ? 1u : 0u, blocks_per_row, bb, 0};
    const char* name = kind == 0 ? "kx_matmul_ggufq8_f32" : kind == 1 ? "kx_matmul_ggufq4_f32" : "kx_matmul_ggufq41_f32";
    bool ok = runLocked(name, grid64(M, N), MTLSizeMake(16, 16, 1), ^(id<MTLComputeCommandEncoder> enc) {
        [enc setBuffer:aB offset:0 atIndex:0];
        [enc setBuffer:wB offset:0 atIndex:1];
        [enc setBuffer:(biasB ?: CX().dummy) offset:0 atIndex:2];
        [enc setBuffer:cB offset:0 atIndex:3];
        [enc setBytes:&prm length:sizeof(prm) atIndex:4];
    });
    if (ok) copyBackLocked(cB, C, cBytes);
    releaseLocked(aB); releaseLocked(wB); releaseLocked(cB);
    if (biasB) releaseLocked(biasB);
    return ok ? 1 : 0;
}

} // extern C
