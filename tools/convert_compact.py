#!/usr/bin/env python3
"""
Convert a 2x Compact (SRVGGNetCompact, from Real-ESRGAN) checkpoint to .vnm:
Compact, UltraCompact and SuperUltraCompact models, such as Sirosky's Ani4K
v2, AniScale 2 and AniSD (https://github.com/Sirosky/Upscale-Hub/releases).

These models are mostly CC BY-NC(-SA) 4.0: they are not shipped with this
project; tools/fetch-models.sh --only compact downloads and converts them.

Forward pass (basicsr srvgg_arch.py):
    x0 = prelu(conv3x3(rgb))             body.0, body.1
    xi = prelu(conv3x3(x(i-1)))          body.2.., in pairs (conv, prelu)
    r  = pixel_shuffle(conv3x3(xn), 2)   the last body conv, 3*4 channels
    out = r + nearest_2x(rgb)
Zero padding, RGB in 0..1.

Reads .pth (PyTorch zip checkpoints) without PyTorch: a restricted unpickler
that only rebuilds tensors and dicts, so no code in the file is ever run.
Also reads .safetensors.

    convert_compact.py 2x_Ani4Kv2_G6i2_Compact_107500.pth ani4kv2-compact.vnm [--check image.png]
"""

import argparse
import collections
import json
import os
import pickle
import struct
import sys
import zipfile

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vnm  # noqa: E402

_DTYPES = {
    "FloatStorage": "<f4",
    "HalfStorage": "<f2",
    "BFloat16Storage": "bf16",
    "DoubleStorage": "<f8",
}


class _Storage:
    def __init__(self, kind):
        self.kind = kind


class _Unpickler(pickle.Unpickler):
    """Allows only what a state dict of float tensors needs."""

    def __init__(self, f, archive, prefix):
        super().__init__(f)
        self.archive = archive
        self.prefix = prefix
        self.cache = {}

    def find_class(self, module, name):
        if module == "collections" and name == "OrderedDict":
            return collections.OrderedDict
        if module == "torch._utils" and name == "_rebuild_tensor_v2":
            return self._rebuild_tensor
        if module == "torch._utils" and name == "_rebuild_parameter":
            return lambda data, requires_grad, hooks: data
        if module == "torch" and name in _DTYPES:
            return _Storage(name)
        raise pickle.UnpicklingError(f"refusing {module}.{name}")

    def persistent_load(self, pid):
        # ('storage', storage type, key, location, numel)
        if not isinstance(pid, tuple) or pid[0] != "storage":
            raise pickle.UnpicklingError("unexpected persistent id")
        kind, key = pid[1], pid[2]
        kind = kind.kind if isinstance(kind, _Storage) else str(kind)
        if kind not in _DTYPES:
            raise pickle.UnpicklingError(f"unsupported storage {kind}")
        if key not in self.cache:
            raw = self.archive.read(f"{self.prefix}data/{key}")
            if _DTYPES[kind] == "bf16":
                u = np.frombuffer(raw, dtype="<u2").astype(np.uint32) << 16
                arr = u.view(np.float32)
            else:
                arr = np.frombuffer(raw, dtype=_DTYPES[kind]).astype(np.float32)
            self.cache[key] = arr
        return self.cache[key]

    @staticmethod
    def _rebuild_tensor(storage, offset, size, stride, *rest):
        size, stride = tuple(size), tuple(stride)
        if not size:
            return np.float32(storage[offset])
        item = storage.itemsize
        return np.lib.stride_tricks.as_strided(
            storage[offset:], shape=size, strides=tuple(s * item for s in stride)).copy()


def read_pth(path):
    with zipfile.ZipFile(path) as z:
        pkl = next(n for n in z.namelist() if n.endswith("data.pkl"))
        prefix = pkl[:-len("data.pkl")]
        with z.open(pkl) as f:
            obj = _Unpickler(f, z, prefix).load()
    for key in ("params_ema", "params", "state_dict", "model"):
        if isinstance(obj, dict) and key in obj and isinstance(obj[key], dict):
            obj = obj[key]
            break
    return {k: v for k, v in obj.items() if isinstance(v, np.ndarray)}


