#!/usr/bin/env python3
# Tiny ViT / Whisper / UNet fixtures + numpy oracle forwards (float64).
# Deterministic; outputs: safetensors + config per model dir, raw
# f32 inputs (.bin), expected outputs (.txt, one value per line).
import json, math, os, struct, sys
import numpy as np
from math import erf as _erf

OUT = sys.argv[1] if len(sys.argv) > 1 else "tests/fixtures"
rng = np.random.RandomState(7)
erf_vec = np.vectorize(_erf)

def rw(*shape, scale=0.25):
    return (rng.randn(*shape) * scale).astype(np.float32)

def lnw(n):
    return (0.9 + rng.randn(n) * 0.05).astype(np.float32)

def write_safetensors(path, weights):
    header = {}
    blobs = []
    offset = 0
    for name in sorted(weights):
        arr = np.ascontiguousarray(weights[name].astype("<f4"))
        data = arr.tobytes()
        header[name] = {"dtype": "F32", "shape": list(arr.shape),
                        "data_offsets": [offset, offset + len(data)]}
        blobs.append(data)
        offset += len(data)
    header["__metadata__"] = {"format": "pt"}
    hb = json.dumps(header).encode()
    hb += b" " * ((8 - len(hb) % 8) % 8)
    with open(path, "wb") as f:
        f.write(struct.pack("<Q", len(hb)))
        f.write(hb)
        for b in blobs:
            f.write(b)

def save_expected(name, arr):
    vals = np.asarray(arr, dtype=np.float64).ravel()
    with open(os.path.join(OUT, name), "w") as f:
        for v in vals:
            f.write("%.9g\n" % float(v))
    print("gen", name)

def ln(x, g, b, eps):
    mu = x.mean(axis=-1, keepdims=True)
    var = x.var(axis=-1, keepdims=True)
    return (x - mu) / np.sqrt(var + eps) * g + b

def gelu(x):
    return 0.5 * x * (1.0 + erf_vec(x / math.sqrt(2.0)))

def silu(x):
    return x / (1.0 + np.exp(-x))

def lin(x, w, b=None):
    y = x @ np.asarray(w, dtype=np.float64).T
    if b is not None:
        y = y + np.asarray(b, dtype=np.float64)
    return y

def softmax(x):
    x = x - x.max(axis=-1, keepdims=True)
    e = np.exp(x)
    return e / e.sum(axis=-1, keepdims=True)

def sdpa(q, k, v, heads, causal=False):
    # q:[S,D] k:[S2,D] v:[S2,D]
    S, D = q.shape
    S2 = k.shape[0]
    hd = D // heads
    qh = q.reshape(S, heads, hd).transpose(1, 0, 2)
    kh = k.reshape(S2, heads, hd).transpose(1, 0, 2)
    vh = v.reshape(S2, heads, hd).transpose(1, 0, 2)
    sc = qh @ kh.transpose(0, 2, 1) / math.sqrt(hd)
    if causal:
        mask = np.triu(np.ones((S, S2), dtype=bool), k=1)
        sc = np.where(mask[None, :, :], -1e30, sc)
    w = softmax(sc)
    o = w @ vh
    return o.transpose(1, 0, 2).reshape(S, D)

