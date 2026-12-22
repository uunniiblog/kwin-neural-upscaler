#!/usr/bin/env python3
"""
Convert a CuNNy pretrained pickle (https://github.com/funnyplanter/CuNNy,
LGPL-3.0) to .vnm.

The pickles are loaded with a whitelisting unpickler: only OrderedDict and
the numpy array reconstruction helpers are allowed, nothing else can be
instantiated, so a malicious pickle cannot execute code.

CuNNy forward pass, as exported by CuNNy's mpv.py / magpie.py:
    x = act(conv3x3(src))             # cin, with bias
    x = act(conv3x3(x))  (N times)    # no bias
    x = conv3x3(x)                    # cout, 4*C channels, with bias
    out = pixel_shuffle(x) + bilinear2x(src)
act = clamp(x, 0, 1) for quantisation-aware ("quant") models, relu otherwise.
Borders are clamp-to-edge like the exported shaders.
The small NVL models (veryfast/faster/fast) are luma models (BT.601, PIL "L");
the bigger NVL models (3x12 .. 8x32) take and produce RGB directly.

    convert_cunny.py fast-NVL.pickle out.vnm [--check image.png]
"""

import argparse
import collections
import os
import pickle
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vnm  # noqa: E402

_ALLOWED = {
    ("collections", "OrderedDict"): collections.OrderedDict,
    ("numpy", "dtype"): np.dtype,
    ("numpy", "ndarray"): np.ndarray,
}


def _np_reconstruct():
    try:
        from numpy._core.multiarray import _reconstruct  # noqa
    except ImportError:  # numpy < 2
        from numpy.core.multiarray import _reconstruct  # noqa
    return _reconstruct


def _np_frombuffer():
    try:
        from numpy._core.numeric import _frombuffer  # noqa
    except ImportError:  # numpy < 2
        from numpy.core.numeric import _frombuffer  # noqa
    return _frombuffer


class SafeUnpickler(pickle.Unpickler):
    def find_class(self, module, name):
        if (module, name) in _ALLOWED:
            return _ALLOWED[(module, name)]
        if module in ("numpy.core.numeric", "numpy._core.numeric") and name == "_frombuffer":
            return _np_frombuffer()
        if module in ("numpy.core.multiarray", "numpy._core.multiarray") and name == "_reconstruct":
            return _np_reconstruct()
        raise pickle.UnpicklingError(f"refusing to load {module}.{name}")


def load_pickle(path):
    with open(path, "rb") as f:
        return SafeUnpickler(f).load()


def forward_reference(sd, x):
    """Independent re-implementation from the CuNNy sources (train.py)."""
    act = (lambda v: np.clip(v, 0, 1)) if sd.get("quant") else (lambda v: np.maximum(v, 0))
    if x.ndim == 2:
        x = x[None]
    y = act(vnm.conv2d(x, sd["cin.weight"], sd["cin.bias"].reshape(-1), pad="replicate"))
    i = 0
    while f"conv.{i}.weight" in sd:
        y = act(vnm.conv2d(y, sd[f"conv.{i}.weight"], None, pad="replicate"))
        i += 1
    y = vnm.conv2d(y, sd["cout.weight"], sd["cout.bias"].reshape(-1), pad="replicate")
    return vnm.d2s(y, "CRD") + vnm.upsample2x(x)


def convert(sd, name):
    if sd.get("quant-8"):
        raise SystemExit("8-bit (dp4a) CuNNy models are not supported")
    act = "clamp01" if sd.get("quant") else "relu"
    rgb = bool(sd.get("rgb"))
    b = vnm.Builder(name, "cunny", "rgb" if rgb else "ycbcr601",
                    f"CuNNy {name} ({'RGB' if rgb else 'luma'}, layers {sd.get('layers')})")
    b.meta["input_channels"] = 3 if rgb else 1
    b.conv("in", "c0", sd["cin.weight"], sd["cin.bias"].reshape(-1), pad="replicate", act=act)
    cur = "c0"
    i = 0
    while f"conv.{i}.weight" in sd:
        nxt = f"c{i + 1}"
        b.conv(cur, nxt, sd[f"conv.{i}.weight"], None, pad="replicate", act=act)
        cur = nxt
        i += 1
    b.conv(cur, "cout", sd["cout.weight"], sd["cout.bias"].reshape(-1), pad="replicate")
    b.d2s("cout", "res", mode="CRD")
    b.base2x("in", "base", "bilinear")
    b.add("res", "base", "out")
    return b, "out"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("pickle")
    ap.add_argument("out")
    ap.add_argument("--name")
    ap.add_argument("--check")
    args = ap.parse_args()
    sd = load_pickle(args.pickle)
    name = args.name or os.path.splitext(os.path.basename(args.out))[0]
    b, out = convert(sd, name)
    b.save(args.out, out)
    meta, w = vnm.load(args.out)
    print(f"{args.out}: {len(meta['ops'])} ops, {w.size} params, rgb={sd.get('rgb')}, quant={sd.get('quant')}, "
          f"receptive radius {vnm.receptive_radius(meta)}")
    if args.check:
        x = vnm.load_rgb(args.check) if sd.get("rgb") else vnm.load_gray(args.check)
        ref = forward_reference(sd, x)
        got = vnm.run_numpy(meta, w, x)
        err = np.abs(ref - got)
        print(f"check vs reference: max abs err {err.max():.2e}")
        if err.max() > 1e-4:
            raise SystemExit("MISMATCH")


if __name__ == "__main__":
    main()
