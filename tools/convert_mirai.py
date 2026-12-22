#!/usr/bin/env python3
"""
Convert a Mirai upscaler exported for Magpie (a .hlsl effect written by
hnet/models/upscaler/magpie.py) to .vnm.

The effect is read as data: every line of every pass must match one of the
patterns this exporter writes, or the conversion stops. Nothing in the file is
executed.

What the passes compute (RGB in 0..1, zero padding everywhere):
    input      x = (r*a0 - b0, g*a1 - b1, b*a2 - b2, 1)
    conv_in    3x3 conv, no bias
    trunkN     n = rmsnorm(h); t = conv(mpsilu(n)); u = conv(mpsilu(t));
               h = clip((n*A + u*B) * C)
    up         3x3 convs + pixel_shuffle to 2x
    head       the same residual block at 2x, without the norm
    output     out = saturate(bicubic2x(rgb) + conv(h) * scale)

The .vnm graph is checked against a literal replay of the passes (texture by
texture, as Magpie runs them) with --check.

    convert_mirai.py Mirai-tiny.hlsl mirai-tiny.vnm [--check image.png]
"""

import argparse
import os
import re
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vnm  # noqa: E402

NUM = r"-?\d+(?:\.\d+)?(?:[eE][-+]?\d+)?"
MPSILU_C = 1.7871897220611572


class Unsupported(Exception):
    pass


def fnum(s):
    return float(s)


# ---------------------------------------------------------------- parsing

def split_passes(text):
    header = {}
    m = re.search(r"^//!SORT_NAME (.+)$", text, re.M)
    header["sort_name"] = m.group(1).strip() if m else ""
    header["comments"] = [l[3:].strip() for l in text.split("//!PASS 1")[0].splitlines()
                          if l.startswith("// ") and not l.startswith("//!")]
    if not re.search(r"^//!MAGPIE EFFECT$", text, re.M):
        raise Unsupported("not a Magpie effect")
    if "MPSiLU" not in text or "hnet/models/upscaler/magpie.py" not in text:
        raise Unsupported("not a Mirai export from hnet")
    # the helper functions must be exactly what this converter implements
    if not re.search(r"return x \* \(\(MF\)1\.7871897220611572 / \(\(MF\)1\.0 \+ exp\(-x\)\)\);", text):
        raise Unsupported("unknown MPSiLU definition")
    parts = re.split(r"^//!PASS (\d+)$", text, flags=re.M)
    passes = []
    for i in range(1, len(parts), 2):
        num = int(parts[i])
        body = parts[i + 1]
        d = re.search(r"^//!DESC (.+)$", body, re.M)
        ins = re.search(r"^//!IN (.+)$", body, re.M)
        outs = re.search(r"^//!OUT (.+)$", body, re.M)
        if not (d and ins and outs):
            raise Unsupported(f"pass {num}: missing DESC/IN/OUT")
        passes.append({
            "num": num,
            "desc": d.group(1).strip(),
            "ins": [s.strip() for s in ins.group(1).split(",")],
            "outs": [s.strip() for s in outs.group(1).split(",")],
            "body": body,
        })
    if [p["num"] for p in passes] != list(range(1, len(passes) + 1)):
        raise Unsupported("passes out of order")
    return header, passes


BOILERPLATE = [
    r"//!.*", r"", r"void Pass\d+\(uint2 blockStart, uint3 threadId\) \{",
    r"uint2 p = blockStart \+ Rmp8x8\(threadId\.x\);",
    r"uint ow, oh; \w+\.GetDimensions\(ow, oh\);",
    r"if \(p\.x >= ow \|\| p\.y >= oh\) \{", r"return;", r"\}", r"\{",
    r"int2 sz = int2\(\(int\)ow, \(int\)oh\);",
]


def lines_of(body):
    """The pass's code lines, without boilerplate (and without the output
    pass's BaseSample helper, which is checked separately)."""
    body = re.sub(r"static const float BASE_W\[8\].*?\n\}\n", "", body, flags=re.S)
    body = re.sub(r"static const int BASE_O\[2\].*?\n", "", body)
    out = []
    for raw in body.splitlines():
        l = raw.strip()
        if any(re.fullmatch(b, l) for b in BOILERPLATE):
            continue
        out.append(l)
    return out


