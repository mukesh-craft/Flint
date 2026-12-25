#!/usr/bin/env python3
# Deterministic inference fixtures for Batch 7 gates (no committed binaries:
# tests/test_metal_infer.sh regenerates these into tests/fixtures/).
#
#   tiny_llama/          safetensors + config.json (byte tokenizer: no
#                        tokenizer.json shipped -> loader's byte fallback)
#   tiny_llama_gguf/     GGUF v3, Q8_0 weights, llama kv metadata
#   tiny_gemm.onnx       hand-encoded protobuf: Relu(MatMul(X,W)+B)
#   expected_logits.txt  numpy forward for token 'A' (65), first 3 logits
#   expected_logits_gguf.txt  same after Q8 quantize->dequantize roundtrip
import json
import math
import os
import struct
import sys

import numpy as np

OUT = sys.argv[1] if len(sys.argv) > 1 else "tests/fixtures"
rng = np.random.RandomState(42)

HID, LAYERS, HEADS, KVH, HD, INTER, VOCAB, CTX = 32, 2, 4, 2, 8, 64, 259, 128


def randn(*shape, scale=0.1):
    return (rng.randn(*shape) * scale).astype(np.float32)


W = {}
W["model.embed_tokens.weight"] = randn(VOCAB, HID)
W["model.norm.weight"] = (0.9 + randn(HID, scale=0.05)).astype(np.float32)
W["lm_head.weight"] = randn(VOCAB, HID)
for i in range(LAYERS):
    p = "model.layers.%d" % i
    W[p + ".input_layernorm.weight"] = (0.9 + randn(HID, scale=0.05)).astype(np.float32)
    W[p + ".post_attention_layernorm.weight"] = (0.9 + randn(HID, scale=0.05)).astype(np.float32)
    W[p + ".self_attn.q_proj.weight"] = randn(HEADS * HD, HID)
    W[p + ".self_attn.k_proj.weight"] = randn(KVH * HD, HID)
    W[p + ".self_attn.v_proj.weight"] = randn(KVH * HD, HID)
    W[p + ".self_attn.o_proj.weight"] = randn(HID, HEADS * HD)
    W[p + ".mlp.gate_proj.weight"] = randn(INTER, HID)
    W[p + ".mlp.up_proj.weight"] = randn(INTER, HID)
    W[p + ".mlp.down_proj.weight"] = randn(HID, INTER)

CONFIG = {
    "architectures": ["LlamaForCausalLM"],
    "hidden_size": HID,
    "num_hidden_layers": LAYERS,
    "num_attention_heads": HEADS,
    "num_key_value_heads": KVH,
    "intermediate_size": INTER,
    "vocab_size": VOCAB,
    "max_position_embeddings": CTX,
    "rope_theta": 10000.0,
    "rms_norm_eps": 1e-5,
    "tie_word_embeddings": False,
}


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


def rmsnorm(x, g, eps=1e-5):
    return x / math.sqrt(float(np.mean(x * x)) + eps) * g