def read_safetensors(path):
    with open(path, "rb") as f:
        data = f.read()
    (n,) = struct.unpack("<Q", data[:8])
    header = json.loads(data[8:8 + n])
    out = {}
    types = {"F32": "<f4", "F16": "<f2"}
    for k, v in header.items():
        if k == "__metadata__":
            continue
        if v["dtype"] not in types:
            raise SystemExit(f"unsupported dtype {v['dtype']} for {k}")
        s, e = v["data_offsets"]
        out[k] = np.frombuffer(data[8 + n + s:8 + n + e], dtype=types[v["dtype"]]).reshape(v["shape"]).astype(np.float32)
    return out


def parse(sd):
    """-> [(weight, bias, prelu slopes or None)] in order."""
    idx = sorted({int(k.split(".")[1]) for k in sd if k.startswith("body.")})
    if not idx:
        raise SystemExit("not a Compact (SRVGGNetCompact) checkpoint: no body.* weights")
    layers = []
    for i in idx:
        w = sd[f"body.{i}.weight"]
        if w.ndim == 4:
            layers.append([w, sd.get(f"body.{i}.bias"), None])
        elif w.ndim == 1 and layers and layers[-1][2] is None:
            layers[-1][2] = w
        else:
            raise SystemExit(f"unexpected body.{i} ({w.shape}): only PReLU activations are supported")
    if layers[0][0].shape[1] != 3:
        raise SystemExit("only RGB models are supported")
    if layers[-1][0].shape[0] != 12:
        raise SystemExit(f"not a 2x model (last conv has {layers[-1][0].shape[0]} channels, 12 expected)")
    for w, _, p in layers[:-1]:
        if p is None or p.size != w.shape[0]:
            raise SystemExit("every conv but the last needs a per-channel PReLU")
    if layers[-1][2] is not None:
        raise SystemExit("unexpected activation after the last conv")
    return layers


def forward_reference(sd, x):
    """Independent forward following srvgg_arch.py (x: 3xHxW)."""
    y = x
    for w, b, p in parse(sd):
        y = vnm.conv2d(y, w, b)
        if p is not None:
            y = np.where(y >= 0, y, y * p[:, None, None]).astype(np.float32)
    r = vnm.d2s(y, "CRD")
    return np.clip(r + np.repeat(np.repeat(x, 2, axis=1), 2, axis=2), 0, 1)


def convert(sd, name, description):
    layers = parse(sd)
    b = vnm.Builder(name, "compact", "rgb", description)
    b.meta["input_channels"] = 3
    cur = "in"
    for i, (w, bias, p) in enumerate(layers):
        last = i == len(layers) - 1
        nxt = "res4" if last else f"h{i}"
        b.conv(cur, nxt, w, bias, prelu=p)
        cur = nxt
    b.d2s(cur, "res", mode="CRD")
    b.base2x("in", "base", "nearest")
    b.add("res", "base", "out", act="clamp01")
    return b, "out", layers


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("checkpoint", help=".pth or .safetensors")
    ap.add_argument("out")
    ap.add_argument("--name")
    ap.add_argument("--description", default="")
    ap.add_argument("--check", help="image to compare the converted model against the reference forward pass")
    args = ap.parse_args()
    sd = read_safetensors(args.checkpoint) if args.checkpoint.endswith(".safetensors") else read_pth(args.checkpoint)
    name = args.name or os.path.splitext(os.path.basename(args.out))[0]
    b, out, layers = convert(sd, name, args.description)
    b.save(args.out, out)
    meta, w = vnm.load(args.out)
    print(f"{args.out}: {len(layers)} convs, {layers[0][0].shape[0]} features, {w.size} params, "
          f"receptive radius {vnm.receptive_radius(meta)}")
    if args.check:
        x = vnm.load_rgb(args.check)
        ref = forward_reference(sd, x)
        got = vnm.run_numpy(meta, w, x)
        err = np.abs(ref - got)
        print(f"check vs reference: max abs err {err.max():.2e}")
        if err.max() > 1e-4:
            raise SystemExit("MISMATCH")


if __name__ == "__main__":
    main()
