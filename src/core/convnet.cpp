// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "convnet.h"

#include <QByteArray>

#include <algorithm>
#include <charconv>
#include <cstdlib>

namespace kup
{

// Locale independent float literal (std::to_string follows LC_NUMERIC: "0,5").
static std::string glslFloat(float f)
{
    char buf[64];
    auto res = std::to_chars(buf, buf + sizeof(buf), f, std::chars_format::scientific);
    return std::string(buf, res.ptr);
}

static std::string actCode(Act act, float alpha, const std::string &v)
{
    switch (act) {
    case Act::None:
        return "";
    case Act::Relu:
        return v + " = max(" + v + ", vec4(0.0));\n";
    case Act::LRelu:
        return v + " = max(" + v + ", " + v + " * " + glslFloat(alpha) + ");\n";
    case Act::Silu:
        return v + " = " + v + " / (vec4(1.0) + exp(-" + v + "));\n";
    case Act::Clamp01:
        return v + " = clamp(" + v + ", vec4(0.0), vec4(1.0));\n";
    case Act::MPSilu:
        return v + " = " + v + " * (1.7871897220611572 / (vec4(1.0) + exp(-" + v + ")));\n";
    case Act::PRelu:
        break; // per channel: written by buildConv()
    }
    return "";
}

static int envInt(const char *name, int def)
{
    const QByteArray v = qgetenv(name);
    bool ok = false;
    const int i = v.toInt(&ok);
    return ok && i > 0 ? i : def;
}

ConvNet::State::~State()
{
    for (auto &[name, tex] : textures) {
        glDeleteTextures(1, &tex);
    }
}

std::unique_ptr<ConvNet> ConvNet::create(const Model &model, QString *error)
{
    auto net = std::unique_ptr<ConvNet>(new ConvNet);
    net->m_model = model;
    if (!net->build(error)) {
        return nullptr;
    }
    return net;
}

ConvNet::~ConvNet()
{
    for (Exec &e : m_execs) {
        glDeleteProgram(e.program);
        if (e.weights) {
            glDeleteBuffers(1, &e.weights);
        }
        if (e.bias) {
            glDeleteBuffers(1, &e.bias);
        }
    }
}

int ConvNet::outputChannels() const
{
    return m_tensors.at(m_model.output).channels;
}

bool ConvNet::build(QString *error)
{
    m_inputChannels = m_model.inputChannels;
    m_tensors[m_model.input] = Tensor{m_inputChannels, false};
    std::map<std::string, int> radius; // in input pixels
    radius[m_model.input] = 0;

    auto need = [&](const std::string &name) -> const Tensor * {
        auto it = m_tensors.find(name);
        if (it == m_tensors.end()) {
            if (error) {
                *error = QStringLiteral("model uses undefined tensor ") + QString::fromStdString(name);
            }
            return nullptr;
        }
        return &it->second;
    };

    for (const Op &op : m_model.ops) {
        Exec e;
        e.op = &op;
        const Tensor *in = need(op.in);
        if (!in) {
            return false;
        }
        std::string src;
        switch (op.type) {
        case Op::Type::Conv: {
            if (in->channels != op.cin) {
                if (error) {
                    *error = QStringLiteral("conv input mismatch at ") + QString::fromStdString(op.out);
                }
                return false;
            }
            m_tensors[op.out] = Tensor{op.cout, in->hr};
            e.grow = (op.k / 2) * op.dil;
            e.hrIn = in->hr;
            radius[op.out] = radius[op.in] + (in->hr ? (e.grow + 1) / 2 : e.grow);
            if (!buildConv(e, error)) {
                return false;
            }
            break;
        }
        case Op::Type::Add: {
            const Tensor *b = need(op.in2);
            if (!b) {
                return false;
            }
            if (b->channels != in->channels || b->hr != in->hr) {
                if (error) {
                    *error = QStringLiteral("add shape mismatch at ") + QString::fromStdString(op.out);
                }
                return false;
            }
            m_tensors[op.out] = *in;
            radius[op.out] = std::max(radius[op.in], radius[op.in2]);
            e.blocks = in->layers();
            e.hrIn = in->hr;
            src = computeHeader()
                + "layout(binding = 0) uniform highp sampler2DArray u_a;\n"
                  "layout(binding = 1) uniform highp sampler2DArray u_b;\n"
                  "layout(rgba16f, binding = 0) writeonly uniform highp image2DArray u_dst;\n"
                  "uniform ivec4 u_rect;\n"
                  "void main() {\n"
                  "  ivec2 p = u_rect.xy + ivec2(gl_GlobalInvocationID.xy);\n"
                  "  if (p.x >= u_rect.x + u_rect.z || p.y >= u_rect.y + u_rect.w) return;\n"
                  "  int l = int(gl_WorkGroupID.z);\n"
                  "  vec4 v = texelFetch(u_a, ivec3(p, l), 0) * "
                + glslFloat(op.wa) + " + texelFetch(u_b, ivec3(p, l), 0) * " + glslFloat(op.wb) + ";\n"
                + (op.clip > 0 ? "  v = clamp(v, vec4(-" + glslFloat(op.clip) + "), vec4(" + glslFloat(op.clip) + "));\n" : std::string())
                + actCode(op.act, op.alpha, "v") + "  imageStore(u_dst, ivec3(p, l), v);\n}\n";
            break;
        }
        case Op::Type::RmsNorm: {
            m_tensors[op.out] = *in;
            radius[op.out] = radius[op.in];
            e.blocks = 1;
            e.hrIn = in->hr;
            const int n = op.cin > 0 ? op.cin : in->channels;
            src = computeHeader()
                + "layout(binding = 0) uniform highp sampler2DArray u_src;\n"
                  "layout(rgba16f, binding = 0) writeonly uniform highp image2DArray u_dst;\n"
                  "uniform ivec4 u_rect;\n"
                  "const int L = "
                + std::to_string(in->layers()) + ";\n"
                + "void main() {\n"
                  "  ivec2 p = u_rect.xy + ivec2(gl_GlobalInvocationID.xy);\n"
                  "  if (p.x >= u_rect.x + u_rect.z || p.y >= u_rect.y + u_rect.w) return;\n"
                  "  float ss = 0.0;\n"
                  "  for (int l = 0; l < L; ++l) { vec4 v = texelFetch(u_src, ivec3(p, l), 0); ss += dot(v, v); }\n"
                  "  float inv = 1.0 / ("
                + glslFloat(op.eps) + " + sqrt(ss / " + glslFloat(float(n)) + "));\n"
                + "  for (int l = 0; l < L; ++l) imageStore(u_dst, ivec3(p, l), texelFetch(u_src, ivec3(p, l), 0) * inv);\n}\n";
            break;
        }
        case Op::Type::D2S: {
            if (in->hr || in->channels % 4) {
                if (error) {
                    *error = QStringLiteral("bad d2s input");
                }
                return false;
            }
            const int co = in->channels / 4;
            m_tensors[op.out] = Tensor{co, true};
            radius[op.out] = radius[op.in];
            e.blocks = (co + 3) / 4;
            src = computeHeader()
                + "layout(binding = 0) uniform highp sampler2DArray u_src;\n"
                  "layout(rgba16f, binding = 0) writeonly uniform highp image2DArray u_dst;\n"
                  "uniform ivec4 u_rect;\n"
                  "const int CO = "
                + std::to_string(co) + ";\n"
                + "float fetchCh(ivec2 q, int c) {\n"
                  "  vec4 t = texelFetch(u_src, ivec3(q, c / 4), 0);\n"
                  "  int k = c - (c / 4) * 4;\n"
                  "  return k == 0 ? t.x : k == 1 ? t.y : k == 2 ? t.z : t.w;\n"
                  "}\n"
                  "void main() {\n"
                  "  ivec2 p = u_rect.xy + ivec2(gl_GlobalInvocationID.xy);\n"
                  "  if (p.x >= u_rect.x + u_rect.z || p.y >= u_rect.y + u_rect.w) return;\n"
                  "  int l = int(gl_WorkGroupID.z);\n"
                  "  ivec2 q = p / 2;\n"
                  "  int s = (p.y - q.y * 2) * 2 + (p.x - q.x * 2);\n"
                  "  vec4 v = vec4(0.0);\n"
                  "  for (int r = 0; r < 4; ++r) {\n"
                  "    int c = l * 4 + r;\n"
                  "    if (c >= CO) break;\n"
                + (op.dcr ? "    v[r] = fetchCh(q, s * CO + c);\n" : "    v[r] = fetchCh(q, c * 4 + s);\n") + "  }\n"
                + actCode(op.act, op.alpha, "v") + "  imageStore(u_dst, ivec3(p, l), v);\n}\n";
            break;
        }
        case Op::Type::Base2x: {
            if (in->hr) {
                if (error) {
                    *error = QStringLiteral("base2x needs a low-res input");
                }
                return false;
            }
            m_tensors[op.out] = Tensor{in->channels, true};
            e.grow = op.kind == "nearest" ? 0 : op.kind == "bilinear" ? 1 : op.kind == "blurbilinear" || op.kind == "bicubic" ? 2 : 3;
            radius[op.out] = radius[op.in] + e.grow;
            e.blocks = in->layers();
            src = computeHeader()
                + "layout(binding = 0) uniform highp sampler2DArray u_src;\n"
                  "layout(rgba16f, binding = 0) writeonly uniform highp image2DArray u_dst;\n"
                  "uniform ivec4 u_rect;\n"
                  "uniform ivec2 u_size; // low-res size\n"
                  "int L;\n"
                  "vec4 I(int row, int col) {\n"
                  "  return texelFetch(u_src, ivec3(clamp(col, 0, u_size.x - 1), clamp(row, 0, u_size.y - 1), L), 0);\n"
                  "}\n";
            if (op.kind == "blurbilinear") {
                src += "vec4 S(int r, int c) {\n" // [.25 .5 .25]^2 blur with edge clamp
                       "  r = clamp(r, 0, u_size.y - 1); c = clamp(c, 0, u_size.x - 1);\n"
                       "  vec4 a = I(r-1,c-1)*0.25 + I(r-1,c)*0.5 + I(r-1,c+1)*0.25;\n"
                       "  vec4 b = I(r,c-1)*0.25 + I(r,c)*0.5 + I(r,c+1)*0.25;\n"
                       "  vec4 d = I(r+1,c-1)*0.25 + I(r+1,c)*0.5 + I(r+1,c+1)*0.25;\n"
                       "  return a*0.25 + b*0.5 + d*0.25;\n"
                       "}\n";
            } else {
                src += "vec4 S(int r, int c) { return I(r, c); }\n";
            }
            // pixel-centre bilinear 2x with edge clamp: hr pixel (x,y) samples lr at (x+.5)/2-.5
            src += "vec4 bil(ivec2 h) {\n"
                   "  h = clamp(h, ivec2(0), u_size * 2 - 1);\n"
                   "  float ur = (float(h.y) + 0.5) * 0.5, uq = (float(h.x) + 0.5) * 0.5;\n"
                   "  int ir = int(floor(ur - 0.5)), iq = int(floor(uq - 0.5));\n"
                   "  float tx = ur - (float(ir) + 0.5), ty = uq - (float(iq) + 0.5);\n"
                   "  vec4 sa = S(ir, iq), sb = S(ir + 1, iq), sc = S(ir, iq + 1), sd = S(ir + 1, iq + 1);\n"
                   "  return sa*(1.0-tx)*(1.0-ty) + sb*tx*(1.0-ty) + sc*(1.0-tx)*ty + sd*tx*ty;\n"
                   "}\n";
            src += "void main() {\n"
                   "  ivec2 p = u_rect.xy + ivec2(gl_GlobalInvocationID.xy);\n"
                   "  if (p.x >= u_rect.x + u_rect.z || p.y >= u_rect.y + u_rect.w) return;\n"
                   "  L = int(gl_WorkGroupID.z);\n";
            if (op.kind == "nearest") {
                src += "  vec4 v = I(p.y / 2, p.x / 2);\n";
            } else if (op.kind == "bicubic") {
                // Keys cubic, a = -0.75 (PyTorch/OpenCV bicubic), half-pixel
                // centres, edge clamp: 2x phases at 0.75 and 0.25
                src += "  const float W[8] = float[8](-0.03515625, 0.26171875, 0.87890625, -0.10546875,\n"
                       "                              -0.10546875, 0.87890625, 0.26171875, -0.03515625);\n"
                       "  int qx = p.x & 1, qy = p.y & 1;\n"
                       "  int mx = (p.x >> 1) + (qx == 0 ? -2 : -1), my = (p.y >> 1) + (qy == 0 ? -2 : -1);\n"
                       "  vec4 v = vec4(0.0);\n"
                       "  for (int j = 0; j < 4; ++j) {\n"
                       "    vec4 row = vec4(0.0);\n"
                       "    for (int i = 0; i < 4; ++i) row += W[qx * 4 + i] * I(my + j, mx + i);\n"
                       "    v += W[qy * 4 + j] * row;\n"
                       "  }\n";
            } else if (op.kind == "edi") {
                // Port of nene2x upscale_edi_2x_np ("x" there is the row axis)
                src += "  float ur = (float(p.y) + 0.5) * 0.5, uq = (float(p.x) + 0.5) * 0.5;\n"
                       "  int ir = int(floor(ur - 0.5)), iq = int(floor(uq - 0.5));\n"
                       "  float tx = ur - (float(ir) + 0.5), ty = uq - (float(iq) + 0.5);\n"
                       "  vec4 sa = I(ir, iq), sb = I(ir + 1, iq), sc = I(ir, iq + 1), sd = I(ir + 1, iq + 1);\n"
                       "  vec4 dd = clamp((abs(sc - sb) - abs(sd - sa)) * 8.0, -1.0, 1.0) * 0.5 + 0.5;\n"
                       "  vec4 ibs = (tx + ty < 1.0) ? sc*ty + sb*tx + sa*(1.0 - (tx + ty))\n"
                       "                             : sc*(1.0-tx) + sb*(1.0-ty) + sd*(1.0 - ((1.0-tx) + (1.0-ty)));\n"
                       "  vec4 ifs = (tx > ty) ? sa*(1.0-tx) + sd*ty + sb*(1.0 - ((1.0-tx) + ty))\n"
                       "                       : sa*(1.0-ty) + sd*tx + sc*(1.0 - (tx + (1.0-ty)));\n"
                       "  vec4 bl = sa*(1.0-tx)*(1.0-ty) + sb*tx*(1.0-ty) + sc*(1.0-tx)*ty + sd*tx*ty;\n"
                       "  vec4 edi = mix(ibs, ifs, vec4(greaterThan(roundEven(dd), vec4(0.5))));\n"
                       "  vec4 mixf = abs(dd - 0.5) * 2.0;\n"
                       "  vec4 v = (1.0 - mixf) * bl + mixf * edi;\n"
                       "  const float ks = 0.5;\n"
                       "  v += bil(p) * (-ks / 3.0 + ks) + (bil(p + ivec2(-2, 0)) + bil(p + ivec2(0, -2))\n"
                       "        + bil(p + ivec2(2, 0)) + bil(p + ivec2(0, 2))) * (-ks / 6.0);\n";
            } else {
                src += "  vec4 v = bil(p);\n";
            }
            src += "  imageStore(u_dst, ivec3(p, L), v);\n}\n";
            break;
        }
        }
        if (op.type != Op::Type::Conv) {
            e.program = compileCompute(src, error);
            if (!e.program) {
                return false;
            }
            e.uRect = glGetUniformLocation(e.program, "u_rect");
            e.uSize = glGetUniformLocation(e.program, "u_size");
        }
        m_execs.push_back(std::move(e));
    }
    auto out = m_tensors.find(m_model.output);
    if (out == m_tensors.end() || !out->second.hr) {
        if (error) {
            *error = QStringLiteral("model output must be a 2x tensor");
        }
        return false;
    }
    m_radius = radius[m_model.output];
    return true;
}

bool ConvNet::buildConv(Exec &e, QString *error)
{
    const Op &op = *e.op;
    const int IS = (op.cin + 3) / 4;
    const int OS = (op.cout + 3) / 4;
    const int KK = op.k * op.k;
    const int OB = std::min(OS, envInt("KUP_CONV_OB", IS >= 24 ? 4 : 8)); // wide layers: register pressure
    const int NB = (OS + OB - 1) / OB;
    const int OSpad = NB * OB;
    const int cg = op.cin / op.groups;
    const int og = op.cout / op.groups;
    e.outBlock = OB;
    e.blocks = NB;

    // W[((o*IS + i)*KK + t)*4 + j][r] = weight(out 4o+r, in 4i+j, tap t)
    std::vector<float> w(size_t(OSpad) * IS * KK * 16, 0.f);
    const float *src = m_model.weights.data() + op.wOff;
    for (int oc = 0; oc < op.cout; ++oc) {
        const int g = oc / og;
        for (int icg = 0; icg < cg; ++icg) {
            const int ic = g * cg + icg;
            for (int t = 0; t < KK; ++t) {
                const float val = src[(size_t(oc) * cg + icg) * KK + t];
                const size_t idx = ((size_t(oc / 4) * IS + ic / 4) * KK + t) * 16 + (ic % 4) * 4 + (oc % 4);
                w[idx] = val;
            }
        }
    }
    // biases, then (prelu) the slopes
    std::vector<float> b(size_t(OSpad) * 4 * (op.act == Act::PRelu ? 2 : 1), 0.f);
    if (op.bOff >= 0) {
        std::copy_n(m_model.weights.data() + op.bOff, op.cout, b.begin());
    }
    if (op.act == Act::PRelu) {
        std::copy_n(m_model.weights.data() + op.alphaOff, op.cout, b.begin() + OSpad * 4);
    }
    // input layer range with non-zero weights per output block (grouped convs)
    for (int blk = 0; blk < NB; ++blk) {
        const int c0 = blk * OB * 4;
        const int c1 = std::min(op.cout, (blk + 1) * OB * 4) - 1;
        const int g0 = c0 / og, g1 = c1 / og;
        e.ilo.push_back((g0 * cg) / 4);
        e.ihi.push_back(((g1 + 1) * cg + 3) / 4);
    }

    glGenBuffers(1, &e.weights);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, e.weights);
    glBufferData(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(w.size() * sizeof(float)), w.data(), GL_STATIC_DRAW);
    glGenBuffers(1, &e.bias);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, e.bias);
    glBufferData(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(b.size() * sizeof(float)), b.data(), GL_STATIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    m_weightBytes += qint64((w.size() + b.size()) * sizeof(float));

    std::string s = computeHeader();
    s += "layout(binding = 0) uniform highp sampler2DArray u_src;\n"
         "layout(rgba16f, binding = 0) writeonly uniform highp image2DArray u_dst;\n"
         "layout(std430, binding = 0) readonly buffer WBuf { vec4 W[]; };\n"
         "layout(std430, binding = 1) readonly buffer BBuf { vec4 B[]; };\n"
         "uniform ivec4 u_rect;\n"
         "uniform ivec2 u_size;\n";
    s += "uniform int u_ilo[" + std::to_string(NB) + "];\n";
    s += "uniform int u_ihi[" + std::to_string(NB) + "];\n";
    s += "const int IS = " + std::to_string(IS) + ", KK = " + std::to_string(KK) + ", K = " + std::to_string(op.k)
        + ", R = " + std::to_string(op.k / 2) + ", DIL = " + std::to_string(op.dil) + ", OS = " + std::to_string(OS)
        + ";\n";
    s += "void main() {\n"
         "  ivec2 p = u_rect.xy + ivec2(gl_GlobalInvocationID.xy);\n"
         "  if (p.x >= u_rect.x + u_rect.z || p.y >= u_rect.y + u_rect.w) return;\n"
         "  int blk = int(gl_WorkGroupID.z);\n"
         "  int o0 = blk * "
        + std::to_string(OB) + ";\n";
    for (int j = 0; j < OB; ++j) {
        s += "  vec4 a" + std::to_string(j) + " = B[o0 + " + std::to_string(j) + "];\n";
    }
    s += "  int ilo = u_ilo[blk], ihi = u_ihi[blk];\n"
         "  for (int ky = 0; ky < K; ++ky) {\n"
         "    for (int kx = 0; kx < K; ++kx) {\n"
         "      ivec2 q = p + ivec2(kx - R, ky - R) * DIL;\n";
    if (op.pad == Pad::Zero) {
        s += "      if (q.x < 0 || q.y < 0 || q.x >= u_size.x || q.y >= u_size.y) continue;\n";
    } else {
        s += "      q = clamp(q, ivec2(0), u_size - 1);\n";
    }
    s += "      int t = ky * K + kx;\n"
         "      for (int i = ilo; i < ihi; ++i) {\n"
         "        vec4 v = texelFetch(u_src, ivec3(q, i), 0);\n";
    s += "        " + actCode(op.inAct, op.alpha, "v");
    s += "        int b = ((o0 * IS + i) * KK + t) * 4;\n";
    for (int j = 0; j < OB; ++j) {
        if (j) {
            s += "        b += IS * KK * 4;\n";
        }
        s += "        a" + std::to_string(j) + " += mat4(W[b], W[b + 1], W[b + 2], W[b + 3]) * v;\n";
    }
    s += "      }\n    }\n  }\n";
    for (int j = 0; j < OB; ++j) {
        const std::string a = "a" + std::to_string(j);
        if (op.act == Act::PRelu) {
            s += "  " + a + " = max(" + a + ", vec4(0.0)) + min(" + a + ", vec4(0.0)) * B[" + std::to_string(OSpad) + " + o0 + "
                + std::to_string(j) + "];\n";
        } else {
            s += actCode(op.act, op.alpha, a);
        }
        s += "  if (o0 + " + std::to_string(j) + " < OS) imageStore(u_dst, ivec3(p, o0 + " + std::to_string(j) + "), " + a
            + ");\n";
    }
    s += "}\n";

    e.program = compileCompute(s, error);
    if (!e.program) {
        return false;
    }
    e.uRect = glGetUniformLocation(e.program, "u_rect");
    e.uSize = glGetUniformLocation(e.program, "u_size");
    e.uIlo = glGetUniformLocation(e.program, "u_ilo");
    e.uIhi = glGetUniformLocation(e.program, "u_ihi");
    return true;
}

