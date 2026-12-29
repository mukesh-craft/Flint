#!/usr/bin/env python3
# Deterministic PyTorch .pt fixtures for the Batch 10 gate (no torch
# dependency: the zip + pickle bytes are hand-assembled in the exact
# layout torch.save produces for a state_dict - `archive/data.pkl`
# with storage persistent-ids, `archive/data/N` raw storages,
# _rebuild_tensor_v2 calls - so the native reader is exercised
# against the real format shape, stored and deflated.)
#
#   tiny_llama_pt/model.pt   same weights/config as tiny_llama/
#                            (shared RandomState(42) sequence, so
#                            expected_logits.txt is the oracle)
#   tiny_pt_small.pt         w/b/idx tensors + a strided view
#   tiny_pt_small_deflated.pt  same, DEFLATE-compressed entries
import json
import os
import struct
import sys
import zipfile

import numpy as np

OUT = sys.argv[1] if len(sys.argv) > 1 else "tests/fixtures"


def bu(s):
    b = s.encode("utf-8")
    return b"X" + struct.pack("<I", len(b)) + b


def bi(n):
    return b"J" + struct.pack("<i", int(n))


def tup(items):
    return b"(" + b"".join(items) + b"t"


class Builder:
    def __init__(self):
        self.out = bytearray(b"\x80\x02")
        self.memo = {}
        self.next_idx = 0

    def glob(self, mod, name):
        key = (mod, name)
        if key in self.memo:
            return b"h" + bytes([self.memo[key]])
        idx = self.next_idx
        self.next_idx += 1
        self.memo[key] = idx
        return (b"c" + mod.encode() + b"\n" + name.encode() + b"\n"
                + b"q" + bytes([idx]))

    def tensor(self, key, dtype_name, offset, shape, stride):
        pid = (b"P" + tup([bu("storage"),
                           self.glob("torch", dtype_name),
                           bu(key)]) + b"\n")
        args = [pid, bi(offset),
                tup([bi(s) for s in shape]),
                tup([bi(s) for s in stride]) if stride is not None else b"N",
                b"\x89", b"}"]
        return self.glob("torch._utils", "_rebuild_tensor_v2") + tup(args) + b"R"

    def state_dict(self, entries):
        # entries: (name, key, dtype_name, offset, shape, stride)
        parts = [self.glob("collections", "OrderedDict"), b")R", b"("]
        for (name, key, dt, off, shape, stride) in entries:
            parts.append(bu(name))
            parts.append(self.tensor(key, dt, off, shape, stride))
        parts.append(b"u.")
        self.out += b"".join(parts)
        return bytes(self.out)


def write_pt(path, builder_bytes, storages, compress_type):
    with zipfile.ZipFile(path, "w", compress_type) as z:
        info = zipfile.ZipInfo("archive/version", date_time=(1980, 1, 1, 0, 0, 0))
        z.writestr(info, b"3\n")
        info = zipfile.ZipInfo("archive/data.pkl", date_time=(1980, 1, 1, 0, 0, 0))
        z.writestr(info, builder_bytes)
        for i, blob in enumerate(storages):
            info = zipfile.ZipInfo("archive/data/%d" % i, date_time=(1980, 1, 1, 0, 0, 0))
            z.writestr(info, blob)


# --- tiny llama weights: identical construction to gen_infer_fixtures.py -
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

os.makedirs(os.path.join(OUT, "tiny_llama_pt"), exist_ok=True)
entries = []
storages = []
for name in sorted(W):
    arr = np.ascontiguousarray(W[name].astype("<f4"))
    key = str(len(storages))
    storages.append(arr.tobytes())
    shape = list(arr.shape)
    # contiguous row-major strides
    stride = []
    acc = 1
    for d in reversed(shape):
        stride.append(acc)
        acc *= d
    stride.reverse()
    entries.append((name, key, "FloatStorage", 0, shape, stride))
write_pt(os.path.join(OUT, "tiny_llama_pt", "model.pt"),
         Builder().state_dict(entries), storages, zipfile.ZIP_STORED)
with open(os.path.join(OUT, "tiny_llama_pt", "config.json"), "w") as f:
    json.dump(CONFIG, f, indent=2)

# --- small standalone fixture --------------------------------------------
small_storages = [
    struct.pack("<6f", 1, 2, 3, 4, 5, 6),       # 0: w
    struct.pack("<3f", 0.5, -1.5, 2.5),          # 1: b
    struct.pack("<2q", 7, -8),                  # 2: idx (i64)
    struct.pack("<6f", 0, 1, 2, 3, 4, 5),       # 3: t base (strided view)
]
small_entries = [
    ("w", "0", "FloatStorage", 0, [2, 3], [3, 1]),
    ("b", "1", "FloatStorage", 0, [3], [1]),
    ("idx", "2", "LongStorage", 0, [2], [1]),
    ("t", "3", "FloatStorage", 0, [2, 3], [1, 2]),
]
small_pkl = Builder().state_dict(small_entries)
write_pt(os.path.join(OUT, "tiny_pt_small.pt"), small_pkl, small_storages,
         zipfile.ZIP_STORED)
write_pt(os.path.join(OUT, "tiny_pt_small_deflated.pt"), small_pkl,
         small_storages, zipfile.ZIP_DEFLATED)
print("pt fixtures written to", OUT)