def parse_pass(p):
    """Returns a dict describing the pass; raises Unsupported on any line it
    does not understand."""
    L = lines_of(p["body"])
    text = "\n".join(L)

    # input normalisation
    m = re.fullmatch(r"float4 c = INPUT\.Load\(int3\(int2\(p\), 0\)\);\n(\w+)\[p\] = MF4\(c\.r \* (" + NUM + r") ([-+]) ("
                     + NUM + r"), c\.g \* (" + NUM + r") ([-+]) (" + NUM + r"), c\.b \* (" + NUM + r") ([-+]) (" + NUM
                     + r"), 1\.0\);", text)
    if m:
        g = m.groups()
        scale = [fnum(g[1]), fnum(g[4]), fnum(g[7])]
        bias = [fnum(g[3]) * (1 if g[2] == "+" else -1), fnum(g[6]) * (1 if g[5] == "+" else -1),
                fnum(g[9]) * (1 if g[8] == "+" else -1)]
        return {"kind": "input", "out": g[0], "scale": scale, "bias": bias}

    # rms norm
    if any(l.startswith("float ss = ") for l in L):
        loads, stores, eps, n = {}, [], None, None
        for l in L:
            if (m := re.fullmatch(r"float4 (v\d+) = (\w+)\.Load\(int3\(int2\(p\), 0\)\);", l)):
                loads[m.group(1)] = m.group(2)
            elif (m := re.fullmatch(r"float ss = (.+);", l)):
                terms = [t.strip() for t in m.group(1).split("+")]
                for t in terms:
                    if not re.fullmatch(r"dot\((v\d+), \1\)", t):
                        raise Unsupported(f"pass {p['num']}: {l}")
                if len(terms) != len(loads):
                    raise Unsupported(f"pass {p['num']}: norm over a part of the inputs")
            elif (m := re.fullmatch(r"float inv = 1\.0 / \((" + NUM + r") \+ sqrt\(ss / (\d+)\)\);", l)):
                eps, n = fnum(m.group(1)), int(m.group(2))
            elif (m := re.fullmatch(r"(\w+)\[p\] = \(MF4\)\((v\d+) \* inv\);", l)):
                stores.append((m.group(1), m.group(2)))
            else:
                raise Unsupported(f"pass {p['num']}: {l}")
        order = list(loads)
        if [v for _, v in stores] != order or eps is None:
            raise Unsupported(f"pass {p['num']}: unexpected norm layout")
        return {"kind": "norm", "ins": [loads[v] for v in order], "outs": [t for t, _ in stores], "eps": eps, "n": n}

    # pixel shuffle
    if "int2 lr = int2(p) >> 1;" in L:
        ins, out = None, None
        for l in L:
            if l in ("int2 lr = int2(p) >> 1;", "uint sel = (p.y & 1u) * 2u + (p.x & 1u);"):
                continue
            m = re.fullmatch(r"(\w+)\[p\] = MF4\((.+)\);", l)
            if not m:
                raise Unsupported(f"pass {p['num']}: {l}")
            out = m.group(1)
            item = r"\w+\.Load\(int3\(lr, 0\)\)\[sel\]"
            if not re.fullmatch(item + r"(?:, " + item + r")*(?:, 0)*", m.group(2)):
                raise Unsupported(f"pass {p['num']}: {l}")
            ins = re.findall(r"(\w+)\.Load\(int3\(lr, 0\)\)\[sel\]", m.group(2))
        return {"kind": "shuffle", "ins": ins, "out": out}

    # convolution (optionally residual, or the output pass)
    if any("MulAdd(" in l for l in L):
        return parse_conv(p, L)

    raise Unsupported(f"pass {p['num']} ({p['desc']}): unknown kind")