std::unique_ptr<ConvNet::State> ConvNet::createState(const QSize &lr) const
{
    auto st = std::make_unique<State>();
    st->lr = lr;
    for (const auto &[name, t] : m_tensors) {
        const int w = t.hr ? lr.width() * 2 : lr.width();
        const int h = t.hr ? lr.height() * 2 : lr.height();
        st->textures[name] = createTextureArray(GL_RGBA16F, w, h, t.layers());
    }
    return st;
}

qint64 ConvNet::stateBytes(const State &state) const
{
    qint64 sum = 0;
    for (const auto &[name, t] : m_tensors) {
        const int scale = t.hr ? 2 : 1;
        sum += textureBytes(8, state.lr.width() * scale, state.lr.height() * scale, t.layers());
    }
    return sum;
}

GLuint ConvNet::inputTexture(const State &state) const
{
    return state.textures.at(m_model.input);
}

GLuint ConvNet::outputTexture(const State &state) const
{
    return state.textures.at(m_model.output);
}

QRect ConvNet::run(State &state, const QRect &dirtyIn) const
{
    const QRect lrBounds(QPoint(0, 0), state.lr);
    const QRect hrBounds(QPoint(0, 0), state.lr * 2);
    std::map<std::string, QRect> dirty;
    dirty[m_model.input] = state.valid ? (dirtyIn & lrBounds) : lrBounds;
    state.valid = true;

    for (const Exec &e : m_execs) {
        const Op &op = *e.op;
        const QRect in = dirty[op.in];
        QRect out;
        const QRect &bounds = e.hrIn ? hrBounds : lrBounds;
        switch (op.type) {
        case Op::Type::Conv:
            out = in.isEmpty() ? QRect() : in.adjusted(-e.grow, -e.grow, e.grow, e.grow) & bounds;
            break;
        case Op::Type::RmsNorm:
            out = in;
            break;
        case Op::Type::Add: {
            const QRect b = dirty[op.in2];
            out = in.isEmpty() ? b : b.isEmpty() ? in : (in | b);
            break;
        }
        case Op::Type::D2S:
            out = in.isEmpty() ? QRect() : QRect(in.topLeft() * 2, in.size() * 2);
            break;
        case Op::Type::Base2x: {
            const QRect g = in.isEmpty() ? QRect() : in.adjusted(-e.grow, -e.grow, e.grow, e.grow) & lrBounds;
            out = g.isEmpty() ? QRect() : QRect(g.topLeft() * 2, g.size() * 2);
            break;
        }
        }
        dirty[op.out] = out;
        if (out.isEmpty()) {
            continue;
        }

        glUseProgram(e.program);
        glUniform4i(e.uRect, out.x(), out.y(), out.width(), out.height());
        if (e.uSize >= 0) {
            const QSize size = e.hrIn ? state.lr * 2 : state.lr;
            glUniform2i(e.uSize, size.width(), size.height());
        }
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D_ARRAY, state.textures.at(op.in));
        if (op.type == Op::Type::Add) {
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D_ARRAY, state.textures.at(op.in2));
        }
        glBindImageTexture(0, state.textures.at(op.out), 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA16F);
        if (op.type == Op::Type::Conv) {
            glUniform1iv(e.uIlo, GLsizei(e.ilo.size()), e.ilo.data());
            glUniform1iv(e.uIhi, GLsizei(e.ihi.size()), e.ihi.data());
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, e.weights);
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, e.bias);
        }
        dispatch(out, e.blocks);
        barrier();
    }
    return dirty[m_model.output] & hrBounds;
}

} // namespace kup
