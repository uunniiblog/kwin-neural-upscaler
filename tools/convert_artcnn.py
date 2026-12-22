#!/usr/bin/env python3
"""
Convert an ArtCNN ONNX model (https://github.com/Artoriuz/ArtCNN, MIT) to .vnm.

ArtCNN models are BT.709 luma doublers: input (1,1,H,W) luma in [0,1],
output (1,1,2H,2W). The graph only uses Conv (SAME, zero padding), Relu,
x*Sigmoid(x) (SiLU), Add, DepthToSpace (DCR) and a final Clip(0,1), which
map 1:1 onto vnm ops.

    convert_artcnn.py ArtCNN_C4F32.onnx out.vnm [--check image.png]
"""

import argparse
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vnm  # noqa: E402


def convert(src, name):
    import onnx
    from onnx import numpy_helper

    model = onnx.load(src)
    g = model.graph
    init = {i.name: numpy_helper.to_array(i).astype(np.float32) for i in g.initializer}
    consumers = {}
    for n in g.node:
        for i in n.input:
            consumers.setdefault(i, []).append(n)

    # Constant nodes (opset >= 11 Clip bounds can be Constant nodes)
    for n in g.node:
        if n.op_type == "Constant":
            for a in n.attribute:
                if a.name == "value":
                    init[n.output[0]] = numpy_helper.to_array(a.t).astype(np.float32)

    in_name = g.input[0].name
    out_name = g.output[0].name
    b = vnm.Builder(name, "artcnn", "ycbcr709", f"ArtCNN {name} (converted from {os.path.basename(src)})")
    alias = {in_name: "in"}          # onnx tensor -> vnm tensor
    producer = {}                    # vnm tensor -> op dict (for activation fusion)
    sig_of = {}                      # sigmoid output -> its input (onnx names)

    def t(nm):
        return alias.get(nm, nm)

    for n in g.node:
        op = n.op_type
        attrs = {a.name: a for a in n.attribute}
        if op == "Constant":
            continue
        if op == "Conv":
            w = init[n.input[1]]
            bias = init[n.input[2]] if len(n.input) > 2 else None
            pads = list(attrs["pads"].ints) if "pads" in attrs else None
            auto = attrs["auto_pad"].s.decode() if "auto_pad" in attrs else "NOTSET"
            dil = list(attrs["dilations"].ints)[0] if "dilations" in attrs else 1
            groups = attrs["group"].i if "group" in attrs else 1
            k = w.shape[2]
            want = (k // 2) * dil
            if auto not in ("SAME_UPPER", "SAME_LOWER") and not (pads and all(p == want for p in pads)):
                raise SystemExit(f"unsupported padding on {n.name}: {auto} {pads}")
            o = b.conv(t(n.input[0]), n.output[0], w, bias, pad="zero", dil=dil, groups=groups)
            producer[n.output[0]] = o
        elif op == "Relu":
            src_t = t(n.input[0])
            p = producer.get(src_t)
            if p is None or p["act"] != "none" or len(consumers.get(n.input[0], [])) != 1:
                raise SystemExit(f"cannot fuse Relu {n.name}")
            p["act"] = "relu"
            alias[n.output[0]] = src_t
        elif op == "Sigmoid":
            sig_of[n.output[0]] = n.input[0]
        elif op == "Mul":
            a, c = n.input
            if sig_of.get(c) == a or sig_of.get(a) == c:
                x = a if sig_of.get(c) == a else c
                src_t = t(x)
                p = producer.get(src_t)
                if p is None or p["act"] != "none":
                    raise SystemExit(f"cannot fuse SiLU {n.name}")
                p["act"] = "silu"
                alias[n.output[0]] = src_t
            else:
                raise SystemExit(f"unsupported Mul {n.name}")
        elif op == "Add":
            o = b.add(t(n.input[0]), t(n.input[1]), n.output[0])
            producer[n.output[0]] = o
        elif op == "DepthToSpace":
            if attrs["blocksize"].i != 2:
                raise SystemExit("only 2x DepthToSpace supported")
            mode = attrs["mode"].s.decode() if "mode" in attrs else "DCR"
            o = b.d2s(t(n.input[0]), n.output[0], mode=mode)
            producer[n.output[0]] = o
        elif op == "Clip":
            lo = float(init[n.input[1]]) if len(n.input) > 1 and n.input[1] else None
            hi = float(init[n.input[2]]) if len(n.input) > 2 and n.input[2] else None
            if (lo, hi) != (0.0, 1.0):
                raise SystemExit(f"unsupported Clip bounds {lo} {hi}")
            src_t = t(n.input[0])
            p = producer[src_t]
            if p["act"] != "none":
                raise SystemExit("cannot fuse Clip")
            p["act"] = "clamp01"
            alias[n.output[0]] = src_t
        else:
            raise SystemExit(f"unsupported ONNX op {op}")
    return b, t(out_name)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("onnx")
    ap.add_argument("out")
    ap.add_argument("--name")
    ap.add_argument("--check", help="compare against onnxruntime on this image")
    args = ap.parse_args()
    name = args.name or os.path.splitext(os.path.basename(args.out))[0]
    b, out = convert(args.onnx, name)
    b.save(args.out, out)
    meta, w = vnm.load(args.out)
    print(f"{args.out}: {len(meta['ops'])} ops, {w.size} params, receptive radius {vnm.receptive_radius(meta)}")
    if args.check:
        import onnxruntime as ort
        x = vnm.load_gray(args.check)
        sess = ort.InferenceSession(args.onnx, providers=["CPUExecutionProvider"])
        ref = sess.run(None, {sess.get_inputs()[0].name: x[None, None]})[0][0]
        got = vnm.run_numpy(meta, w, x)
        err = np.abs(ref - got)
        print(f"check vs onnxruntime: max abs err {err.max():.2e}, mean {err.mean():.2e}")
        if err.max() > 1e-4:
            raise SystemExit("MISMATCH")


if __name__ == "__main__":
    main()
