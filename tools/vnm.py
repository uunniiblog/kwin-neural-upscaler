"""
vnm.py - the .vnm model container used by kwin-neural-upscaler, plus a numpy
reference executor with exactly the semantics of the GPU executor
(src/core/convnet.cpp). Converters build models with `Builder`; tests run
`run_numpy` to compare against the GPU output.

File layout:
    b"VNM1" | u32 json_len (LE) | json (utf-8) | zero pad to 16 | float32 LE data

The JSON holds metadata and an op list. Weight/bias offsets count float32
elements from the start of the data section.

Ops (all tensors are C x H x W, "lr" = input resolution, "hr" = 2x):
  conv    in,out,cin,cout,k,dil,groups,pad(zero|replicate),act,alpha,w,b(-1 = none)
          act prelu: alpha_w = offset of cout slopes (one per output channel)
          in_act: activation applied to the inputs (after padding)
          weight layout OIHW with I = cin/groups (PyTorch layout)
          works on lr or hr tensors
  add     a,b,out,act,alpha,wa,wb,clip   act(clip(a*wa + b*wb)), same resolution
  d2s     in,out,mode(DCR|CRD),act,alpha  depth-to-space 2x (CRD = pixel_shuffle)
  base2x  in,out,kind(bilinear|blurbilinear|edi|nearest|bicubic)
  rmsnorm in,out,eps,channels            x / (eps + sqrt(sum(x^2) / channels))
acts: none | relu | lrelu (uses alpha) | silu | mpsilu | clamp01 | prelu (conv only)
"""

import json
import struct

import numpy as np

MAGIC = b"VNM1"


class Builder:
    def __init__(self, name, family, color, description=""):
        self.meta = {
            "format": 1,
            "name": name,
            "family": family,
            "color": color,          # ycbcr709 | ycbcr601 | ycgco
            "scale": 2,
            "input": "in",
            "input_channels": 1,
            "description": description,
            "ops": [],
        }
        self.blobs = []
        self.size = 0

    def _add(self, arr):
        arr = np.ascontiguousarray(arr, dtype=np.float32).ravel()
        off = self.size
        self.blobs.append(arr)
        self.size += arr.size
        return off

    def conv(self, inp, out, w, b=None, pad="zero", act="none", alpha=0.0, dil=1, groups=1, prelu=None, in_act="none"):
        w = np.asarray(w, dtype=np.float32)
        o, ig, kh, kw = w.shape
        assert kh == kw and kh % 2 == 1, "odd square kernels only"
        cin = ig * groups
        op = {
            "op": "conv", "in": inp, "out": out, "cin": int(cin), "cout": int(o),
            "k": int(kh), "dil": int(dil), "groups": int(groups), "pad": pad,
            "act": act, "alpha": float(alpha), "w": self._add(w),
            "b": self._add(np.asarray(b, dtype=np.float32)) if b is not None else -1,
        }
        if in_act != "none":
            op["in_act"] = in_act
        if prelu is not None:
            prelu = np.asarray(prelu, dtype=np.float32).ravel()
            assert prelu.size == o
            op["act"] = "prelu"
            op["alpha_w"] = self._add(prelu)
        self.meta["ops"].append(op)
        return op

    def add(self, a, b, out, act="none", alpha=0.0, wa=1.0, wb=1.0, clip=0.0):
        op = {"op": "add", "a": a, "b": b, "out": out, "act": act, "alpha": float(alpha)}
        if wa != 1.0 or wb != 1.0 or clip:
            op.update({"wa": float(wa), "wb": float(wb), "clip": float(clip)})
        self.meta["ops"].append(op)
        return op

    def d2s(self, inp, out, mode="DCR", act="none", alpha=0.0):
        op = {"op": "d2s", "in": inp, "out": out, "mode": mode, "act": act, "alpha": float(alpha)}
        self.meta["ops"].append(op)
        return op

    def rmsnorm(self, inp, out, eps, channels):
        op = {"op": "rmsnorm", "in": inp, "out": out, "eps": float(eps), "channels": int(channels)}
        self.meta["ops"].append(op)
        return op

    def base2x(self, inp, out, kind):
        op = {"op": "base2x", "in": inp, "out": out, "kind": kind}
        self.meta["ops"].append(op)
        return op

    def save(self, path, output):
        self.meta["output"] = output
        self.meta["num_params"] = int(self.size)
        js = json.dumps(self.meta, separators=(",", ":")).encode()
        with open(path, "wb") as f:
            f.write(MAGIC)
            f.write(struct.pack("<I", len(js)))
            f.write(js)
            pos = 8 + len(js)
            f.write(b"\0" * ((16 - pos % 16) % 16))
            for blob in self.blobs:
                f.write(blob.astype("<f4").tobytes())