def parse_conv(p, L):
    nreg = None
    taps = []  # (dx, dy, {v: (tex, act)}, [(v, mat, r)])
    cur = None
    resid = {}
    clamps = {}
    stores = []
    final = None
    for l in L:
        if (m := re.fullmatch(r"MF4 (.+);", l)) and "LoadZero" not in l and "MulAdd" not in l:
            regs = re.findall(r"(r\d+) = MF4\(0, 0, 0, 0\)", m.group(1))
            if not regs or len(regs) != m.group(1).count("="):
                raise Unsupported(f"pass {p['num']}: {l}")
            nreg = len(regs)
        elif (m := re.fullmatch(r"MF4 (v\d+) = (MPSiLU\()?LoadZero\((\w+), int2\(p\) \+ int2\((-?\d+), (-?\d+)\), sz\)\)?;", l)):
            act = "mpsilu" if m.group(2) else "none"
            if m.group(2) and not l.endswith("));"):
                raise Unsupported(f"pass {p['num']}: {l}")
            dx, dy = int(m.group(4)), int(m.group(5))
            if cur is None or (cur[0], cur[1]) != (dx, dy):
                cur = (dx, dy, {}, [])
                taps.append(cur)
            cur[2][m.group(1)] = (m.group(3), act)
        elif (m := re.fullmatch(r"(r\d+) = MulAdd\((v\d+), MF4x4\(([^)]*)\), \1\);", l)):
            vals = [fnum(x) for x in m.group(3).split(",")]
            if len(vals) != 16 or cur is None or m.group(2) not in cur[2]:
                raise Unsupported(f"pass {p['num']}: {l[:80]}")
            cur[3].append((m.group(2), np.array(vals, dtype=np.float64).reshape(4, 4), m.group(1)))
        elif (m := re.fullmatch(r"(r\d+) = \((\w+)\.Load\(int3\(int2\(p\), 0\)\) \* \(MF\)(" + NUM + r") \+ \1 \* \(MF\)(" + NUM
                                + r")\) \* \(MF\)(" + NUM + r");", l)):
            resid[m.group(1)] = (m.group(2), fnum(m.group(3)), fnum(m.group(4)), fnum(m.group(5)))
        elif (m := re.fullmatch(r"(r\d+) = clamp\(\1, \(MF\)(" + NUM + r"), \(MF\)(" + NUM + r")\);", l)):
            lo, hi = fnum(m.group(2)), fnum(m.group(3))
            if lo != -hi:
                raise Unsupported(f"pass {p['num']}: {l}")
            clamps[m.group(1)] = hi
        elif (m := re.fullmatch(r"(\w+)\[p\] = (r\d+);", l)):
            stores.append((m.group(1), m.group(2)))
        elif l == "float4 base = BaseSample(p);":
            pass
        elif (m := re.fullmatch(r"OUTPUT\[p\] = float4\(saturate\(base\.rgb \+ float3\(r0\.rgb\) \* float3\((" + NUM + r"), (" + NUM
                                + r"), (" + NUM + r")\)\), base\.a\);", l)):
            final = [fnum(m.group(i)) for i in (1, 2, 3)]
        else:
            raise Unsupported(f"pass {p['num']}: {l[:100]}")
    if nreg is None or not taps:
        raise Unsupported(f"pass {p['num']}: no accumulators")
    # every tap reads the same textures with the same activation
    first = taps[0][2]
    for dx, dy, vs, _ in taps:
        if vs != first:
            raise Unsupported(f"pass {p['num']}: taps read different inputs")
    vnames = list(first)
    acts = {a for _, a in first.values()}
    if len(acts) != 1:
        raise Unsupported(f"pass {p['num']}: mixed input activations")
    offs = sorted({(dx, dy) for dx, dy, _, _ in taps})
    r = max(max(abs(dx), abs(dy)) for dx, dy in offs)
    k = 2 * r + 1
    if len(offs) != k * k or len(taps) != k * k:
        raise Unsupported(f"pass {p['num']}: not a full square kernel")
    regs = [f"r{i}" for i in range(nreg)]
    # W[out reg][in v] -> (k, k) of 4x4 blocks; block[i][o] = weight(in i, out o)
    W = np.zeros((nreg, 4, len(vnames), 4, k, k))
    for dx, dy, _, mats in taps:
        for v, mat, reg in mats:
            W[regs.index(reg), :, vnames.index(v), :, dy + r, dx + r] += mat.T
    conv = {
        "kind": "conv", "ins": [first[v][0] for v in vnames], "in_act": acts.pop(), "k": k,
        "regs": regs, "W": W,
    }
    if final is not None:
        if stores or nreg != 1 or resid:
            raise Unsupported(f"pass {p['num']}: unexpected output pass")
        base_w = re.search(r"static const float BASE_W\[8\] = \{([^}]*)\};", p["body"])
        base_o = re.search(r"static const int BASE_O\[2\] = \{([^}]*)\};", p["body"])
        if not base_w or not base_o:
            raise Unsupported("output pass: no BaseSample weights")
        bw = [fnum(x) for x in base_w.group(1).split(",")]
        bo = [int(x) for x in base_o.group(1).split(",")]
        if bo != [-2, -1] or np.abs(np.array(bw) - vnm._BICUBIC).max() > 1e-4:
            raise Unsupported(f"output pass: base is not the bicubic this converter knows ({bw}, {bo})")
        if "INPUT" not in p["ins"]:
            raise Unsupported("output pass does not read INPUT")
        conv["kind"] = "output"
        conv["scale"] = final
        return conv
    if [r_ for _, r_ in stores] != regs[:len(stores)] or len(stores) != nreg:
        raise Unsupported(f"pass {p['num']}: unexpected stores")
    conv["outs"] = [t for t, _ in stores]
    if resid:
        if set(resid) != set(regs):
            raise Unsupported(f"pass {p['num']}: residual on some outputs only")
        coef = {(a, b, c) for _, a, b, c in resid.values()}
        if len(coef) != 1 or set(clamps) not in (set(), set(regs)) or len(set(clamps.values())) > 1:
            raise Unsupported(f"pass {p['num']}: mixed residual weights")
        conv["resid"] = [resid[r_][0] for r_ in regs]
        conv["coef"] = coef.pop()
        conv["clip"] = next(iter(clamps.values())) if clamps else 0.0
    elif clamps:
        raise Unsupported(f"pass {p['num']}: clamp without residual")
    return conv