def block_pre(x, p, heads, eps=1e-6, causal=False, kvsrc=None, cross=None):
    # p: dict of arrays ln1w ln1b wq bq wk bk wv bv wo bo ln2w ln2b w1 b1 w2 b2 [cq.. cross]
    D = x.shape[1]
    hd = D // heads
    h = ln(x, p["ln1w"], p["ln1b"], eps)
    src_kv = x if kvsrc is None else kvsrc
    q = lin(h, p["wq"], p.get("bq"))
    k = lin(ln(src_kv, p["ln1w"], p["ln1b"], eps) if kvsrc is not None else h, p["wk"], p.get("bk"))
    v = lin(ln(src_kv, p["ln1w"], p["ln1b"], eps) if kvsrc is not None else h, p["wv"], p.get("bv"))
    a = sdpa(q, k, v, heads, causal)
    x = x + lin(a, p["wo"], p.get("bo"))
    if cross is not None:
        h = ln(x, p["ln2w"], p["ln2b"], eps)
        q = lin(h, p["cq"], p.get("bcq"))
        k = lin(cross, p["ck"], p.get("bck"))
        v = lin(cross, p["cv"], p.get("bcv"))
        a = sdpa(q, k, v, heads, False)
        x = x + lin(a, p["co"], p.get("bco"))
        h = ln(x, p["ln3w"], p["ln3b"], eps)
    else:
        h = ln(x, p["ln2w"], p["ln2b"], eps)
    x = x + lin(gelu(lin(h, p["w1"], p.get("b1"))), p["w2"], p.get("b2"))
    return x

# ---------------- ViT tiny ----------------
def gen_vit():
    D, P, C, HID, INTER, HEADS, CLS = 8, 2, 3, 8, 16, 2, 3
    d = os.path.join(OUT, "tiny_vit")
    os.makedirs(d, exist_ok=True)
    W = {}
    W["embeddings.cls_token"] = rw(1, 1, D, scale=0.1)
    W["embeddings.position_embeddings"] = rw(1, 5, D, scale=0.1)
    W["embeddings.patch_embeddings.projection.weight"] = rw(D, C, P, P)
    W["embeddings.patch_embeddings.projection.bias"] = rw(D, scale=0.1)
    p = "encoder.layer.0"
    W[p + ".layernorm_before.weight"] = lnw(D); W[p + ".layernorm_before.bias"] = rw(D, scale=0.05)
    for nm in ("query", "key", "value"):
        W[p + ".attention.attention.%s.weight" % nm] = rw(D, D)
        W[p + ".attention.attention.%s.bias" % nm] = rw(D, scale=0.05)
    W[p + ".attention.output.dense.weight"] = rw(D, D)
    W[p + ".attention.output.dense.bias"] = rw(D, scale=0.05)
    W[p + ".layernorm_after.weight"] = lnw(D); W[p + ".layernorm_after.bias"] = rw(D, scale=0.05)
    W[p + ".output.dense.weight"] = rw(INTER, D); W[p + ".output.dense.bias"] = rw(INTER, scale=0.05)
    W[p + ".output_dense.weight"] = rw(D, INTER); W[p + ".output_dense.bias"] = rw(D, scale=0.05)
    W["layernorm.weight"] = lnw(D); W["layernorm.bias"] = rw(D, scale=0.05)
    W["classifier.weight"] = rw(CLS, D); W["classifier.bias"] = rw(CLS, scale=0.05)
    cfg = {"architectures": ["ViTForImageClassification"], "image_size": 4, "patch_size": 2,
           "hidden_size": D, "num_hidden_layers": 1, "num_attention_heads": HEADS,
           "intermediate_size": INTER, "num_labels": CLS, "layer_norm_eps": 1e-6}
    with open(os.path.join(d, "config.json"), "w") as f:
        json.dump(cfg, f)
    write_safetensors(os.path.join(d, "model.safetensors"), W)
    print("gen tiny_vit")
    img = (rng.randn(4, 4, C) * 0.5).astype(np.float32)
    img.astype("<f4").tofile(os.path.join(OUT, "vit_image.bin"))
    # oracle
    x = img.astype(np.float64)
    patches = []
    for py in range(2):
        for px in range(2):
            patches.append(x[py*2:py*2+2, px*2:px*2+2, :].reshape(-1))
    patches = np.array(patches)  # [4, C*P*P] order (kh,kw,ic)? img slice reshape is (kh,kw,C)
    # C code iterates ic,kh,kw with weight [oc,ic,kh,kw]; rebuild accordingly:
    seq = []
    for py in range(2):
        for px in range(2):
            tok = np.zeros(C * P * P)
            for ic in range(C):
                for kh in range(P):
                    for kw in range(P):
                        tok[(ic * P + kh) * P + kw] = x[py*2+kh, px*2+kw, ic]
            seq.append(tok)
    seq = np.array(seq)
    pw = W["embeddings.patch_embeddings.projection.weight"].astype(np.float64).reshape(D, -1)
    toks = seq @ pw.T + W["embeddings.patch_embeddings.projection.bias"]
    X = np.vstack([W["embeddings.cls_token"].astype(np.float64).reshape(1, D), toks])
    X = X + W["embeddings.position_embeddings"].astype(np.float64).reshape(5, D)
    bp = {"ln1w": W[p+".layernorm_before.weight"], "ln1b": W[p+".layernorm_before.bias"],
          "wq": W[p+".attention.attention.query.weight"], "bq": W[p+".attention.attention.query.bias"],
          "wk": W[p+".attention.attention.key.weight"], "bk": W[p+".attention.attention.key.bias"],
          "wv": W[p+".attention.attention.value.weight"], "bv": W[p+".attention.attention.value.bias"],
          "wo": W[p+".attention.output.dense.weight"], "bo": W[p+".attention.output.dense.bias"],
          "ln2w": W[p+".layernorm_after.weight"], "ln2b": W[p+".layernorm_after.bias"],
          "w1": W[p+".output.dense.weight"], "b1": W[p+".output.dense.bias"],
          "w2": W[p+".output_dense.weight"], "b2": W[p+".output_dense.bias"]}
    X = block_pre(X, bp, HEADS, eps=1e-6)
    X = ln(X, W["layernorm.weight"], W["layernorm.bias"], 1e-6)
    logits = lin(X[0], W["classifier.weight"], W["classifier.bias"])
    save_expected("expected_vit_logits.txt", logits)

