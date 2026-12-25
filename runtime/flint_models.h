// flint_models.h - Batch 8 model-ecosystem inference entries.
//
// ViT (image classification), Whisper (encoder/decoder ASR) and a
// diffusers-shaped UNet2DCondition forward, loaded from safetensors
// via the Batch 7 tensor source. Detection is weight-name/shape
// based (HF and timm ViT naming; HF Whisper naming; diffusers UNet
// naming) with clear errors listing the first missing/inconsistent
// tensor. All weights are converted to owned f32 copies at load, so
// models are independent of the source file afterwards. Unsupported
// variants fail at load: ViT non-square patches / untrained grids
// without config, Whisper beam search and long-form segmentation
// (greedy only, single 30s-window mel input), SDXL dual-encoder
// UNets, ControlNet/inpainting-mask inputs, class conditioning and
// non-DDIM/DDPM schedulers (see flint_sched.h). Handles are opaque
// and owned by the caller; inputs are f32/f64 FlintTensors (HWC for
// ViT, [mel,T] for Whisper, [C,H,W] or [1,C,H,W] latent for UNet);
// outputs are new tensors freed with flt_destroy. Errors set
// kx_models_last_error().
#ifndef FLINT_MODELS_H
#define FLINT_MODELS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct KxVitModel KxVitModel;
typedef struct KxWhisperModel KxWhisperModel;
typedef struct KxUnetModel KxUnetModel;

const char* kx_models_last_error(void);

// ---- ViT ---------------------------------------------------------------------
KxVitModel* kx_vit_load(const char* path);
void kx_vit_free(KxVitModel* m);
// Image tensor [H,W,C] (H,W multiples of patch size). Returns logits
// [num_classes] or the CLS-token hidden state [D] (f32, owned).
void* kx_vit_classify(KxVitModel* m, void* image_hwc);
void* kx_vit_cls_embedding(KxVitModel* m, void* image_hwc);

// ---- Whisper -------------------------------------------------------------------
// Single-window log-mel only: caller supplies [num_mel_bins, T]
// already padded to the model's window (e.g. T=3000 for 30 s); no
// long-form segmentation or beam search in this entry.
KxWhisperModel* kx_whisper_load(const char* path);
void kx_whisper_free(KxWhisperModel* m);
void* kx_whisper_encode(KxWhisperModel* m, void* mel); // [T/2, d_model]
// Greedy decode. Returns f32 tensor of token ids (excluding the
// start token, including EOS when emitted), NULL on failure.
void* kx_whisper_generate_ids(KxWhisperModel* m, void* mel, int64_t max_tokens);
// Greedy decode + tokenizer.json text decode (model dir must carry
// tokenizer.json). Owned string; release with kx_str_free.
char* kx_whisper_transcribe(KxWhisperModel* m, void* mel, int64_t max_tokens);

// ---- UNet (diffusers-shaped) ------------------------------------------------------
// context is [seq, ctx_dim] or NULL when the model has no cross
// attention (NULL is an error when cross attention is present).
KxUnetModel* kx_unet_load(const char* path);
void kx_unet_free(KxUnetModel* m);
void* kx_unet_forward(KxUnetModel* m, void* latent, int64_t timestep, void* context);

#ifdef __cplusplus
}
#endif
#endif // FLINT_MODELS_H