# ---------------------------------------------------------------- literal replay (reference)

def mpsilu(x):
    return x * (MPSILU_C / (1.0 + np.exp(-x)))


def replay(passes, parsed, rgb):
    """Runs the passes texture by texture: (3,H,W) -> (3,2H,2W)."""
    h, w = rgb.shape[1:]
    tex = {}
    out = None

    def load_zero(t, dx, dy):
        a = tex[t]
        p = np.pad(a, ((0, 0), (1 + abs(dy), 1 + abs(dy)), (1 + abs(dx), 1 + abs(dx))))
        H, W_ = a.shape[1:]
        oy, ox = 1 + abs(dy) + dy, 1 + abs(dx) + dx
        return p[:, oy:oy + H, ox:ox + W_]

    for p, q in zip(passes, parsed):
        kind = q["kind"]
        if kind == "input":
            s, b = q["scale"], q["bias"]
            tex[q["out"]] = np.stack([rgb[0] * s[0] + b[0], rgb[1] * s[1] + b[1], rgb[2] * s[2] + b[2],
                                      np.ones_like(rgb[0])])
        elif kind == "norm":
            vs = [tex[t] for t in q["ins"]]
            ss = sum((v.astype(np.float64) ** 2).sum(0) for v in vs)
            inv = 1.0 / (q["eps"] + np.sqrt(ss / q["n"]))
            for t, v in zip(q["outs"], vs):
                tex[t] = (v * inv).astype(np.float32)
        elif kind == "shuffle":
            src = [tex[t] for t in q["ins"]]
            H, W_ = src[0].shape[1:]
            o = np.zeros((4, H * 2, W_ * 2), dtype=np.float32)
            for c, a in enumerate(src):
                for sy in range(2):
                    for sx in range(2):
                        o[c, sy::2, sx::2] = a[sy * 2 + sx]
            tex[q["out"]] = o
        else:
            k = q["k"]
            r = k // 2
            H, W_ = tex[q["ins"][0]].shape[1:]
            acc = np.zeros((len(q["regs"]), 4, H, W_))
            for dy in range(-r, r + 1):
                for dx in range(-r, r + 1):
                    for i, t in enumerate(q["ins"]):
                        v = load_zero(t, dx, dy).astype(np.float64)
                        if q["in_act"] == "mpsilu":
                            v = mpsilu(v)
                        acc += np.einsum("ojc,chw->ojhw", q["W"][:, :, i, :, dy + r, dx + r], v)
            if kind == "output":
                base = vnm.bicubic2x(rgb)
                out = np.clip(base + acc[0, :3] * np.array(q["scale"])[:, None, None], 0, 1).astype(np.float32)
                continue
            res = []
            for j, t in enumerate(q["outs"]):
                a = acc[j]
                if "resid" in q:
                    A, B, C = q["coef"]
                    a = (tex[q["resid"][j]] * A + a * B) * C
                    if q["clip"]:
                        a = np.clip(a, -q["clip"], q["clip"])
                res.append((t, a.astype(np.float32)))
            for t, a in res:  # outputs may overwrite inputs: store at the end
                tex[t] = a
    return out


# ---------------------------------------------------------------- graph