# ---------------- Whisper tiny ----------------
def conv1d_oracle(x, w, b, stride):
    # x:[Cin,T] w:[Cout,Cin,3]
    Cin, T = x.shape
    Cout = w.shape[0]
    T2 = (T - 1) // stride + 1
    xp = np.pad(x, ((0, 0), (1, 1)))
    out = np.zeros((Cout, T2))
    for oc in range(Cout):
        for t in range(T2):
            c = t * stride
            acc = float(b[oc]) if b is not None else 0.0
            for ic in range(Cin):
                for k in range(3):
                    acc += xp[ic, c + k] * float(w[oc, ic, k])
            out[oc, t] = acc
    return gelu(out)

def gen_whisper():
    D, M, HEADS, INTER, VOC = 8, 4, 2, 16, 20
    d = os.path.join(OUT, "tiny_whisper")
    os.makedirs(d, exist_ok=True)
    W = {}
    W["model.encoder.conv1.weight"] = rw(D, M, 3)
    W["model.encoder.conv1.bias"] = rw(D, scale=0.05)
    W["model.encoder.conv2.weight"] = rw(D, D, 3)
    W["model.encoder.conv2.bias"] = rw(D, scale=0.05)
    W["model.encoder.embed_positions.weight"] = rw(8, D, scale=0.1)
    W["model.decoder.embed_tokens.weight"] = rw(VOC, D)
    W["model.decoder.embed_positions.weight"] = rw(6, D, scale=0.1)
    ep = "model.encoder.layers.0"
    dp = "model.decoder.layers.0"
    def blk(prefix, dec):
        B = {}
        B[prefix + ".self_attn_layer_norm.weight"] = lnw(D)
        B[prefix + ".self_attn_layer_norm.bias"] = rw(D, scale=0.05)
        for nm in ("q_proj", "k_proj", "v_proj", "out_proj"):
            B[prefix + ".self_attn.%s.weight" % nm] = rw(D, D)
            B[prefix + ".self_attn.%s.bias" % nm] = rw(D, scale=0.05)
        B[prefix + ".encoder_attn_layer_norm.weight"] = lnw(D)
        B[prefix + ".encoder_attn_layer_norm.bias"] = rw(D, scale=0.05)
        if dec:
            for nm in ("q_proj", "k_proj", "v_proj", "out_proj"):
                B[prefix + ".encoder_attn.%s.weight" % nm] = rw(D, D)
                B[prefix + ".encoder_attn.%s.bias" % nm] = rw(D, scale=0.05)
            B[prefix + ".final_layer_norm.weight"] = lnw(D)
            B[prefix + ".final_layer_norm.bias"] = rw(D, scale=0.05)
        B[prefix + ".mlp.fc1.weight"] = rw(INTER, D)
        B[prefix + ".mlp.fc1.bias"] = rw(INTER, scale=0.05)
        B[prefix + ".mlp.fc2.weight"] = rw(D, INTER)
        B[prefix + ".mlp.fc2.bias"] = rw(D, scale=0.05)
        return B
    W.update(blk(ep, False))
    W.update(blk(dp, True))
    W["model.encoder.layer_norm.weight"] = lnw(D)
    W["model.encoder.layer_norm.bias"] = rw(D, scale=0.05)
    W["model.decoder.layer_norm.weight"] = lnw(D)
    W["model.decoder.layer_norm.bias"] = rw(D, scale=0.05)
    cfg = {"architectures": ["WhisperForConditionalGeneration"], "d_model": D,
           "encoder_layers": 1, "decoder_layers": 1, "encoder_attention_heads": HEADS,
           "decoder_attention_heads": HEADS, "encoder_ffn_dim": INTER, "decoder_ffn_dim": INTER,
           "vocab_size": VOC, "num_mel_bins": M, "max_source_positions": 8,
           "max_target_positions": 6, "decoder_start_token_id": 19, "eos_token_id": 18,
           "layer_norm_eps": 1e-5}
    with open(os.path.join(d, "config.json"), "w") as f:
        json.dump(cfg, f)
    write_safetensors(os.path.join(d, "model.safetensors"), W)
    print("gen tiny_whisper")
    mel = (rng.randn(M, 10) * 0.5).astype(np.float32)
    mel.astype("<f4").tofile(os.path.join(OUT, "whisper_mel.bin"))
    eps = 1e-5
    g = lambda k: np.asarray(W[k], dtype=np.float64)
    h1 = conv1d_oracle(mel.astype(np.float64), g("model.encoder.conv1.weight"), g("model.encoder.conv1.bias"), 1)
    h2 = conv1d_oracle(h1, g("model.encoder.conv2.weight"), g("model.encoder.conv2.bias"), 2)
    X = h2.T + g("model.encoder.embed_positions.weight")[:h2.shape[1]]
    bp = {"ln1w": g(ep+".self_attn_layer_norm.weight"), "ln1b": g(ep+".self_attn_layer_norm.bias"),
          "wq": g(ep+".self_attn.q_proj.weight"), "bq": g(ep+".self_attn.q_proj.bias"),
          "wk": g(ep+".self_attn.k_proj.weight"), "bk": g(ep+".self_attn.k_proj.bias"),
          "wv": g(ep+".self_attn.v_proj.weight"), "bv": g(ep+".self_attn.v_proj.bias"),
          "wo": g(ep+".self_attn.out_proj.weight"), "bo": g(ep+".self_attn.out_proj.bias"),
          "ln2w": g(ep+".encoder_attn_layer_norm.weight"), "ln2b": g(ep+".encoder_attn_layer_norm.bias"),
          "w1": g(ep+".mlp.fc1.weight"), "b1": g(ep+".mlp.fc1.bias"),
          "w2": g(ep+".mlp.fc2.weight"), "b2": g(ep+".mlp.fc2.bias")}
    X = block_pre(X, bp, HEADS, eps=eps)
    enc = ln(X, g("model.encoder.layer_norm.weight"), g("model.encoder.layer_norm.bias"), eps)
    save_expected("expected_whisper_enc.txt", enc)
    # greedy decode oracle
    dmap = {"ln1w": g(dp+".self_attn_layer_norm.weight"), "ln1b": g(dp+".self_attn_layer_norm.bias"),
            "wq": g(dp+".self_attn.q_proj.weight"), "bq": g(dp+".self_attn.q_proj.bias"),
            "wk": g(dp+".self_attn.k_proj.weight"), "bk": g(dp+".self_attn.k_proj.bias"),
            "wv": g(dp+".self_attn.v_proj.weight"), "bv": g(dp+".self_attn.v_proj.bias"),
            "wo": g(dp+".self_attn.out_proj.weight"), "bo": g(dp+".self_attn.out_proj.bias"),
            "ln2w": g(dp+".encoder_attn_layer_norm.weight"), "ln2b": g(dp+".encoder_attn_layer_norm.bias"),
            "cq": g(dp+".encoder_attn.q_proj.weight"), "bcq": g(dp+".encoder_attn.q_proj.bias"),
            "ck": g(dp+".encoder_attn.k_proj.weight"), "bck": g(dp+".encoder_attn.k_proj.bias"),
            "cv": g(dp+".encoder_attn.v_proj.weight"), "bcv": g(dp+".encoder_attn.v_proj.bias"),
            "co": g(dp+".encoder_attn.out_proj.weight"), "bco": g(dp+".encoder_attn.out_proj.bias"),
            "ln3w": g(dp+".final_layer_norm.weight"), "ln3b": g(dp+".final_layer_norm.bias"),
            "w1": g(dp+".mlp.fc1.weight"), "b1": g(dp+".mlp.fc1.bias"),
            "w2": g(dp+".mlp.fc2.weight"), "b2": g(dp+".mlp.fc2.bias")}
    ids = [19]
    for _ in range(4):
        Y = g("model.decoder.embed_tokens.weight")[ids] + g("model.decoder.embed_positions.weight")[:len(ids)]
        Y = block_pre(Y, dmap, HEADS, eps=eps, causal=True, kvsrc=None, cross=enc)
        Y = ln(Y, g("model.decoder.layer_norm.weight"), g("model.decoder.layer_norm.bias"), eps)
        logits = Y[-1] @ g("model.decoder.embed_tokens.weight").T
        nxt = int(np.argmax(logits))
        ids.append(nxt)
        if nxt == 18:
            break
    save_expected("expected_whisper_ids.txt", np.array(ids[1:], dtype=np.float64))
    print("whisper expected ids:", ids[1:])

