#!/usr/bin/env python3
"""
Convert a nene2x safetensors checkpoint (https://github.com/Oomfievroomfie/nene2x)
to .vnm.

nene2x is CC0 / 0BSD / Unlicense (readme.md upstream); the converted models are
shipped in models/ (see models/LICENSES). tools/fetch-models.sh regenerates them.

Forward pass (model.py, UpscaleNet.upscale_channel):
    x = leaky_relu(conv(x), 4e-5)   for every hidden layer
    r = pixel_shuffle(final_conv(x))
    out = clamp(base2x(lr) + r, 0, 1)
base2x is EDI (no prefix), bilinear ("b,") or blur+bilinear ("g,").
Padding is replicate (is_wrapping=False). Models are single channel, the
author recommends running them on the Y of YCgCo.

    convert_nene2x.py nene2x_medium_....safetensors out.vnm [--check image.png]
"""

import argparse
import json
import os
import struct
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vnm  # noqa: E402

LEAKY_SLOPE = 0.00004


def read_safetensors(path):
    with open(path, "rb") as f:
        data = f.read()
    (n,) = struct.unpack("<Q", data[:8])
    header = json.loads(data[8:8 + n])
    out = {}
    for k, v in header.items():
        if k == "__metadata__":
            continue
        if v["dtype"] != "F32":
            raise SystemExit(f"unsupported dtype {v['dtype']} for {k}")
        s, e = v["data_offsets"]
        out[k] = np.frombuffer(data[8 + n + s:8 + n + e], dtype="<f4").reshape(v["shape"]).astype(np.float32)
    return out


def config_from_filename(path):
    """nene2x_<name>_<config>.safetensors -> <config> (older checkpoints)."""
    stem = os.path.basename(path)
    if stem.endswith(".safetensors"):
        stem = stem[:-len(".safetensors")]
    parts = stem.split("_", 2)
    return parts[2] if len(parts) == 3 and parts[0] == "nene2x" else None


def parse(sd, fallback_cfg=None):
    cfg_key = next((k for k in sd if k.startswith("zzzgConfig_")), None)
    if cfg_key is not None:
        cfg = cfg_key[len("zzzgConfig_"):]
    elif fallback_cfg:
        cfg = fallback_cfg
    else:
        raise SystemExit("checkpoint has no zzzgConfig_ tensor and no config in the file name")
    toks = cfg.split(",")
    prefixes = []
    while toks and toks[0] in ("r", "x", "b", "g", "j"):
        prefixes.append(toks.pop(0))
    if "r" in prefixes or "x" in prefixes or "j" in prefixes:
        raise SystemExit(f"unsupported nene2x variant {cfg} (rgb/raw/jinc)")
    base = "blurbilinear" if "g" in prefixes else "bilinear" if "b" in prefixes else "edi"
    final = {"edi": "zfinal", "bilinear": "zfinalb", "blurbilinear": "zfinalg"}[base]
    dil = []
    for tok in toks:
        flags = set()
        while tok[-1] in "dnqw":
            flags.add(tok[-1])
            tok = tok[:-1]
        dil.append(2 if "q" in flags else 1)
    layers = []
    n_hidden = len([k for k in sd if k.startswith("layers.") and k.endswith(".weight")])
    in_c = 1
    for i in range(n_hidden + 1):
        pfx = f"layers.{i}" if i < n_hidden else final
        w = sd[pfx + ".weight"]
        bias = sd.get(pfx + ".bias")
        out_c, ig = w.shape[0], w.shape[1]
        groups = in_c // ig
        layers.append((w, bias, groups, dil[i]))
        in_c = out_c
    return cfg, base, layers


def forward_reference(sd, x, fallback_cfg=None):
    """Independent forward following nene2x model.py semantics."""
    cfg, base, layers = parse(sd, fallback_cfg)
    y = x[None]
    for idx, (w, bias, groups, d) in enumerate(layers):
        y = vnm.conv2d(y, w, bias, dil=d, groups=groups, pad="replicate")
        if idx < len(layers) - 1:
            y = np.where(y >= 0, y, y * np.float32(LEAKY_SLOPE)).astype(np.float32)
    res = vnm.d2s(y, "CRD")
    return np.clip(vnm.base2x(x[None], base) + res, 0, 1)


def convert(sd, name, fallback_cfg=None):
    cfg, base, layers = parse(sd, fallback_cfg)
    b = vnm.Builder(name, "nene2x", "ycgco", f"nene2x {cfg}")
    cur = "in"
    for idx, (w, bias, groups, d) in enumerate(layers):
        last = idx == len(layers) - 1
        nxt = "res4" if last else f"h{idx}"
        b.conv(cur, nxt, w, bias, pad="replicate", act="none" if last else "lrelu",
               alpha=0.0 if last else LEAKY_SLOPE, dil=d, groups=groups)
        cur = nxt
    b.d2s(cur, "res", mode="CRD")
    b.base2x("in", "base", base)
    b.add("res", "base", "out", act="clamp01")
    return b, "out", cfg


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("safetensors")
    ap.add_argument("out")
    ap.add_argument("--name")
    ap.add_argument("--check")
    args = ap.parse_args()
    sd = read_safetensors(args.safetensors)
    name = args.name or os.path.splitext(os.path.basename(args.out))[0]
    fb = config_from_filename(args.safetensors)
    b, out, cfg = convert(sd, name, fb)
    b.save(args.out, out)
    meta, w = vnm.load(args.out)
    print(f"{args.out}: {cfg}: {len(meta['ops'])} ops, {w.size} params, "
          f"receptive radius {vnm.receptive_radius(meta)}")
    if args.check:
        x = vnm.load_gray(args.check)
        ref = forward_reference(sd, x, fb)
        got = vnm.run_numpy(meta, w, x)
        err = np.abs(ref - got)
        print(f"check vs reference: max abs err {err.max():.2e}")
        if err.max() > 1e-4:
            raise SystemExit("MISMATCH")


if __name__ == "__main__":
    main()