def build(header, passes, parsed, name, description):
    """Texture-level passes -> .vnm ops on whole tensors.

    Every texture write is a new value. Conv passes that read the same values
    (an exporter splits wide layers into passes of 4 textures) are merged,
    and so are the pixel shuffles of one merged conv. Every input list must
    then be exactly the output list of one merged node."""
    b = vnm.Builder(name, "mirai", "rgb", description)
    b.meta["input_channels"] = 3

    version = {}
    count = {}  # value -> real channels (1..4)

    def read(t):
        if t == "INPUT":
            return "INPUT"
        if t not in version:
            raise Unsupported(f"texture {t} read before written")
        return version[t]

    def write(t):
        n = version.get(t, (t, -1))[1] + 1
        version[t] = (t, n)
        return version[t]

    nodes = []
    for p, q in zip(passes, parsed):
        nd = dict(q)
        nd["pass"] = p["num"]
        if q["kind"] in ("conv", "output", "norm", "shuffle"):
            nd["in_vals"] = [read(t) for t in q["ins"]]
        if "resid" in q:
            nd["resid_vals"] = [read(t) for t in q["resid"]]
        if q["kind"] == "input":
            nd["out_vals"] = [write(q["out"])]
            count[nd["out_vals"][0]] = 4
        elif q["kind"] == "shuffle":
            nd["out_vals"] = [write(q["out"])]
            count[nd["out_vals"][0]] = len(q["ins"])
        elif q["kind"] in ("conv", "norm"):
            nd["out_vals"] = [write(t) for t in q["outs"]]
            for j, v in enumerate(nd["out_vals"]):
                if q["kind"] == "norm":
                    count[v] = count[nd["in_vals"][j]]
                elif "resid" in q:
                    count[v] = count[nd["resid_vals"][j]]
                else:
                    count[v] = 4
        nodes.append(nd)

    # merge parallel convs, then the shuffles reading them
    groups = []
    for nd in nodes:
        if nd["kind"] == "conv":
            key = (tuple(nd["in_vals"]), nd["in_act"], nd["k"], "resid" in nd, nd.get("coef"), nd.get("clip"))
            for g in groups:
                if g["kind"] == "conv" and g["key"] == key:
                    g["members"].append(nd)
                    break
            else:
                groups.append({"kind": "conv", "key": key, "members": [nd]})
        elif nd["kind"] == "shuffle":
            owner = next((g for g in groups if g["kind"] == "conv"
                          and nd["in_vals"][0] in [v for m in g["members"] for v in m["out_vals"]]), None)
            if owner is None:
                raise Unsupported(f"pass {nd['pass']}: shuffle of an unknown conv")
            sg = next((g for g in groups if g["kind"] == "shuffle" and g["owner"] is owner), None)
            if sg is None:
                groups.append({"kind": "shuffle", "owner": owner, "members": [nd]})
            else:
                sg["members"].append(nd)
        else:
            groups.append({"kind": nd["kind"], "members": [nd]})

    tensor_of = {}  # tuple(values) -> tensor name

    def outs_of(g):
        return [v for m in g["members"] for v in m["out_vals"]]

    def channels(vals):
        return sum(count[v] for v in vals)

    def tensor_for(vals, what):
        t = tensor_of.get(tuple(vals))
        if t is None:
            raise Unsupported(f"{what}: inputs are not the outputs of one layer")
        return t

    def conv_weights(members, in_vals, out_counts):
        """(cout, cin, k, k) from the members' 4x4 blocks."""
        cin = channels(in_vals)
        offs = np.cumsum([0] + [count[v] for v in in_vals])
        k = members[0]["k"]
        rows = []
        for m, ocs in zip(members, out_counts):
            for j, oc in enumerate(ocs):
                blk = np.zeros((4, cin, k, k))
                for i, v in enumerate(in_vals):
                    n = count[v]
                    w = m["W"][j, :, i]  # (4 out, 4 in, k, k)
                    if np.abs(w[:, n:]).max(initial=0) > 1e-6:
                        raise Unsupported(f"pass {m['pass']}: weights on unused input channels")
                    blk[:, offs[i]:offs[i] + n] = w[:, :n]
                if oc < 4 and np.abs(blk[oc:]).max(initial=0) > 0 and "resid" not in m:
                    raise Unsupported(f"pass {m['pass']}: dropped outputs have weights")
                rows.append(blk[:oc])
        return np.concatenate(rows, 0).astype(np.float32)

    ti = 0
    for g in groups:
        ms = g["members"]
        ti += 1
        name_ = f"t{ti}"
        if g["kind"] == "input":
            q = ms[0]
            w = np.zeros((4, 3, 1, 1), dtype=np.float32)
            for c in range(3):
                w[c, c, 0, 0] = q["scale"][c]
            b.conv("in", name_, w, np.array(q["bias"] + [1.0], dtype=np.float32))
            tensor_of[tuple(q["out_vals"])] = name_
        elif g["kind"] == "norm":
            q = ms[0]
            src = tensor_for(q["in_vals"], f"pass {q['pass']}")
            if q["n"] > channels(q["in_vals"]):
                raise Unsupported(f"pass {q['pass']}: norm divisor {q['n']} > channels")
            # a smaller divisor: padding channels (always 0) are left out of the mean
            b.rmsnorm(src, name_, q["eps"], q["n"])
            tensor_of[tuple(q["out_vals"])] = name_
        elif g["kind"] == "conv":
            q = ms[0]
            src = tensor_for(q["in_vals"], f"pass {q['pass']}")
            out_counts = [[count[v] for v in m["out_vals"]] for m in ms]
            w = conv_weights(ms, q["in_vals"], out_counts)
            if "resid" in q:
                rvals = [v for m in ms for v in m["resid_vals"]]
                rsrc = tensor_for(rvals, f"pass {q['pass']} residual")
                A, B, C = q["coef"]
                b.conv(src, name_ + "c", w, None, in_act=q["in_act"])
                b.add(rsrc, name_ + "c", name_, wa=A * C, wb=B * C, clip=q["clip"])
            else:
                b.conv(src, name_, w, None, in_act=q["in_act"])
            tensor_of[tuple(outs_of(g))] = name_
        elif g["kind"] == "shuffle":
            owner = g["owner"]
            ins = [v for m in ms for v in m["in_vals"]]
            if ins != outs_of(owner):
                raise Unsupported(f"pass {ms[0]['pass']}: shuffles do not cover their conv in order")
            if any(count[v] != 4 for v in ins):
                raise Unsupported(f"pass {ms[0]['pass']}: shuffle of a partial texture")
            b.d2s(tensor_of[tuple(outs_of(owner))], name_, mode="CRD")
            tensor_of[tuple(outs_of(g))] = name_
        elif g["kind"] == "output":
            q = ms[0]
            vals = [v for v in q["in_vals"] if v != "INPUT"]
            if q["ins"].count("INPUT") != 0:
                raise Unsupported("output conv reads INPUT")
            src = tensor_for(vals, "output pass")
            w = conv_weights(ms, vals, [[4]])[:3] * np.array(q["scale"], dtype=np.float32)[:, None, None, None]
            if np.abs(conv_weights(ms, vals, [[4]])[3]).max() > 1e-6:
                raise Unsupported("output pass: alpha has weights")
            b.conv(src, "res", w.astype(np.float32), None, in_act=q["in_act"])
            b.base2x("in", "base", "bicubic")
            b.add("base", "res", "out", act="clamp01")
            return b, "out"
    raise Unsupported("no output pass")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("hlsl")
    ap.add_argument("out")
    ap.add_argument("--name", help="model name (default: the output file name)")
    ap.add_argument("--check", metavar="IMAGE", help="compare with a literal replay of the passes on this image")
    a = ap.parse_args()

    with open(a.hlsl, encoding="utf-8") as f:
        text = f.read()
    try:
        header, passes = split_passes(text)
        parsed = [parse_pass(p) for p in passes]
        name = a.name or os.path.splitext(os.path.basename(a.out))[0]
        desc = " ".join(c for c in header["comments"] if c)
        b, out = build(header, passes, parsed, name, desc)
    except Unsupported as e:
        sys.exit(f"{a.hlsl}: cannot convert: {e}")
    b.save(a.out, out)
    meta, w = vnm.load(a.out)
    print(f"{a.out}: {len(meta['ops'])} ops, {w.size} floats, receptive radius {vnm.receptive_radius(meta)}")

    if a.check:
        x = vnm.load_rgb(a.check)
        ref = replay(passes, parsed, x)
        got = vnm.run_numpy(meta, w, x)
        err = np.abs(ref - got)
        print(f"graph vs pass replay: max abs err {err.max():.2e}")
        if err.max() > 1e-4:
            sys.exit(1)


if __name__ == "__main__":
    main()