# ---------------- UNet tiny ----------------
def conv2d_oracle(x, w, b, stride=1, pad=1):
    # x:[Cin,H,W] w:[Cout,Cin,kh,kw]
    Cin, H, Wd = x.shape
    Cout, _, kh, kw = w.shape
    xp = np.pad(x, ((0, 0), (pad, pad), (pad, pad)))
    Ho = (H + 2 * pad - kh) // stride + 1
    Wo = (Wd + 2 * pad - kw) // stride + 1
    out = np.zeros((Cout, Ho, Wo))
    for oc in range(Cout):
        for i in range(Ho):
            for j in range(Wo):
                patch = xp[:, i*stride:i*stride+kh, j*stride:j*stride+kw]
                out[oc, i, j] = float(np.sum(patch * w[oc])) + (float(b[oc]) if b is not None else 0.0)
    return out

def gn_groups(C):
    g = 32
    while g > 1 and C % g != 0:
        g -= 1
    return g

def groupnorm(x, gw, gb):
    C = x.shape[0]
    G = gn_groups(C)
    gc = C // G
    out = np.empty_like(x)
    for gi in range(G):
        blk = x[gi*gc:(gi+1)*gc]
        mu = blk.mean()
        var = blk.var()
        for c in range(gc):
            ch = gi * gc + c
            out[ch] = (blk[c] - mu) / math.sqrt(var + 1e-6) * float(gw[ch]) + float(gb[ch])
    return out