def forward_logits(weights, token_id, cfg=None):
    if cfg is None:
        cfg = {"heads": HEADS, "kvh": KVH, "hd": HD, "layers": LAYERS}
    _H, _KV, _HD, _L = cfg["heads"], cfg["kvh"], cfg["hd"], cfg["layers"]
    _eps = cfg.get("eps", 1e-6 if any(".q_norm.weight" in k for k in weights) else 1e-5)
    x = weights["model.embed_tokens.weight"][token_id].astype(np.float64)
    for i in range(_L):
        p = "model.layers.%d" % i
        h = rmsnorm(x, weights[p + ".input_layernorm.weight"].astype(np.float64), _eps)
        q = (weights[p + ".self_attn.q_proj.weight"].astype(np.float64) @ h).reshape(_H, _HD)
        v = (weights[p + ".self_attn.v_proj.weight"].astype(np.float64) @ h).reshape(_KV, _HD)
        if p + ".self_attn.q_norm.weight" in weights:
            qn = weights[p + ".self_attn.q_norm.weight"].astype(np.float64)
            kn = weights[p + ".self_attn.k_norm.weight"].astype(np.float64)
            k_raw = (weights[p + ".self_attn.k_proj.weight"].astype(np.float64) @ h).reshape(_KV, _HD)
            for hd_i in range(_H):
                row = q[hd_i]
                q[hd_i] = row / math.sqrt(float(np.mean(row * row)) + _eps) * qn
            for hd_i in range(_KV):
                row = k_raw[hd_i]
                k_raw[hd_i] = row / math.sqrt(float(np.mean(row * row)) + _eps) * kn
        attn = np.zeros(_H * _HD, dtype=np.float64)
        group = _H // _KV
        for hd_i in range(_H):
            attn[hd_i * _HD:(hd_i + 1) * _HD] = v[hd_i // group]
        x = x + weights[p + ".self_attn.o_proj.weight"].astype(np.float64) @ attn
        h = rmsnorm(x, weights[p + ".post_attention_layernorm.weight"].astype(np.float64), _eps)
        gate = weights[p + ".mlp.gate_proj.weight"].astype(np.float64) @ h
        up = weights[p + ".mlp.up_proj.weight"].astype(np.float64) @ h
        silu = gate / (1.0 + np.exp(-gate))
        x = x + weights[p + ".mlp.down_proj.weight"].astype(np.float64) @ (silu * up)
    x = rmsnorm(x, weights["model.norm.weight"].astype(np.float64), _eps)
    return weights["lm_head.weight"].astype(np.float64) @ x


def _rms_rows(x, g, eps):
    mu = np.mean(x * x, axis=-1, keepdims=True)
    return x / np.sqrt(mu + eps) * g


def forward_multi(weights, tokens):
    eps = 1e-6 if any(".q_norm.weight" in k for k in weights) else 1e-5
    S = len(tokens)
    x = weights["model.embed_tokens.weight"].astype(np.float64)[list(tokens)]
    for i in range(LAYERS):
        p = "model.layers.%d" % i
        h = _rms_rows(x, weights[p + ".input_layernorm.weight"].astype(np.float64), eps)
        q = (h @ weights[p + ".self_attn.q_proj.weight"].astype(np.float64).T).reshape(S, HEADS, HD)
        k = (h @ weights[p + ".self_attn.k_proj.weight"].astype(np.float64).T).reshape(S, KVH, HD)
        v = (h @ weights[p + ".self_attn.v_proj.weight"].astype(np.float64) @ h).reshape(S, KVH, HD) if False else \
            (h @ weights[p + ".self_attn.v_proj.weight"].astype(np.float64).T).reshape(S, KVH, HD)
        if p + ".self_attn.q_norm.weight" in weights:
            qn = weights[p + ".self_attn.q_norm.weight"].astype(np.float64)
            kn = weights[p + ".self_attn.k_norm.weight"].astype(np.float64)
            q = _rms_rows(q, qn, eps)
            k = _rms_rows(k, kn, eps)
        # rope (pos = token index)
        for t in range(S):
            for hd_i in range(HEADS):
                for j in range(HD // 2):
                    ang = t * (10000.0 ** (-2.0 * j / HD))
                    c, sn = math.cos(ang), math.sin(ang)
                    a, b = q[t, hd_i, 2 * j], q[t, hd_i, 2 * j + 1]
                    q[t, hd_i, 2 * j] = a * c - b * sn
                    q[t, hd_i, 2 * j + 1] = a * sn + b * c
            for hd_i in range(KVH):
                for j in range(HD // 2):
                    ang = t * (10000.0 ** (-2.0 * j / HD))
                    c, sn = math.cos(ang), math.sin(ang)
                    a, b = k[t, hd_i, 2 * j], k[t, hd_i, 2 * j + 1]
                    k[t, hd_i, 2 * j] = a * c - b * sn
                    k[t, hd_i, 2 * j + 1] = a * sn + b * c
        attn = np.zeros((S, HEADS, HD))
        group = HEADS // KVH
        for hd_i in range(HEADS):
            kvh = hd_i // group
            sc = q[:, hd_i] @ k[:, kvh].T / math.sqrt(HD)
            for a in range(S):
                for b2 in range(a + 1, S):
                    sc[a, b2] = -1e30
            sc = sc - sc.max(axis=-1, keepdims=True)
            ex = np.exp(sc)
            pr = ex / ex.sum(axis=-1, keepdims=True)
            attn[:, hd_i] = pr @ v[:, kvh]
        x = x + attn.reshape(S, HID) @ weights[p + ".self_attn.o_proj.weight"].astype(np.float64).T
        h = _rms_rows(x, weights[p + ".post_attention_layernorm.weight"].astype(np.float64), eps)
        gate = h @ weights[p + ".mlp.gate_proj.weight"].astype(np.float64).T
        gate = gate / (1.0 + np.exp(-gate))
        up = h @ weights[p + ".mlp.up_proj.weight"].astype(np.float64).T
        x = x + (gate * up) @ weights[p + ".mlp.down_proj.weight"].astype(np.float64).T
    x = _rms_rows(x, weights["model.norm.weight"].astype(np.float64), eps)
    return weights["lm_head.weight"].astype(np.float64) @ x[-1]



def quantize_q8_0(w):
    """w: [out,in] float32 -> (packed bytes, dequantized float64 [out,in])"""
    out, inn = w.shape
    assert inn % 32 == 0
    blocks = inn // 32
    packed = bytearray()
    deq = np.zeros_like(w, dtype=np.float64)
    for o in range(out):
        for b in range(blocks):
            blk = w[o, b * 32:(b + 1) * 32].astype(np.float64)
            scale = float(np.max(np.abs(blk))) / 127.0
            if scale == 0.0:
                scale = 1.0
            packed += struct.pack("<e", scale)
            q = np.clip(np.round(blk / scale), -128, 127).astype(np.int8)
            packed += q.tobytes()
            deq[o, b * 32:(b + 1) * 32] = q.astype(np.float64) * np.float64(struct.unpack("<e", struct.pack("<e", scale))[0])
    return bytes(packed), deq


def gg_str(s):
    b = s.encode()
    return struct.pack("<Q", len(b)) + b


def write_gguf(path, weights):
    # tensors: name -> (ggml dims reversed [in,out], type, data bytes)
    tensors = []
    deq_weights = {}
    for name in sorted(weights):
        arr = weights[name]
        if arr.ndim == 2 and "norm" not in name:
            packed, deq = quantize_q8_0(arr)
            deq_weights[name] = deq
            tensors.append((name, [arr.shape[1], arr.shape[0]], 8, packed))
        else:
            deq_weights[name] = arr.astype(np.float64)
            tensors.append((name, list(reversed(arr.shape)), 0, arr.astype("<f4").tobytes()))
    kv = b""
    kv += gg_str("general.architecture") + struct.pack("<I", 8) + gg_str("llama")
    kv += gg_str("general.alignment") + struct.pack("<I", 4) + struct.pack("<I", 32)
    kv += gg_str("llama.context_length") + struct.pack("<I", 10) + struct.pack("<Q", CTX)
    kv += gg_str("llama.embedding_length") + struct.pack("<I", 4) + struct.pack("<I", HID)
    kv += gg_str("llama.block_count") + struct.pack("<I", 4) + struct.pack("<I", LAYERS)
    kv += gg_str("llama.attention.head_count") + struct.pack("<I", 4) + struct.pack("<I", HEADS)
    kv += gg_str("llama.attention.head_count_kv") + struct.pack("<I", 4) + struct.pack("<I", KVH)
    kv += gg_str("llama.feed_forward_length") + struct.pack("<I", 4) + struct.pack("<I", INTER)
    kv += gg_str("rope.freq_base") + struct.pack("<I", 6) + struct.pack("<f", 10000.0)
    nkv = 9

    infos = b""
    offset = 0
    blobs = []
    for name, dims, ttype, data in tensors:
        # GGUF offsets point at tensor DATA (padding precedes it and is
        # counted in the offset).
        pad = (32 - (offset % 32)) % 32
        offset += pad
        infos += gg_str(name)
        infos += struct.pack("<I", len(dims))
        for d in dims:
            infos += struct.pack("<Q", d)
        infos += struct.pack("<I", ttype)
        infos += struct.pack("<Q", offset)
        blobs.append(b"\x00" * pad + data)
        offset += len(data)
    header_len = 4 + 4 + 8 + 8 + len(kv) + len(infos)
    pad = (32 - (header_len % 32)) % 32
    with open(path, "wb") as f:
        f.write(b"GGUF")
        f.write(struct.pack("<I", 3))
        f.write(struct.pack("<Q", len(tensors)))
        f.write(struct.pack("<Q", nkv))
        f.write(kv)
        f.write(infos)
        f.write(b"\x00" * pad)
        for b in blobs:
            f.write(b)
    return deq_weights


def pb_varint(v):
    out = bytearray()
    v &= (1 << 64) - 1
    while True:
        b = v & 0x7F
        v >>= 7
        if v:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def pb_tag(field, wire):
    return pb_varint((field << 3) | wire)


def pb_len(field, payload):
    return pb_tag(field, 2) + pb_varint(len(payload)) + payload


def pb_var(field, v):
    return pb_tag(field, 0) + pb_varint(v)


def tensor_proto(name, dims, floats):
    out = b""
    packed_dims = b"".join(pb_varint(d) for d in dims)
    out += pb_len(1, packed_dims)
    out += pb_var(2, 1)  # FLOAT
    packed = b"".join(struct.pack("<f", x) for x in floats)
    out += pb_len(4, packed)
    out += pb_len(8, name.encode())
    return out


def value_info(name):
    return pb_len(1, name.encode())


def node_proto(op, inputs, outputs):
    out = b""
    for s in inputs:
        out += pb_len(1, s.encode())
    for s in outputs:
        out += pb_len(2, s.encode())
    out += pb_len(4, op.encode())
    return out


def _fp16(x):
    return struct.unpack("<e", struct.pack("<e", float(x)))[0]


def _pack_scales_q4k(sc, mn):
    db = bytearray(4)
    mb = bytearray(4)
    md = bytearray(4)
    for j in range(4):
        db[j] = (sc[j] & 0x3F) | ((sc[4 + j] & 0x30) << 2)
        mb[j] = (mn[j] & 0x3F) | ((mn[4 + j] & 0x30) << 2)
        md[j] = (sc[4 + j] & 0xF) | ((mn[4 + j] & 0xF) << 4)
    return bytes(db) + bytes(mb) + bytes(md)


def quantize_q4k(w):
    """w [out,in] float -> packed Q4_K bytes (in % 256 == 0)."""
    out_rows, inn = w.shape
    assert inn % 256 == 0
    packed = bytearray()
    for o in range(out_rows):
        row = w[o].astype(np.float64)
        for sb in range(0, inn, 256):
            blk = row[sb:sb + 256]
            rng = float(blk.max() - blk.min())
            d = _fp16((rng / 15.0) / 32.0) if rng > 0 else _fp16(0.001)
            dmin = d
            sc = [32] * 8
            mn = []
            dall = float(d) * 32.0
            qs = bytearray(128)
            for sub in range(8):
                subblk = blk[sub * 32:(sub + 1) * 32]
                mn6 = int(min(63, max(0, round(-float(subblk.min()) / float(dmin))))) if dmin != 0 else 0
                mn.append(mn6)
                dmall = mn6 * float(dmin)
                for j in range(32):
                    e = sub * 32 + j
                    q = int(round((float(subblk[j]) + dmall) / dall)) if dall != 0 else 0
                    q = max(0, min(15, q))
                    byte_idx = (e >> 6) * 32 + (e & 31)
                    shift = 4 * ((e >> 5) & 1)
                    qs[byte_idx] |= q << shift
            packed += struct.pack("<e", d) + struct.pack("<e", dmin) + _pack_scales_q4k(sc, mn) + bytes(qs)
    return bytes(packed)


def quantize_q5k(w):
    out_rows, inn = w.shape
    assert inn % 256 == 0
    packed = bytearray()
    for o in range(out_rows):
        row = w[o].astype(np.float64)
        for sb in range(0, inn, 256):
            blk = row[sb:sb + 256]
            rng = float(blk.max() - blk.min())
            d = _fp16((rng / 31.0) / 32.0) if rng > 0 else _fp16(0.001)
            dmin = d
            sc = [32] * 8
            mn = []
            dall = float(d) * 32.0
            qs = bytearray(128)
            qh = bytearray(32)
            for sub in range(8):
                subblk = blk[sub * 32:(sub + 1) * 32]
                mn6 = int(min(63, max(0, round(-float(subblk.min()) / float(dmin))))) if dmin != 0 else 0
                mn.append(mn6)
                dmall = mn6 * float(dmin)
                for j in range(32):
                    e = sub * 32 + j
                    q = int(round((float(subblk[j]) + dmall) / dall)) if dall != 0 else 0
                    q = max(0, min(31, q))
                    byte_idx = (e >> 6) * 32 + (e & 31)
                    shift = 4 * ((e >> 5) & 1)
                    qs[byte_idx] |= (q & 0xF) << shift
                    if q >> 4:
                        qh[e & 31] |= 1 << (e >> 5)
            packed += struct.pack("<e", d) + struct.pack("<e", dmin) + _pack_scales_q4k(sc, mn) + bytes(qh) + bytes(qs)
    return bytes(packed)


def quantize_q6k(w):
    out_rows, inn = w.shape
    assert inn % 256 == 0
    packed = bytearray()
    for o in range(out_rows):
        row = w[o].astype(np.float64)
        for sb in range(0, inn, 256):
            blk = row[sb:sb + 256]
            mx = float(np.max(np.abs(blk)))
            d = _fp16(mx / (31.0 * 32.0)) if mx > 0 else _fp16(0.001)
            dall = float(d) * 32.0
            ql = bytearray(128)
            qh = bytearray(64)
            scales = bytes([32] * 16)
            for e in range(256):
                q = int(round(float(blk[e]) / dall)) + 32 if dall != 0 else 32
                q = max(0, min(63, q))
                bl = (e >> 7) * 64 + (e & 63)
                ql[bl] |= (q & 0xF) << (4 * ((e >> 6) & 1))
                bh = (e >> 7) * 32 + (e & 31)
                qh[bh] |= ((q >> 4) & 3) << (2 * ((e >> 5) & 3))
            packed += bytes(ql) + bytes(qh) + scales + struct.pack("<e", d)
    return bytes(packed)


def write_gguf_custom(path, kv_entries, tensors):
    """kv_entries: list of (key, type_int, encoded_value_bytes).
    tensors: list of (name, ggml_dims, ggml_type, data_bytes)."""
    kv = b""
    for key, vtype, vbytes in kv_entries:
        kv += gg_str(key) + struct.pack("<I", vtype) + vbytes
    infos = b""
    offset = 0
    blobs = []
    for name, dims, ttype, data in tensors:
        pad = (32 - (offset % 32)) % 32
        offset += pad
        infos += gg_str(name)
        infos += struct.pack("<I", len(dims))
        for d in dims:
            infos += struct.pack("<Q", d)
        infos += struct.pack("<I", ttype)
        infos += struct.pack("<Q", offset)
        blobs.append(b"\x00" * pad + data)
        offset += len(data)
    header_len = 4 + 4 + 8 + 8 + len(kv) + len(infos)
    pad = (32 - (header_len % 32)) % 32
    with open(path, "wb") as f:
        f.write(b"GGUF")
        f.write(struct.pack("<I", 3))
        f.write(struct.pack("<Q", len(tensors)))
        f.write(struct.pack("<Q", len(kv_entries)))
        f.write(kv)
        f.write(infos)
        f.write(b"\x00" * pad)
        for b in blobs:
            f.write(b)


def _kv_u32(k, v):
    return (k, 4, struct.pack("<I", v))


def _kv_u64(k, v):
    return (k, 10, struct.pack("<Q", v))


def _kv_f32(k, v):
    return (k, 6, struct.pack("<f", v))


def _kv_str(k, v):
    return (k, 8, gg_str(v))


def _kv_arr_str(k, items):
    body = struct.pack("<I", 8) + struct.pack("<Q", len(items))
    for it in items:
        body += gg_str(it)
    return (k, 9, body)


def _kv_arr_f32(k, vals):
    body = struct.pack("<I", 6) + struct.pack("<Q", len(vals))
    for v in vals:
        body += struct.pack("<f", float(v))
    return (k, 9, body)


def _llama_kv(hid, layers, heads, kvh, inter, ctx):
    return [
        _kv_str("general.architecture", "llama"),
        _kv_u32("general.alignment", 32),
        _kv_u64("llama.context_length", ctx),
        _kv_u32("llama.embedding_length", hid),
        _kv_u32("llama.block_count", layers),
        _kv_u32("llama.attention.head_count", heads),
        _kv_u32("llama.attention.head_count_kv", kvh),
        _kv_u32("llama.feed_forward_length", inter),
        _kv_f32("rope.freq_base", 10000.0),
    ]


def write_onnx(path):
    X = [1.0, 2.0, 3.0, 0.5, -1.0, 2.0]
    Wm = [1.0, 0.0, 0.0, 1.0, 1.0, -1.0]
    Bv = [0.5, -0.25]
    graph = b""
    graph += pb_len(1, node_proto("MatMul", ["X", "W"], ["M"]))
    graph += pb_len(1, node_proto("Add", ["M", "B"], ["Y0"]))
    graph += pb_len(1, node_proto("Relu", ["Y0"], ["Y"]))
    graph += pb_len(5, tensor_proto("W", [3, 2], Wm))
    graph += pb_len(5, tensor_proto("B", [2], Bv))
    graph += pb_len(11, value_info("X"))
    graph += pb_len(12, value_info("Y"))
    model = pb_var(1, 8) + pb_len(7, graph)
    with open(path, "wb") as f:
        f.write(model)




def _bert_weights(rng):
    B = {}
    B["embeddings.word_embeddings.weight"] = (rng.randn(VOCAB, HID) * 0.1).astype(np.float32)
    B["embeddings.position_embeddings.weight"] = (rng.randn(16, HID) * 0.05).astype(np.float32)
    for i in range(LAYERS):
        pfx = "encoder.layer.%d." % i
        for nm in ["query", "key", "value"]:
            B[pfx + "attention.self.%s.weight" % nm] = (rng.randn(HID, HID) * 0.1).astype(np.float32)
            B[pfx + "attention.self.%s.bias" % nm] = (rng.randn(HID) * 0.05).astype(np.float32)
        B[pfx + "attention.output.dense.weight"] = (rng.randn(HID, HID) * 0.1).astype(np.float32)
        B[pfx + "attention.output.dense.bias"] = (rng.randn(HID) * 0.05).astype(np.float32)
        B[pfx + "attention.output.LayerNorm.weight"] = (0.9 + rng.randn(HID) * 0.05).astype(np.float32)
        B[pfx + "attention.output.LayerNorm.bias"] = (rng.randn(HID) * 0.05).astype(np.float32)
        B[pfx + "intermediate.dense.weight"] = (rng.randn(INTER, HID) * 0.1).astype(np.float32)
        B[pfx + "intermediate.dense.bias"] = (rng.randn(INTER) * 0.05).astype(np.float32)
        B[pfx + "output.dense.weight"] = (rng.randn(HID, INTER) * 0.1).astype(np.float32)
        B[pfx + "output.dense.bias"] = (rng.randn(HID) * 0.05).astype(np.float32)
        B[pfx + "output.LayerNorm.weight"] = (0.9 + rng.randn(HID) * 0.05).astype(np.float32)
        B[pfx + "output.LayerNorm.bias"] = (rng.randn(HID) * 0.05).astype(np.float32)
    return B


def _layernorm_np(x, g, b, eps=1e-12):
    mu = x.mean(axis=-1, keepdims=True)
    var = x.var(axis=-1, keepdims=True)
    return (x - mu) / np.sqrt(var + eps) * g + b


def _bert_embed_expected(B, tokens):
    x = B["embeddings.word_embeddings.weight"].astype(np.float64)[list(tokens)] +         B["embeddings.position_embeddings.weight"].astype(np.float64)[:len(tokens)]
    S = len(tokens)
    for i in range(LAYERS):
        pfx = "encoder.layer.%d." % i
        def lin(inp, nm):
            return inp @ B[pfx + nm + ".weight"].astype(np.float64).T + B[pfx + nm + ".bias"].astype(np.float64)
        q = lin(x, "attention.self.query").reshape(S, HEADS, HD)
        k = lin(x, "attention.self.key").reshape(S, HEADS, HD)
        v = lin(x, "attention.self.value").reshape(S, HEADS, HD)
        attn = np.zeros((S, HEADS, HD))
        for hd in range(HEADS):
            sc = q[:, hd] @ k[:, hd].T / math.sqrt(HD)
            sc = sc - sc.max(axis=-1, keepdims=True)
            ex = np.exp(sc)
            pr = ex / ex.sum(axis=-1, keepdims=True)
            attn[:, hd] = pr @ v[:, hd]
        x = x + lin(attn.reshape(S, HID), "attention.output.dense")
        x = _layernorm_np(x, B[pfx + "attention.output.LayerNorm.weight"].astype(np.float64),
                          B[pfx + "attention.output.LayerNorm.bias"].astype(np.float64))
        ff = lin(x, "intermediate.dense")
        ff = 0.5 * ff * (1.0 + np.vectorize(math.erf)(ff * 0.7071067811865476))
        x = x + lin(ff, "output.dense")
        x = _layernorm_np(x, B[pfx + "output.LayerNorm.weight"].astype(np.float64),
                          B[pfx + "output.LayerNorm.bias"].astype(np.float64))
    return x.mean(axis=0)


def main():
    os.makedirs(os.path.join(OUT, "tiny_llama"), exist_ok=True)
    os.makedirs(os.path.join(OUT, "tiny_llama_gguf"), exist_ok=True)
    write_safetensors(os.path.join(OUT, "tiny_llama", "model.safetensors"), W)
    with open(os.path.join(OUT, "tiny_llama", "config.json"), "w") as f:
        json.dump(CONFIG, f, indent=2)
    deq = write_gguf(os.path.join(OUT, "tiny_llama_gguf", "model.gguf"), W)
    write_onnx(os.path.join(OUT, "tiny_gemm.onnx"))
    with np.errstate(all="ignore"):
        exp = forward_logits(W, 65)
    assert np.all(np.isfinite(exp)), "safetensors expected logits not finite" 
    with open(os.path.join(OUT, "expected_logits.txt"), "w") as f:
        for v in exp[:3]:
            f.write(repr(float(v)) + "\n")
    with np.errstate(all="ignore"):
        exp_gguf = forward_logits(deq, 65)
    assert np.all(np.isfinite(exp_gguf)), "gguf expected logits not finite" 
    with open(os.path.join(OUT, "expected_logits_gguf.txt"), "w") as f:
        for v in exp_gguf[:3]:
            f.write(repr(float(v)) + "\n")
    # BERT encoder fixture (separate rng stream so llama fixtures above
    # stay byte-identical regardless of this block)
    brng = np.random.RandomState(7)
    BW = _bert_weights(brng)
    os.makedirs(os.path.join(OUT, "tiny_bert"), exist_ok=True)
    write_safetensors(os.path.join(OUT, "tiny_bert", "model.safetensors"), BW)
    with open(os.path.join(OUT, "tiny_bert", "config.json"), "w") as f:
        json.dump({
            "architectures": ["BertModel"],
            "hidden_size": HID,
            "num_hidden_layers": LAYERS,
            "num_attention_heads": HEADS,
            "intermediate_size": INTER,
            "vocab_size": VOCAB,
            "max_position_embeddings": 16,
            "layer_norm_eps": 1e-12,
        }, f, indent=2)
    with np.errstate(all="ignore"):
        bexp = _bert_embed_expected(BW, [65, 66])
    assert np.all(np.isfinite(bexp)), "bert expected embedding not finite"
    with open(os.path.join(OUT, "expected_embed.txt"), "w") as f:
        for v in bexp[:3]:
            f.write(repr(float(v)) + "\n")
    # BF16 safetensors fixture: same weights rounded to bf16
    def to_bf16(arr):
        bits = arr.astype("<f4").view("<u4")
        rounded = (bits + 0x7FFF + ((bits >> 16) & 1)) & 0xFFFF0000
        return rounded.view("<f4")
    BW16 = {k: to_bf16(v) for k, v in W.items()}
    os.makedirs(os.path.join(OUT, "tiny_llama_bf16"), exist_ok=True)
    with open(os.path.join(OUT, "tiny_llama_bf16", "config.json"), "w") as f:
        json.dump(CONFIG, f, indent=2)
    def write_safetensors_bf16(path, weights):
        header = {}
        blobs = []
        offset = 0
        for name in sorted(weights):
            arr = to_bf16(weights[name])
            data = (arr.view("<u4") >> 16).astype("<u2").tobytes()
            header[name] = {"dtype": "BF16", "shape": list(arr.shape),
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
    write_safetensors_bf16(os.path.join(OUT, "tiny_llama_bf16", "model.safetensors"), W)
    with np.errstate(all="ignore"):
        exp_bf = forward_logits(BW16, 65)
    assert np.all(np.isfinite(exp_bf))
    with open(os.path.join(OUT, "expected_logits_bf16.txt"), "w") as f:
        for v in exp_bf[:3]:
            f.write(repr(float(v)) + "\n")

    # Qwen2-style fixture: same weights + qk-norm vectors, qk eps 1e-6 in config
    QW = dict(W)
    qrng = np.random.RandomState(99)
    for i in range(LAYERS):
        QW["model.layers.%d.self_attn.q_norm.weight" % i] = (1.0 + qrng.randn(HD) * 0.1).astype(np.float32)
        QW["model.layers.%d.self_attn.k_norm.weight" % i] = (1.0 + qrng.randn(HD) * 0.1).astype(np.float32)
    os.makedirs(os.path.join(OUT, "tiny_qwen"), exist_ok=True)
    qcfg = dict(CONFIG)
    qcfg["architectures"] = ["Qwen2ForCausalLM"]
    qcfg["rms_norm_eps"] = 1e-6
    with open(os.path.join(OUT, "tiny_qwen", "config.json"), "w") as f:
        json.dump(qcfg, f, indent=2)
    write_safetensors(os.path.join(OUT, "tiny_qwen", "model.safetensors"), QW)
    with np.errstate(all="ignore"):
        # forward_logits applies qk-norm with eps=1e-6 when q_norm present;
        # rmsnorm() default eps applies to layer norms - qwen uses 1e-6 for
        # those too in this fixture's config; patch via monkeypatch-free path:
        exp_qw = forward_logits(QW, 65)
    assert np.all(np.isfinite(exp_qw))
    with open(os.path.join(OUT, "expected_logits_qwen.txt"), "w") as f:
        for v in exp_qw[:3]:
            f.write(repr(float(v)) + "\n")
    with np.errstate(all="ignore"):
        exp_qw2 = forward_multi(QW, [65, 66])
    assert np.all(np.isfinite(exp_qw2))
    with open(os.path.join(OUT, "expected_logits_qwen2.txt"), "w") as f:
        for v in exp_qw2[:3]:
            f.write(repr(float(v)) + "\n")
# ---- K-quant GGUF fixture (dims are multiples of 256) ----
    import gguf.quants as _gq
    KHID, KINTER, KHEADS, KKVT, KHD = 256, 512, 8, 4, 32
    krng = np.random.RandomState(123)
    def krandn(*shape):
        return (krng.randn(*shape) * 0.05).astype(np.float32)
    KW = {}
    KW["model.embed_tokens.weight"] = krandn(VOCAB, KHID)
    KW["model.norm.weight"] = (0.9 + krng.randn(KHID) * 0.05).astype(np.float32)
    KW["lm_head.weight"] = krandn(VOCAB, KHID)
    for i in range(1):
        p = "model.layers.%d" % i
        KW[p + ".input_layernorm.weight"] = (0.9 + krng.randn(KHID) * 0.05).astype(np.float32)
        KW[p + ".post_attention_layernorm.weight"] = (0.9 + krng.randn(KHID) * 0.05).astype(np.float32)
        KW[p + ".self_attn.q_proj.weight"] = krandn(KHEADS * KHD, KHID)
        KW[p + ".self_attn.k_proj.weight"] = krandn(KKVT * KHD, KHID)
        KW[p + ".self_attn.v_proj.weight"] = krandn(KKVT * KHD, KHID)
        KW[p + ".self_attn.o_proj.weight"] = krandn(KHID, KHEADS * KHD)
        KW[p + ".mlp.gate_proj.weight"] = krandn(KINTER, KHID)
        KW[p + ".mlp.up_proj.weight"] = krandn(KINTER, KHID)
        KW[p + ".mlp.down_proj.weight"] = krandn(KHID, KINTER)
    os.makedirs(os.path.join(OUT, "tiny_llama_ggufk"), exist_ok=True)
    ktensors = []
    kdeq = {}
    for name in sorted(KW):
        arr = KW[name]
        if arr.ndim == 2 and "norm" not in name:
            if name.endswith("down_proj.weight"):
                packed = quantize_q5k(arr)
                qt, bb = _gq.GGMLQuantizationType.Q5_K, 176
            elif "embed" in name or "lm_head" in name:
                packed = quantize_q6k(arr)
                qt, bb = _gq.GGMLQuantizationType.Q6_K, 210
            else:
                packed = quantize_q4k(arr)
                qt, bb = _gq.GGMLQuantizationType.Q4_K, 144
            deq = np.asarray(_gq.dequantize(np.frombuffer(packed, dtype=np.uint8).reshape(-1, bb), qt), dtype=np.float64)
            kdeq[name] = deq.reshape(arr.shape) if deq.size == arr.size else deq.reshape(-1)[:arr.size].reshape(arr.shape)
            ktensors.append((name, [arr.shape[1], arr.shape[0]], int(qt), packed))
        else:
            kdeq[name] = arr.astype(np.float64)
            ktensors.append((name, list(reversed(arr.shape)), 0, arr.astype("<f4").tobytes()))
    write_gguf_custom(os.path.join(OUT, "tiny_llama_ggufk", "model.gguf"),
                      _llama_kv(KHID, 1, KHEADS, KKVT, KINTER, 256), ktensors)
    kcfg = {"heads": KHEADS, "kvh": KKVT, "hd": KHD, "layers": 1}
    with np.errstate(all="ignore"):
        exp_k = forward_logits(kdeq, 65, kcfg)
    assert np.all(np.isfinite(exp_k)), "ggufk expected not finite"
    with open(os.path.join(OUT, "expected_logits_ggufk.txt"), "w") as f:
        for v in exp_k[:3]:
            f.write(repr(float(v)) + "\n")

    # ---- Mixtral MoE fixture (safetensors, 4 experts topk2) ----
    mrng = np.random.RandomState(55)
    def mrandn(*shape, scale=0.1):
        return (mrng.randn(*shape) * scale).astype(np.float32)
    MW = {}
    MW["model.embed_tokens.weight"] = mrandn(VOCAB, HID)
    MW["model.norm.weight"] = (0.9 + mrandn(HID, scale=0.05)).astype(np.float32)
    MW["lm_head.weight"] = mrandn(VOCAB, HID)
    for i in range(LAYERS):
        p = "model.layers.%d" % i
        MW[p + ".input_layernorm.weight"] = (0.9 + mrandn(HID, scale=0.05)).astype(np.float32)
        MW[p + ".post_attention_layernorm.weight"] = (0.9 + mrandn(HID, scale=0.05)).astype(np.float32)
        MW[p + ".self_attn.q_proj.weight"] = mrandn(HEADS * HD, HID)
        MW[p + ".self_attn.k_proj.weight"] = mrandn(KVH * HD, HID)
        MW[p + ".self_attn.v_proj.weight"] = mrandn(KVH * HD, HID)
        MW[p + ".self_attn.o_proj.weight"] = mrandn(HID, HEADS * HD)
        MW[p + ".block_sparse_moe.gate.weight"] = mrandn(4, HID)
        for e in range(4):
            MW[p + ".block_sparse_moe.experts.%d.w1.weight" % e] = mrandn(INTER, HID)
            MW[p + ".block_sparse_moe.experts.%d.w3.weight" % e] = mrandn(INTER, HID)
            MW[p + ".block_sparse_moe.experts.%d.w2.weight" % e] = mrandn(HID, INTER)
    os.makedirs(os.path.join(OUT, "tiny_mixtral"), exist_ok=True)
    mcfg = dict(CONFIG)
    mcfg["architectures"] = ["MixtralForCausalLM"]
    mcfg["num_local_experts"] = 4
    mcfg["num_experts_per_tok"] = 2
    with open(os.path.join(OUT, "tiny_mixtral", "config.json"), "w") as f:
        json.dump(mcfg, f, indent=2)
    write_safetensors(os.path.join(OUT, "tiny_mixtral", "model.safetensors"), MW)
    def forward_moe(weights, token_id):
        x = weights["model.embed_tokens.weight"][token_id].astype(np.float64)
        for i in range(LAYERS):
            p = "model.layers.%d" % i
            h = rmsnorm(x, weights[p + ".input_layernorm.weight"].astype(np.float64))
            v = (weights[p + ".self_attn.v_proj.weight"].astype(np.float64) @ h).reshape(KVH, HD)
            attn = np.zeros(HEADS * HD, dtype=np.float64)
            group = HEADS // KVH
            for hd_i in range(HEADS):
                attn[hd_i * HD:(hd_i + 1) * HD] = v[hd_i // group]
            x = x + weights[p + ".self_attn.o_proj.weight"].astype(np.float64) @ attn
            h = rmsnorm(x, weights[p + ".post_attention_layernorm.weight"].astype(np.float64))
            logits = weights[p + ".block_sparse_moe.gate.weight"].astype(np.float64) @ h
            ex = np.exp(logits - logits.max())
            probs = ex / ex.sum()
            top = np.argsort(probs)[::-1][:2]
            wsum = probs[top].sum()
            ff = np.zeros(HID, dtype=np.float64)
            for e in top:
                g = weights[p + ".block_sparse_moe.experts.%d.w1.weight" % e].astype(np.float64) @ h
                u = weights[p + ".block_sparse_moe.experts.%d.w3.weight" % e].astype(np.float64) @ h
                silu = g / (1.0 + np.exp(-g))
                ff += (probs[e] / wsum) * (weights[p + ".block_sparse_moe.experts.%d.w2.weight" % e].astype(np.float64) @ (silu * u))
            x = x + ff
        x = rmsnorm(x, weights["model.norm.weight"].astype(np.float64))
        return weights["lm_head.weight"].astype(np.float64) @ x
    with np.errstate(all="ignore"):
        exp_m = forward_moe(MW, 65)
    assert np.all(np.isfinite(exp_m))
    with open(os.path.join(OUT, "expected_logits_mixtral.txt"), "w") as f:
        for v in exp_m[:3]:
            f.write(repr(float(v)) + "\n")

    # ---- SentencePiece GGUF fixture (tokenizer metadata, Q8 weights) ----
    sp_tokens = ["<unk>", "<s>", "</s>", "\u2581hello", "\u2581world", "he", "llo", "wor", "ld", "\u2581", "h", "e", "l", "o", "w", "r", "d"]
    sp_scores = [-20.0, 0.0, 0.0, -0.1, -0.1, -1.0, -1.0, -1.0, -1.0, -1.0, -2.0, -2.0, -2.0, -2.0, -2.0, -2.0, -2.0]
    for b in range(256):
        sp_tokens.append("<0x%02X>" % b)
        sp_scores.append(-5.0)
    os.makedirs(os.path.join(OUT, "tiny_llama_sp"), exist_ok=True)
    sptensors = []
    for name in sorted(W):
        arr = W[name]
        if arr.ndim == 2 and "norm" not in name:
            packed, _deq = quantize_q8_0(arr)
            sptensors.append((name, [arr.shape[1], arr.shape[0]], 8, packed))
        else:
            sptensors.append((name, list(reversed(arr.shape)), 0, arr.astype("<f4").tobytes()))
    spkv = _llama_kv(HID, LAYERS, HEADS, KVH, INTER, CTX)
    spkv.append(_kv_str("tokenizer.ggml.model", "llama"))
    spkv.append(_kv_arr_str("tokenizer.ggml.tokens", sp_tokens))
    spkv.append(_kv_arr_f32("tokenizer.ggml.scores", sp_scores))
    spkv.append(_kv_u32("tokenizer.ggml.bos_token_id", 1))
    spkv.append(_kv_u32("tokenizer.ggml.eos_token_id", 2))
    spkv.append(_kv_u32("tokenizer.ggml.unknown_token_id", 0))
    write_gguf_custom(os.path.join(OUT, "tiny_llama_sp", "model.gguf"), spkv, sptensors)
    # python SP DP mirror for expected ids of "hello world"
    def sp_expected(text):
        vocab = {t: (i, sp_scores[i]) for i, t in enumerate(sp_tokens)}
        s2 = "\u2581" + text.replace(" ", "\u2581")
        cps = list(s2)
        n = len(cps)
        NEG = -1e100
        best = [NEG] * (n + 1)
        prev = [-1] * (n + 1)
        tok = [-2] * (n + 1)
        best[0] = 0.0
        maxlen = max(len(t) for t in sp_tokens)
        for i in range(n):
            if best[i] <= NEG/2:
                continue
            for L in range(1, min(maxlen, n - i) + 1):
                sub = "".join(cps[i:i+L])
                if sub in vocab:
                    tid, sc = vocab[sub]
                    cand = best[i] + sc
                    if cand > best[i + L] + 1e-12:
                        best[i + L] = cand; prev[i + L] = i; tok[i + L] = tid
            # byte fallback for single cp
            bs = cps[i].encode("utf-8")
            cand = best[i]
            ok = True
            ids_b = []
            for bb in bs:
                nm = "<0x%02X>" % bb
                if nm not in vocab:
                    ok = False; break
                ids_b.append(vocab[nm][0]); cand += vocab[nm][1]
            if ok and cand > best[i + 1] + 1e-12:
                best[i + 1] = cand; prev[i + 1] = i; tok[i + 1] = -1
        # backtrack
        seq = []
        cur = n
        while cur > 0:
            seq.append((tok[cur], prev[cur]))
            cur = prev[cur]
        seq.reverse()
        out_ids = []
        for tid, p0 in seq:
            if tid >= 0:
                out_ids.append(tid)
            else:
                for bb in cps[p0].encode("utf-8"):
                    out_ids.append(vocab["<0x%02X>" % bb][0])
        return out_ids
    with open(os.path.join(OUT, "expected_ids_sp.txt"), "w") as f:
        f.write(" ".join(str(x) for x in sp_expected("hello world")) + "\n")

    # ---- WordPiece BERT fixture ----
    os.makedirs(os.path.join(OUT, "tiny_bert_wp"), exist_ok=True)
    write_safetensors(os.path.join(OUT, "tiny_bert_wp", "model.safetensors"), BW)
    with open(os.path.join(OUT, "tiny_bert_wp", "config.json"), "w") as f:
        json.dump({
            "architectures": ["BertModel"], "hidden_size": HID,
            "num_hidden_layers": LAYERS, "num_attention_heads": HEADS,
            "intermediate_size": INTER, "vocab_size": VOCAB,
            "max_position_embeddings": 16, "layer_norm_eps": 1e-12,
        }, f, indent=2)
    with open(os.path.join(OUT, "tiny_bert_wp", "tokenizer.json"), "w") as f:
        json.dump({"model": {"type": "WordPiece", "vocab": {
            "[PAD]": 0, "[UNK]": 1, "hello": 65, "##s": 66, "world": 67, "AB": 68}}}, f)
    with np.errstate(all="ignore"):
        exp_wp = _bert_embed_expected(BW, [68])
    assert np.all(np.isfinite(exp_wp))
    with open(os.path.join(OUT, "expected_embed_wp.txt"), "w") as f:
        for v in exp_wp[:3]:
            f.write(repr(float(v)) + "\n")
    print("fixtures written to", OUT)


if __name__ == "__main__":
    main()