def load(path):
    with open(path, "rb") as f:
        data = f.read()
    if data[:4] != MAGIC:
        raise ValueError(f"{path}: not a VNM1 file")
    (n,) = struct.unpack("<I", data[4:8])
    meta = json.loads(data[8:8 + n])
    pos = 8 + n
    pos += (16 - pos % 16) % 16
    weights = np.frombuffer(data[pos:], dtype="<f4").astype(np.float32)
    return meta, weights


# ---------------------------------------------------------------- numpy executor

def _act(x, act, alpha):
    if act == "none":
        return x
    if act == "relu":
        return np.maximum(x, 0.0)
    if act == "lrelu":
        return np.where(x >= 0.0, x, x * alpha)
    if act == "silu":
        return x / (1.0 + np.exp(-x))
    if act == "mpsilu":
        return x * (1.7871897220611572 / (1.0 + np.exp(-x)))
    if act == "clamp01":
        return np.clip(x, 0.0, 1.0)
    raise ValueError(act)


def conv2d(x, w, b, dil=1, groups=1, pad="zero"):
    """x: (C,H,W) float32, w: (O, C/groups, k, k)."""
    c, h, wd = x.shape
    o, cg, k, _ = w.shape
    r = (k // 2) * dil
    mode = "edge" if pad == "replicate" else "constant"
    xp = np.pad(x, ((0, 0), (r, r), (r, r)), mode=mode)
    out = np.zeros((o, h, wd), dtype=np.float64)
    og = o // groups
    for g in range(groups):
        xs = xp[g * cg:(g + 1) * cg]
        ws = w[g * og:(g + 1) * og]
        for ky in range(k):
            for kx in range(k):
                patch = xs[:, ky * dil:ky * dil + h, kx * dil:kx * dil + wd]
                out[g * og:(g + 1) * og] += np.einsum("oc,chw->ohw", ws[:, :, ky, kx], patch)
    if b is not None:
        out += b[:, None, None]
    return out.astype(np.float32)


def d2s(x, mode):
    c, h, w = x.shape
    co = c // 4
    out = np.empty((co, h * 2, w * 2), dtype=np.float32)
    for i in range(2):
        for j in range(2):
            for ch in range(co):
                src = (i * 2 + j) * co + ch if mode == "DCR" else ch * 4 + i * 2 + j
                out[ch, i::2, j::2] = x[src]
    return out


def upsample2x(t):
    """pixel-centre bilinear 2x with edge clamp, (C,H,W)."""
    tp = np.pad(t, ((0, 0), (1, 1), (0, 0)), mode="edge")
    c, h, w = t.shape
    oh = np.empty((c, h * 2, w), dtype=np.float32)
    oh[:, 0::2] = tp[:, 1:-1] * 0.75 + tp[:, :-2] * 0.25
    oh[:, 1::2] = tp[:, 1:-1] * 0.75 + tp[:, 2:] * 0.25
    tp = np.pad(oh, ((0, 0), (0, 0), (1, 1)), mode="edge")
    out = np.empty((c, h * 2, w * 2), dtype=np.float32)
    out[:, :, 0::2] = tp[:, :, 1:-1] * 0.75 + tp[:, :, :-2] * 0.25
    out[:, :, 1::2] = tp[:, :, 1:-1] * 0.75 + tp[:, :, 2:] * 0.25
    return out


def blur3(t):
    """separable [.25 .5 .25] blur with edge padding (nene2x 'box_blur5x5_np')."""
    tp = np.pad(t, ((0, 0), (1, 1), (0, 0)), mode="edge")
    t = tp[:, :-2] * 0.25 + tp[:, 1:-1] * 0.5 + tp[:, 2:] * 0.25
    tp = np.pad(t, ((0, 0), (0, 0), (1, 1)), mode="edge")
    return (tp[:, :, :-2] * 0.25 + tp[:, :, 1:-1] * 0.5 + tp[:, :, 2:] * 0.25).astype(np.float32)


def edi2x(t):
    """Port of nene2x upscale_edi_2x_np, rows = axis 1, cols = axis 2."""
    c, h, w = t.shape
    tp = np.pad(t, ((0, 0), (1, 1), (1, 1)), mode="edge")
    r = (np.arange(2 * h, dtype=np.float32) + 0.5) / 2.0
    q = (np.arange(2 * w, dtype=np.float32) + 0.5) / 2.0
    ur, uq = np.meshgrid(r, q, indexing="ij")
    ir = np.floor(ur - 0.5).astype(np.int32) + 1
    iq = np.floor(uq - 0.5).astype(np.int32) + 1
    sa = tp[:, ir, iq]
    sb = tp[:, ir + 1, iq]
    sc = tp[:, ir, iq + 1]
    sd = tp[:, ir + 1, iq + 1]
    tx = (ur - (ir - 1 + 0.5))[None]
    ty = (uq - (iq - 1 + 0.5))[None]
    one = np.float32(1.0)
    dd = np.clip((np.abs(sc - sb) - np.abs(sd - sa)) * 8.0, -1.0, 1.0) * 0.5 + 0.5
    ibs = np.where(tx + ty < one,
                   sc * ty + sb * tx + sa * (one - (tx + ty)),
                   sc * (one - tx) + sb * (one - ty) + sd * (one - ((one - tx) + (one - ty))))
    ifs = np.where(tx > ty,
                   sa * (one - tx) + sd * ty + sb * (one - ((one - tx) + ty)),
                   sa * (one - ty) + sd * tx + sc * (one - (tx + (one - ty))))
    bil = sa * (one - tx) * (one - ty) + sb * tx * (one - ty) + sc * (one - tx) * ty + sd * tx * ty
    edi = np.where(np.round(dd) > 0.5, ifs, ibs)
    mix = np.abs(dd - 0.5) * 2.0
    res = (one - mix) * bil + mix * edi
    kc, kg, ks = 3, 2, 0.5
    bp = np.pad(bil, ((0, 0), (kc, kc), (kc, kc)), mode="edge")
    H2, W2 = bil.shape[1:]

    def tap(dy, dx):
        return bp[:, kc + dy:kc + dy + H2, kc + dx:kc + dx + W2]

    hf = (tap(0, 0) * np.float32(-ks / 3.0 + ks) + tap(0, -kg) * np.float32(-ks / 6.0)
          + tap(-kg, 0) * np.float32(-ks / 6.0) + tap(0, kg) * np.float32(-ks / 6.0)
          + tap(kg, 0) * np.float32(-ks / 6.0))
    return (res + hf).astype(np.float32)


_BICUBIC = np.array([-0.03515625, 0.26171875, 0.87890625, -0.10546875,
                     -0.10546875, 0.87890625, 0.26171875, -0.03515625], dtype=np.float64)


def bicubic2x(t):
    """Keys cubic a=-0.75, half-pixel centres, edge clamp (PyTorch bicubic)."""
    def axis(x, n, ax):
        p = np.arange(2 * n)
        q = p & 1
        m = (p >> 1) + np.where(q == 0, -2, -1)
        out = 0.0
        for i in range(4):
            idx = np.clip(m + i, 0, n - 1)
            w = _BICUBIC[q * 4 + i]
            shape = [1, 1, 1]
            shape[ax] = -1
            out = out + np.take(x, idx, axis=ax) * w.reshape(shape)
        return out
    c, h, w = t.shape
    return axis(axis(t.astype(np.float64), h, 1), w, 2).astype(np.float32)


def base2x(t, kind):
    if kind == "bilinear":
        return upsample2x(t)
    if kind == "blurbilinear":
        return upsample2x(blur3(t))
    if kind == "edi":
        return edi2x(t)
    if kind == "nearest":
        return np.repeat(np.repeat(t, 2, axis=1), 2, axis=2)
    if kind == "bicubic":
        return bicubic2x(t)
    raise ValueError(kind)


def run_numpy(meta, weights, x):
    """x: (H,W) or (C,H,W) float32 -> output tensor (C,2H,2W)."""
    if x.ndim == 2:
        x = x[None]
    t = {meta["input"]: x.astype(np.float32)}
    for op in meta["ops"]:
        kind = op["op"]
        if kind == "conv":
            k, cin, cout, g = op["k"], op["cin"], op["cout"], op["groups"]
            w = weights[op["w"]:op["w"] + cout * (cin // g) * k * k].reshape(cout, cin // g, k, k)
            b = weights[op["b"]:op["b"] + cout] if op["b"] >= 0 else None
            xin = t[op["in"]]
            if op.get("in_act", "none") != "none":
                # padding is applied before the activation in the GPU code:
                # same result for activations with act(0) = 0
                xin = _act(xin, op["in_act"], op["alpha"])
            y = conv2d(xin, w, b, op["dil"], g, op["pad"])
            if op["act"] == "prelu":
                a = weights[op["alpha_w"]:op["alpha_w"] + cout][:, None, None]
                t[op["out"]] = np.where(y >= 0.0, y, y * a).astype(np.float32)
            else:
                t[op["out"]] = _act(y, op["act"], op["alpha"])
        elif kind == "add":
            v = t[op["a"]] * np.float32(op.get("wa", 1.0)) + t[op["b"]] * np.float32(op.get("wb", 1.0))
            if op.get("clip", 0.0):
                v = np.clip(v, -op["clip"], op["clip"])
            t[op["out"]] = _act(v, op["act"], op["alpha"])
        elif kind == "rmsnorm":
            x = t[op["in"]]
            n = op.get("channels") or x.shape[0]
            t[op["out"]] = (x / (op["eps"] + np.sqrt((x.astype(np.float64) ** 2).sum(0) / n))).astype(np.float32)
        elif kind == "d2s":
            t[op["out"]] = _act(d2s(t[op["in"]], op["mode"]), op["act"], op["alpha"])
        elif kind == "base2x":
            t[op["out"]] = base2x(t[op["in"]], op["kind"])
        else:
            raise ValueError(kind)
    return t[meta["output"]]


def receptive_radius(meta):
    """Largest distance (in input pixels) an output pixel depends on."""
    rad = {meta["input"]: 0}
    hr = {meta["input"]: False}
    for op in meta["ops"]:
        kind = op["op"]
        src = op.get("in", op.get("a"))
        hr[op["out"]] = hr[src] or kind in ("d2s", "base2x")
        if kind == "conv":
            g = (op["k"] // 2) * op["dil"]
            rad[op["out"]] = rad[op["in"]] + ((g + 1) // 2 if hr[src] else g)
        elif kind == "add":
            rad[op["out"]] = max(rad[op["a"]], rad[op["b"]])
        elif kind in ("d2s", "rmsnorm"):
            rad[op["out"]] = rad[op["in"]]
        elif kind == "base2x":
            rad[op["out"]] = rad[op["in"]] + {"nearest": 0, "bilinear": 1, "blurbilinear": 2, "edi": 3,
                                              "bicubic": 2}[op["kind"]]
    return rad[meta["output"]]


def load_gray(path):
    """Load an image as float32 luma-ish gray in [0,1] (uses R=G=B images as-is)."""
    from PIL import Image
    img = Image.open(path).convert("RGB")
    a = np.asarray(img, dtype=np.float32) / 255.0
    return (0.25 * a[..., 0] + 0.5 * a[..., 1] + 0.25 * a[..., 2]).astype(np.float32)


def load_rgb(path):
    """Load an image as float32 (3,H,W) RGB in [0,1]."""
    from PIL import Image
    img = Image.open(path).convert("RGB")
    return np.ascontiguousarray((np.asarray(img, dtype=np.float32) / 255.0).transpose(2, 0, 1))