def gen_unet():
    d = os.path.join(OUT, "tiny_unet")
    os.makedirs(d, exist_ok=True)
    W = {}
    W["conv_in.weight"] = rw(4, 2, 3, 3); W["conv_in.bias"] = rw(4, scale=0.05)
    W["time_embedding.linear_1.weight"] = rw(6, 8); W["time_embedding.linear_1.bias"] = rw(6, scale=0.05)
    W["time_embedding.linear_2.weight"] = rw(5, 6); W["time_embedding.linear_2.bias"] = rw(5, scale=0.05)
    def resnet(base, Cin, Cout):
        B = {}
        B[base + ".norm1.weight"] = lnw(Cin); B[base + ".norm1.bias"] = rw(Cin, scale=0.05)
        B[base + ".conv1.weight"] = rw(Cout, Cin, 3, 3); B[base + ".conv1.bias"] = rw(Cout, scale=0.05)
        B[base + ".time_emb_proj.weight"] = rw(Cout, 5); B[base + ".time_emb_proj.bias"] = rw(Cout, scale=0.05)
        B[base + ".norm2.weight"] = lnw(Cout); B[base + ".norm2.bias"] = rw(Cout, scale=0.05)
        B[base + ".conv2.weight"] = rw(Cout, Cout, 3, 3); B[base + ".conv2.bias"] = rw(Cout, scale=0.05)
        if Cout != Cin:
            B[base + ".conv_shortcut.weight"] = rw(Cout, Cin, 1, 1)
            B[base + ".conv_shortcut.bias"] = rw(Cout, scale=0.05)
        return B
    def attn(base, C, ctx=None):
        B = {}
        B[base + ".norm1.weight"] = lnw(C); B[base + ".norm1.bias"] = rw(C, scale=0.05)
        for nm in ("to_q", "to_k", "to_v"):
            B[base + ".transformer_blocks.0.attn1.%s.weight" % nm] = rw(C, C)
            B[base + ".transformer_blocks.0.attn1.%s.bias" % nm] = rw(C, scale=0.05)
        B[base + ".transformer_blocks.0.attn1.to_out.0.weight"] = rw(C, C)
        B[base + ".transformer_blocks.0.attn1.to_out.0.bias"] = rw(C, scale=0.05)
        if ctx is not None:
            B[base + ".norm2.weight"] = lnw(C); B[base + ".norm2.bias"] = rw(C, scale=0.05)
            B[base + ".transformer_blocks.0.attn2.to_q.weight"] = rw(C, C)
            B[base + ".transformer_blocks.0.attn2.to_q.bias"] = rw(C, scale=0.05)
            B[base + ".transformer_blocks.0.attn2.to_k.weight"] = rw(C, ctx)
            B[base + ".transformer_blocks.0.attn2.to_k.bias"] = rw(C, scale=0.05)
            B[base + ".transformer_blocks.0.attn2.to_v.weight"] = rw(C, ctx)
            B[base + ".transformer_blocks.0.attn2.to_v.bias"] = rw(C, scale=0.05)
            B[base + ".transformer_blocks.0.attn2.to_out.0.weight"] = rw(C, C)
            B[base + ".transformer_blocks.0.attn2.to_out.0.bias"] = rw(C, scale=0.05)
            B[base + ".norm3.weight"] = lnw(C); B[base + ".norm3.bias"] = rw(C, scale=0.05)
            ff = C * 2
        else:
            B[base + ".norm2.weight"] = lnw(C); B[base + ".norm2.bias"] = rw(C, scale=0.05)
            ff = C * 2
        B[base + ".transformer_blocks.0.ff.net.0.proj.weight"] = rw(ff, C)
        B[base + ".transformer_blocks.0.ff.net.0.proj.bias"] = rw(ff, scale=0.05)
        B[base + ".transformer_blocks.0.ff.net.2.weight"] = rw(C, ff)
        B[base + ".transformer_blocks.0.ff.net.2.bias"] = rw(C, scale=0.05)
        return B
    W.update(resnet("down_blocks.0.resnets.0", 4, 4))
    W.update(attn("down_blocks.0.attentions.0", 4))
    W["down_blocks.0.downsamplers.0.conv.weight"] = rw(8, 4, 3, 3)
    W["down_blocks.0.downsamplers.0.conv.bias"] = rw(8, scale=0.05)
    W.update(resnet("down_blocks.1.resnets.0", 8, 8))
    W.update(resnet("mid_block.resnets.0", 8, 8))
    W.update(attn("mid_block.attentions.0", 8, ctx=3))
    W.update(resnet("up_blocks.0.resnets.0", 16, 8))
    W["up_blocks.0.upsamplers.0.conv.weight"] = rw(4, 8, 3, 3)
    W["up_blocks.0.upsamplers.0.conv.bias"] = rw(4, scale=0.05)
    W.update(resnet("up_blocks.1.resnets.0", 8, 4))
    W["conv_norm_out.weight"] = lnw(4); W["conv_norm_out.bias"] = rw(4, scale=0.05)
    W["conv_out.weight"] = rw(2, 4, 3, 3); W["conv_out.bias"] = rw(2, scale=0.05)
    cfg = {"in_channels": 2, "out_channels": 2, "attention_head_dim": 2,
           "down_block_types": ["CrossAttnDownBlock2D"], "up_block_types": ["CrossAttnUpBlock2D"],
           "block_out_channels": [4, 8], "layers_per_block": 1, "sample_size": 4}
    with open(os.path.join(d, "config.json"), "w") as f:
        json.dump(cfg, f)
    write_safetensors(os.path.join(d, "model.safetensors"), W)
    print("gen tiny_unet")
    latent = (rng.randn(2, 4, 4) * 0.5).astype(np.float32)
    ctx = (rng.randn(3, 3) * 0.5).astype(np.float32)
    latent.astype("<f4").tofile(os.path.join(OUT, "unet_latent.bin"))
    ctx.astype("<f4").tofile(os.path.join(OUT, "unet_ctx.bin"))
    g = lambda k: np.asarray(W[k], dtype=np.float64)
    # time embedding (flip_sin_cos: cos first half, sin second half)
    half = 4
    t = 3.0
    freqs = np.exp(-math.log(10000.0) * np.arange(half) / half)
    sinvec = np.concatenate([np.cos(freqs * t), np.sin(freqs * t)])
    temb = lin(silu(lin(sinvec, g("time_embedding.linear_1.weight"), g("time_embedding.linear_1.bias"))),
               g("time_embedding.linear_2.weight"), g("time_embedding.linear_2.bias"))
    def res_fwd(x, base):
        h = conv2d_oracle(silu(groupnorm(x, g(base+".norm1.weight"), g(base+".norm1.bias"))),
                          g(base+".conv1.weight"), g(base+".conv1.bias"), 1, 1)
        tv = lin(silu(temb), g(base+".time_emb_proj.weight"), g(base+".time_emb_proj.bias"))
        h = h + tv[:, None, None]
        h = conv2d_oracle(silu(groupnorm(h, g(base+".norm2.weight"), g(base+".norm2.bias"))),
                          g(base+".conv2.weight"), g(base+".conv2.bias"), 1, 1)
        if base + ".conv_shortcut.weight" in W:
            res = conv2d_oracle(x, g(base+".conv_shortcut.weight"), g(base+".conv_shortcut.bias"), 1, 0)
        else:
            res = x
        return h + res
    def attn_fwd(x, base, ctxv=None):
        # diffusers BasicTransformerBlock: GroupNorm on [C,H,W] layout
        # before each sub-block, residual in image layout.
        def gn_img(t, suf):
            return groupnorm(t, g(base + suf + ".weight"), g(base + suf + ".bias"))
        def to_seq(t):
            C0, H0, W0 = t.shape
            return t.reshape(C0, H0 * W0).T
        def to_img(seq, ref):
            C0, H0, W0 = ref.shape
            return seq.T.reshape(C0, H0, W0)
        C = x.shape[0]
        heads = C // 2
        tb = base + ".transformer_blocks.0"
        h = to_seq(gn_img(x, ".norm1"))
        q = lin(h, g(tb + ".attn1.to_q.weight"), g(tb + ".attn1.to_q.bias"))
        k = lin(h, g(tb + ".attn1.to_k.weight"), g(tb + ".attn1.to_k.bias"))
        v = lin(h, g(tb + ".attn1.to_v.weight"), g(tb + ".attn1.to_v.bias"))
        seq = to_seq(x) + lin(sdpa(q, k, v, heads, False),
                              g(tb + ".attn1.to_out.0.weight"), g(tb + ".attn1.to_out.0.bias"))
        x = to_img(seq, x)
        if ctxv is not None:
            h = to_seq(gn_img(x, ".norm2"))
            q = lin(h, g(tb + ".attn2.to_q.weight"), g(tb + ".attn2.to_q.bias"))
            k = lin(ctxv, g(tb + ".attn2.to_k.weight"), g(tb + ".attn2.to_k.bias"))
            v = lin(ctxv, g(tb + ".attn2.to_v.weight"), g(tb + ".attn2.to_v.bias"))
            seq = to_seq(x) + lin(sdpa(q, k, v, heads, False),
                                  g(tb + ".attn2.to_out.0.weight"), g(tb + ".attn2.to_out.0.bias"))
            x = to_img(seq, x)
            h = to_seq(gn_img(x, ".norm3"))
        else:
            h = to_seq(gn_img(x, ".norm2"))
        seq = to_seq(x) + lin(gelu(lin(h, g(tb + ".ff.net.0.proj.weight"), g(tb + ".ff.net.0.proj.bias"))),
                              g(tb + ".ff.net.2.weight"), g(tb + ".ff.net.2.bias"))
        return to_img(seq, x)
    x = conv2d_oracle(latent.astype(np.float64), g("conv_in.weight"), g("conv_in.bias"), 1, 1)
    save_expected("expected_unet_stage0.txt", x)
    skips = []
    x = res_fwd(x, "down_blocks.0.resnets.0")
    save_expected("expected_unet_stage1.txt", x)
    x = attn_fwd(x, "down_blocks.0.attentions.0")
    save_expected("expected_unet_stage2.txt", x)
    skips.append(x.copy())
    x = conv2d_oracle(x, g("down_blocks.0.downsamplers.0.conv.weight"), g("down_blocks.0.downsamplers.0.conv.bias"), 2, 1)
    save_expected("expected_unet_stage3.txt", x)
    x = res_fwd(x, "down_blocks.1.resnets.0")
    save_expected("expected_unet_stage4.txt", x)
    skips.append(x.copy())
    x = res_fwd(x, "mid_block.resnets.0")
    save_expected("expected_unet_stage5.txt", x)
    x = attn_fwd(x, "mid_block.attentions.0", ctx.astype(np.float64))
    save_expected("expected_unet_stage6.txt", x)
    skip = skips.pop()
    x = np.concatenate([x, skip], axis=0)
    x = res_fwd(x, "up_blocks.0.resnets.0")
    save_expected("expected_unet_stage7.txt", x)
    x = np.repeat(np.repeat(x, 2, axis=1), 2, axis=2)
    x = conv2d_oracle(x, g("up_blocks.0.upsamplers.0.conv.weight"), g("up_blocks.0.upsamplers.0.conv.bias"), 1, 1)
    save_expected("expected_unet_stage8.txt", x)
    skip = skips.pop()
    x = np.concatenate([x, skip], axis=0)
    x = res_fwd(x, "up_blocks.1.resnets.0")
    save_expected("expected_unet_stage9.txt", x)
    x = silu(groupnorm(x, g("conv_norm_out.weight"), g("conv_norm_out.bias")))
    x = conv2d_oracle(x, g("conv_out.weight"), g("conv_out.bias"), 1, 1)
    save_expected("expected_unet.txt", x)

gen_vit()
gen_whisper()
gen_unet()
print("models fixtures done")
