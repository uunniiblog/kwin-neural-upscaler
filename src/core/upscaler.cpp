// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "upscaler.h"

#include <array>
#include <cmath>

namespace kup
{

using Mat3 = std::array<float, 9>; // row-major

static Mat3 rgbToYuv(ColorMode mode)
{
    double kr = 0.2126, kb = 0.0722;
    switch (mode) {
    case ColorMode::YCgCo:
        return {0.25f, 0.5f, 0.25f, -0.25f, 0.5f, -0.25f, 0.5f, 0.f, -0.5f};
    case ColorMode::YCbCr601:
        kr = 0.299;
        kb = 0.114;
        break;
    case ColorMode::YCbCr709:
    case ColorMode::Rgb:
        break;
    }
    const double kg = 1.0 - kr - kb;
    const double cbs = 2.0 * (1.0 - kb), crs = 2.0 * (1.0 - kr);
    return {float(kr), float(kg), float(kb), float(-kr / cbs), float(-kg / cbs), float((1.0 - kb) / cbs),
            float((1.0 - kr) / crs), float(-kg / crs), float(-kb / crs)};
}

static Mat3 inverse(const Mat3 &m)
{
    const double a = m[0], b = m[1], c = m[2], d = m[3], e = m[4], f = m[5], g = m[6], h = m[7], i = m[8];
    const double A = e * i - f * h, B = -(d * i - f * g), C = d * h - e * g;
    const double det = a * A + b * B + c * C;
    return {float(A / det), float(-(b * i - c * h) / det), float((b * f - c * e) / det),
            float(B / det), float((a * i - c * g) / det), float(-(a * f - c * d) / det),
            float(C / det), float(-(a * h - b * g) / det), float((a * e - b * d) / det)};
}

Upscaler::Stage::~Stage()
{
    states.clear();
    if (chroma) {
        glDeleteTextures(1, &chroma);
    }
    if (rgb) {
        glDeleteTextures(1, &rgb);
    }
}

std::unique_ptr<Upscaler> Upscaler::create(std::shared_ptr<const ConvNet> net, const Model &model,
                                           const UpscalerConfig &config, QString *error)
{
    auto up = std::unique_ptr<Upscaler>(new Upscaler);
    up->m_net = std::move(net);
    up->m_color = model.color;
    up->m_config = config;
    if (!up->m_net) {
        up->m_config.maxStages = 0; // plain resampling, no network
    }
    up->m_perChannel = config.perChannel && model.color != ColorMode::Rgb;
    if (!up->init(error)) {
        return nullptr;
    }
    return up;
}

Upscaler::~Upscaler()
{
    releaseTargets();
    glDeleteProgram(m_extract);
    glDeleteProgram(m_merge);
    glDeleteProgram(m_resampleH);
    glDeleteProgram(m_resampleV);
    glDeleteProgram(m_crt);
    glDeleteProgram(m_deband);
}

void Upscaler::releaseTargets()
{
    m_stages.clear();
    if (m_debanded) {
        glDeleteTextures(1, &m_debanded);
        m_debanded = 0;
    }
    if (m_tmp) {
        glDeleteTextures(1, &m_tmp);
        m_tmp = 0;
    }
    if (m_output) {
        glDeleteTextures(1, &m_output);
        m_output = 0;
    }
}

bool Upscaler::init(QString *error)
{
    const bool rgbModel = m_color == ColorMode::Rgb;
    // ---- extract: input RGB -> network input plane(s) (+ chroma)
    std::string s = computeHeader();
    s += "layout(binding = 0) uniform highp sampler2D u_in;\n"
         "uniform ivec4 u_rect;\n"
         "uniform ivec2 u_size;\n"
         "uniform int u_flip;\n"
         "uniform mat3 u_m;\n";
    if (rgbModel) {
        s += "layout(rgba16f, binding = 0) writeonly uniform highp image2DArray u_t0;\n";
    } else if (m_perChannel) {
        s += "layout(rgba16f, binding = 0) writeonly uniform highp image2DArray u_t0;\n"
             "layout(rgba16f, binding = 1) writeonly uniform highp image2DArray u_t1;\n"
             "layout(rgba16f, binding = 2) writeonly uniform highp image2DArray u_t2;\n";
    } else {
        s += "layout(rgba16f, binding = 0) writeonly uniform highp image2DArray u_t0;\n"
             "layout(rgba16f, binding = 1) writeonly uniform highp image2D u_chroma;\n";
    }
    s += "void main() {\n"
         "  ivec2 p = u_rect.xy + ivec2(gl_GlobalInvocationID.xy);\n"
         "  if (p.x >= u_rect.x + u_rect.z || p.y >= u_rect.y + u_rect.w) return;\n"
         "  ivec2 q = ivec2(p.x, u_flip != 0 ? u_size.y - 1 - p.y : p.y);\n"
         "  vec3 c = clamp(texelFetch(u_in, q, 0).rgb, 0.0, 1.0);\n";
    if (rgbModel) {
        s += "  imageStore(u_t0, ivec3(p, 0), vec4(c, 0.0));\n";
    } else if (m_perChannel) {
        s += "  imageStore(u_t0, ivec3(p, 0), vec4(c.r, 0.0, 0.0, 0.0));\n"
             "  imageStore(u_t1, ivec3(p, 0), vec4(c.g, 0.0, 0.0, 0.0));\n"
             "  imageStore(u_t2, ivec3(p, 0), vec4(c.b, 0.0, 0.0, 0.0));\n";
    } else {
        s += "  vec3 y = u_m * c;\n"
             "  imageStore(u_t0, ivec3(p, 0), vec4(y.x, 0.0, 0.0, 0.0));\n"
             "  imageStore(u_chroma, p, vec4(y.yz, 0.0, 1.0));\n";
    }
    s += "}\n";
    if (!(m_extract = compileCompute(s, error))) {
        return false;
    }

    // ---- merge: network output(s) (+ chroma) -> RGBA16F at 2x
    s = computeHeader();
    s += "layout(binding = 0) uniform highp sampler2DArray u_n0;\n"
         "layout(rgba16f, binding = 0) writeonly uniform highp image2D u_dst;\n"
         "uniform ivec4 u_rect;\n"
         "uniform ivec2 u_size; // low-res size\n"
         "uniform mat3 u_minv;\n";
    if (m_perChannel) {
        s += "layout(binding = 1) uniform highp sampler2DArray u_n1;\n"
             "layout(binding = 2) uniform highp sampler2DArray u_n2;\n";
    } else if (!rgbModel) {
        s += "layout(binding = 1) uniform highp sampler2D u_chroma;\n"
             "vec2 C(int r, int c) { return texelFetch(u_chroma, ivec2(clamp(c, 0, u_size.x - 1), clamp(r, 0, u_size.y - 1)), 0).xy; }\n"
             "vec2 bilC(ivec2 h) {\n"
             "  float ur = (float(h.y) + 0.5) * 0.5, uq = (float(h.x) + 0.5) * 0.5;\n"
             "  int ir = int(floor(ur - 0.5)), iq = int(floor(uq - 0.5));\n"
             "  float tx = ur - (float(ir) + 0.5), ty = uq - (float(iq) + 0.5);\n"
             "  return C(ir, iq)*(1.0-tx)*(1.0-ty) + C(ir+1, iq)*tx*(1.0-ty) + C(ir, iq+1)*(1.0-tx)*ty + C(ir+1, iq+1)*tx*ty;\n"
             "}\n";
    }
    s += "void main() {\n"
         "  ivec2 p = u_rect.xy + ivec2(gl_GlobalInvocationID.xy);\n"
         "  if (p.x >= u_rect.x + u_rect.z || p.y >= u_rect.y + u_rect.w) return;\n";
    if (rgbModel) {
        s += "  vec3 c = texelFetch(u_n0, ivec3(p, 0), 0).rgb;\n";
    } else if (m_perChannel) {
        s += "  vec3 c = vec3(texelFetch(u_n0, ivec3(p, 0), 0).r, texelFetch(u_n1, ivec3(p, 0), 0).r,\n"
             "                texelFetch(u_n2, ivec3(p, 0), 0).r);\n";
    } else {
        s += "  vec3 c = u_minv * vec3(texelFetch(u_n0, ivec3(p, 0), 0).r, bilC(p));\n";
    }
    s += "  imageStore(u_dst, p, vec4(clamp(c, 0.0, 1.0), 1.0));\n}\n";
    if (!(m_merge = compileCompute(s, error))) {
        return false;
    }

    // ---- separable resampling
    const std::string kernel =
        "uniform int u_filter; // 0 lanczos3, 1 bilinear, 2 nearest, 3 catmull-rom, 4 sharp pixels\n"
        "uniform int u_antiring;\n"
        "uniform int u_linear;\n"
        "vec3 toLinear(vec3 c) {\n"
        "  return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c));\n"
        "}\n"
        "vec3 toSrgb(vec3 c) {\n"
        "  c = max(c, vec3(0.0));\n"
        "  return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), c));\n"
        "}\n"
        "float kern(float x) {\n"
        "  x = abs(x);\n"
        "  if (u_filter == 1) return max(0.0, 1.0 - x);\n"
        "  if (u_filter == 3) {\n"
        "    if (x < 1.0) return (1.5 * x - 2.5) * x * x + 1.0;\n"
        "    if (x < 2.0) return ((-0.5 * x + 2.5) * x - 4.0) * x + 2.0;\n"
        "    return 0.0;\n"
        "  }\n"
        "  if (x < 1e-5) return 1.0;\n"
        "  if (x >= 3.0) return 0.0;\n"
        "  float px = 3.14159265358979 * x;\n"
        "  return 3.0 * sin(px) * sin(px / 3.0) / (px * px);\n"
        "}\n"
        "uniform float u_ratio; // src / dst along the filtered axis\n"
        "uniform float u_support;\n";
    const std::string common = computeHeader() + "layout(binding = 0) uniform highp sampler2D u_src;\n"
                                                 "uniform ivec4 u_rect;\n"
                                                 "uniform ivec2 u_srcSize;\n"
                                                 "uniform ivec2 u_dstSize;\n"
                                                 "uniform int u_flip;\n"
        + kernel
        + "vec4 filt(ivec2 p, bool horiz) {\n"
          "  int n = horiz ? u_srcSize.x : u_srcSize.y;\n"
          "  float pos = (float(horiz ? p.x : p.y) + 0.5) * u_ratio - 0.5;\n"
          "  if (u_filter == 4) {\n"
          // Sharp bilinear: as if enlarged with nearest by floor(scale),
          // then bilinear for the rest. Each source pixel keeps a solid
          // core, only the band at its border is blended.
          "    float texel = pos + 0.5;\n"
          "    float pre = max(floor(1.0 / u_ratio), 1.0);\n"
          "    float tf = floor(texel);\n"
          "    float d = texel - tf - 0.5;\n"
          "    float r = 0.5 - 0.5 / pre;\n"
          "    float m = tf + (d - clamp(d, -r, r)) * pre; // sample centre, pixel i at i\n"
          "    int i = int(floor(m));\n"
          "    float t = m - float(i);\n"
          "    vec4 a = fetch(horiz ? ivec2(clamp(i, 0, n - 1), p.y) : ivec2(p.x, clamp(i, 0, n - 1)));\n"
          "    vec4 b = fetch(horiz ? ivec2(clamp(i + 1, 0, n - 1), p.y) : ivec2(p.x, clamp(i + 1, 0, n - 1)));\n"
          "    return mix(a, b, t);\n"
          "  }\n"
          "  if (u_filter == 2) {\n"
          "    int i = clamp(int(floor(pos + 0.5)), 0, n - 1);\n"
          "    return fetch(horiz ? ivec2(i, p.y) : ivec2(p.x, i));\n"
          "  }\n"
          "  float sc = max(u_ratio, 1.0);\n"
          "  float rad = u_support * sc;\n"
          "  int i0 = int(ceil(pos - rad)), i1 = int(floor(pos + rad));\n"
          "  vec4 acc = vec4(0.0); float wsum = 0.0;\n"
          "  vec4 lo = vec4(1e9), hi = vec4(-1e9);\n"
          "  for (int i = i0; i <= i1; ++i) {\n"
          "    float d = (float(i) - pos) / sc;\n"
          "    float w = kern(d);\n"
          "    int j = clamp(i, 0, n - 1);\n"
          "    vec4 v = fetch(horiz ? ivec2(j, p.y) : ivec2(p.x, j));\n"
          "    acc += w * v;\n"
          "    wsum += w;\n"
          "    if (abs(d) < 1.0) { lo = min(lo, v); hi = max(hi, v); }\n"
          "  }\n"
          "  vec4 r = acc / wsum;\n"
          "  if (u_antiring != 0 && hi.x >= lo.x) r = clamp(r, lo, hi);\n"
          "  return r;\n"
          "}\n";
    s = common;
    s = s.insert(s.find("vec4 filt"),
                 "layout(rgba16f, binding = 0) writeonly uniform highp image2D u_dst;\n"
                 "vec4 fetch(ivec2 q) {\n"
                 "  vec4 c = texelFetch(u_src, ivec2(q.x, u_flip != 0 ? u_srcSize.y - 1 - q.y : q.y), 0);\n"
                 "  if (u_linear != 0) c.rgb = toLinear(clamp(c.rgb, 0.0, 1.0));\n"
                 "  return c;\n"
                 "}\n");
    s += "void main() {\n"
         "  ivec2 p = u_rect.xy + ivec2(gl_GlobalInvocationID.xy);\n"
         "  if (p.x >= u_rect.x + u_rect.z || p.y >= u_rect.y + u_rect.w) return;\n"
         "  imageStore(u_dst, p, filt(p, true));\n"
         "}\n";
    if (!(m_resampleH = compileCompute(s, error))) {
        return false;
    }
    s = common;
    s = s.insert(s.find("vec4 filt"),
                 "layout(rgba8, binding = 0) writeonly uniform highp image2D u_dst;\n"
                 "vec4 fetch(ivec2 q) { return texelFetch(u_src, q, 0); }\n");
    s += "void main() {\n"
         "  ivec2 p = u_rect.xy + ivec2(gl_GlobalInvocationID.xy);\n"
         "  if (p.x >= u_rect.x + u_rect.z || p.y >= u_rect.y + u_rect.w) return;\n"
         "  vec4 c = filt(p, false);\n"
         "  if (u_linear != 0) c.rgb = toSrgb(c.rgb);\n"
         "  c = clamp(c, 0.0, 1.0);\n"
         "  imageStore(u_dst, ivec2(p.x, u_flip != 0 ? u_dstSize.y - 1 - p.y : p.y), vec4(c.rgb, 1.0));\n"
         "}\n";
    if (!(m_resampleV = compileCompute(s, error))) {
        return false;
    }
    if (m_config.crt != Crt::Off && !(m_crt = compileCompute(crtShader(), error))) {
        return false;
    }
    if (m_config.deband > 0 && !(m_deband = compileCompute(debandShader(), error))) {
        return false;
    }
    return true;
}

// ---- deband
//
// Banding: a smooth gradient stored with too few levels (16-bit colour, or
// compression) shows as flat steps, and a network sharpens their edges. For
// every pixel, rings of 8 samples at growing distances (up to the radius,
// each ring turned by a random angle) are compared with it: the pixel
// becomes the average of itself and the samples that differ by less than
// the threshold. Across a band the steps average out to the smooth
// gradient; real edges and texture differ by more and are kept. The result
// is stored with 16-bit float precision, so the smoothed steps do not
// become new steps. The idea is that of f3kdb and libplacebo's deband;
// written for this project.
struct DebandLevel {
    float threshold; // in 0..1 units, per channel
    float radius; // input pixels
    int iterations;
};

static DebandLevel debandLevel(int level)
{
    switch (level) {
    case 1:
        return {2.5f / 255, 12, 2}; // faint banding (8-bit gradients)
    case 2:
        return {4.5f / 255, 16, 3}; // compressed backgrounds, dark fades
    default:
        return {18.0f / 255, 16, 4}; // 16-bit colour (5-6 bits per channel)
    }
}

std::string Upscaler::debandShader()
{
    std::string s = computeHeader();
    s += "layout(binding = 0) uniform highp sampler2D u_in;\n"
         "layout(rgba16f, binding = 0) writeonly uniform highp image2D u_dst;\n"
         "uniform ivec4 u_rect;\n"
         "uniform ivec2 u_size;\n"
         "uniform int u_flip;\n"
         "uniform float u_threshold;\n"
         "uniform float u_radius;\n"
         "uniform int u_iterations;\n"
         "vec3 px(ivec2 q) {\n"
         "  q = clamp(q, ivec2(0), u_size - 1);\n"
         "  return clamp(texelFetch(u_in, ivec2(q.x, u_flip != 0 ? u_size.y - 1 - q.y : q.y), 0).rgb, 0.0, 1.0);\n"
         "}\n"
         "uint hash(uint x) {\n"
         "  x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;\n"
         "  return x;\n"
         "}\n"
         "float rnd(ivec2 p, int i) {\n"
         "  return float(hash(uint(p.x) ^ hash(uint(p.y) ^ hash(uint(i)))) & 0xffffffu) / 16777216.0;\n"
         "}\n"
         "void main() {\n"
         "  ivec2 p = u_rect.xy + ivec2(gl_GlobalInvocationID.xy);\n"
         "  if (p.x >= u_rect.x + u_rect.z || p.y >= u_rect.y + u_rect.w) return;\n"
         "  vec3 orig = px(p);\n"
         "  vec3 sum = orig, wsum = vec3(1.0);\n"
         "  for (int i = 1; i <= u_iterations; ++i) {\n"
         "    float r = u_radius * (float(i) - 0.5 * rnd(p, 2 * i)) / float(u_iterations);\n"
         "    float a = 6.2831853 * rnd(p, 2 * i + 1);\n"
         "    for (int k = 0; k < 8; ++k) {\n"
         "      float b = a + 0.78539816 * float(k);\n"
         "      vec3 v = px(p + ivec2(round(vec2(cos(b), sin(b)) * r)));\n"
         "      vec3 w = 1.0 - smoothstep(vec3(0.5 * u_threshold), vec3(u_threshold), abs(v - orig));\n"
         "      sum += w * v;\n"
         "      wsum += w;\n"
         "    }\n"
         "  }\n"
         "  vec3 c = sum / wsum;\n"
         "  imageStore(u_dst, p, vec4(c, 1.0));\n"
         "}\n";
    return s;
}

// Returns the input rect whose debanded pixels changed.
QRect Upscaler::deband(GLuint input, const QSize &inSize, bool inFlip, const QRect &dirty)
{
    const DebandLevel l = debandLevel(m_config.deband);
    const int grow = int(std::ceil(l.radius)) + 1;
    const QRect rect = dirty.adjusted(-grow, -grow, grow, grow) & QRect(QPoint(0, 0), inSize);
    glUseProgram(m_deband);
    glUniform4i(glGetUniformLocation(m_deband, "u_rect"), rect.x(), rect.y(), rect.width(), rect.height());
    glUniform2i(glGetUniformLocation(m_deband, "u_size"), inSize.width(), inSize.height());
    glUniform1i(glGetUniformLocation(m_deband, "u_flip"), inFlip ? 1 : 0);
    glUniform1f(glGetUniformLocation(m_deband, "u_threshold"), l.threshold);
    glUniform1f(glGetUniformLocation(m_deband, "u_radius"), l.radius);
    glUniform1i(glGetUniformLocation(m_deband, "u_iterations"), l.iterations);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, input);
    glBindImageTexture(0, m_debanded, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16F);
    dispatch(rect);
    barrier();
    return rect;
}

// ---- CRT look
//
// One pass from the final image (the network's output, or the input without
// a network) to the output, in linear light:
//  - every line of the input (the game's real resolution) is a beam whose
//    width grows with its brightness; the beams are normalised, so the
//    average brightness stays the same and only the gaps between lines darken;
//  - the beam's colour is the final image along that line, slightly softened
//    horizontally: with a network its detail shows through;
//  - a little glow around bright areas;
//  - a phosphor mask on the output's own pixels (aperture grille or slot
//    mask), normalised so that it changes colour structure, not brightness;
//  - optionally a curved screen (crtWarp()).
// Written for this project after the ideas of Timothy Lottes' public domain
// CRT shader; no code taken from it.
std::string Upscaler::crtShader()
{
    std::string s = computeHeader();
    s += "layout(binding = 0) uniform highp sampler2D u_src;\n"
         "layout(rgba8, binding = 0) writeonly uniform highp image2D u_dst;\n"
         "uniform ivec4 u_rect;\n"
         "uniform ivec2 u_srcSize;\n"
         "uniform ivec2 u_lines; // the input (game) resolution\n"
         "uniform ivec2 u_dstSize;\n"
         "uniform int u_srcFlip;\n"
         "uniform int u_dstFlip;\n"
         "uniform vec2 u_beam;   // beam width (sigma, in lines) for black and for white\n"
         "uniform float u_soft;  // horizontal softness (sigma, in source pixels)\n"
         "uniform int u_mask;    // 0 none, 1 aperture grille, 2 slot mask\n"
         "uniform float u_maskStrength;\n"
         "uniform float u_glow;\n"
         "uniform float u_gain;\n"
         "uniform float u_curve; // bulge amount, 0 = flat\n"
         "uniform float u_aspect;\n"
         "vec3 toLinear(vec3 c) {\n"
         "  return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c));\n"
         "}\n"
         "vec3 toSrgb(vec3 c) {\n"
         "  c = clamp(c, 0.0, 1.0);\n"
         "  return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), c));\n"
         "}\n"
         "vec3 texel(int x, int y) {\n"
         "  x = clamp(x, 0, u_srcSize.x - 1); y = clamp(y, 0, u_srcSize.y - 1);\n"
         "  if (u_srcFlip != 0) y = u_srcSize.y - 1 - y;\n"
         "  return toLinear(clamp(texelFetch(u_src, ivec2(x, y), 0).rgb, 0.0, 1.0));\n"
         "}\n"
         "// the source row at fractional position sy (pixel centres at integers)\n"
         "vec3 row(int x, float sy) {\n"
         "  int y = int(floor(sy)); float t = sy - float(y);\n"
         "  return mix(texel(x, y), texel(x, y + 1), t);\n"
         "}\n"
         "// colour of line `line` at horizontal position u (0..1)\n"
         "vec3 lineColor(float u, int line) {\n"
         "  float sy = (float(line) + 0.5) / float(u_lines.y) * float(u_srcSize.y) - 0.5;\n"
         "  float sx = u * float(u_srcSize.x) - 0.5;\n"
         "  int x0 = int(floor(sx));\n"
         "  vec3 acc = vec3(0.0); float wsum = 0.0;\n"
         "  for (int i = -2; i <= 3; ++i) {\n"
         "    float d = (float(x0 + i) - sx) / u_soft;\n"
         "    float w = exp(-0.5 * d * d);\n"
         "    acc += w * row(x0 + i, sy); wsum += w;\n"
         "  }\n"
         "  return acc / wsum;\n"
         "}\n"
         "vec3 glow(vec2 uv) {\n"
         "  vec3 acc = vec3(0.0);\n"
         "  vec2 step = 1.5 / vec2(u_lines);\n"
         "  for (int j = -1; j <= 1; ++j) for (int i = -1; i <= 1; ++i) {\n"
         "    vec2 q = (uv + vec2(i, j) * step) * vec2(u_srcSize) - 0.5;\n"
         "    acc += row(int(floor(q.x + 0.5)), q.y);\n"
         "  }\n"
         "  return acc / 9.0;\n"
         "}\n"
         "// same as crtWarp() in upscaler.h\n"
         "vec2 warp(vec2 uv) {\n"
         "  vec2 c = (uv - 0.5) * vec2(u_aspect, 1.0);\n"
         "  c *= 1.0 + u_curve * dot(c, c);\n"
         "  return c / vec2(u_aspect, 1.0) + 0.5;\n"
         "}\n"
         "vec3 maskCell(ivec2 p) {\n"
         "  int col = ((p.x % 3) + 3) % 3;\n"
         "  float lo = 1.0 - u_maskStrength, hi = 1.0 + 2.0 * u_maskStrength;\n"
         "  vec3 m = vec3(lo);\n"
         "  m[col] = hi;\n"
         "  if (u_mask == 2 && (((p.y + ((p.x / 3) % 2) * 2) % 4) + 4) % 4 == 0) m *= 1.0 - 0.6 * u_maskStrength;\n"
         "  return m;\n"
         "}\n"
         "// the phosphor pattern lies on the (curved) glass: average it over\n"
         "// this pixel's footprint there, so the bent stripes do not alias\n"
         "vec3 mask(vec2 pos, vec2 dx, vec2 dy) {\n"
         "  if (u_mask == 0) return vec3(1.0);\n"
         "  vec3 acc = vec3(0.0);\n"
         "  for (int j = 0; j < 2; ++j) for (int i = 0; i < 4; ++i) {\n"
         "    vec2 q = pos + dx * ((float(i) + 0.5) / 4.0 - 0.5) + dy * ((float(j) + 0.5) / 2.0 - 0.5);\n"
         "    acc += maskCell(ivec2(floor(q)));\n"
         "  }\n"
         "  return acc / 8.0;\n"
         "}\n"
         "void main() {\n"
         "  ivec2 p = u_rect.xy + ivec2(gl_GlobalInvocationID.xy);\n"
         "  if (p.x >= u_rect.x + u_rect.z || p.y >= u_rect.y + u_rect.w) return;\n"
         "  vec2 screen = (vec2(p) + 0.5) / vec2(u_dstSize);\n"
         "  ivec2 q = ivec2(p.x, u_dstFlip != 0 ? u_dstSize.y - 1 - p.y : p.y);\n"
         "  vec2 uv = screen;\n"
         "  float tube = 1.0; // rounded corners and darker edges\n"
         "  vec2 mdx = vec2(1.0, 0.0), mdy = vec2(0.0, 1.0); // pixel footprint on the glass\n"
         "  if (u_curve > 0.0) {\n"
         "    uv = warp(screen);\n"
         "    vec2 size = vec2(u_dstSize);\n"
         "    mdx = (warp(screen + vec2(1.0, 0.0) / size) - uv) * size;\n"
         "    mdy = (warp(screen + vec2(0.0, 1.0) / size) - uv) * size;\n"
         "    // distance to the glass edge in output pixels, corners rounded\n"
         "    vec2 edge = min(uv, 1.0 - uv) * size;\n"
         "    float r = 0.035 * min(size.x, size.y);\n"
         "    vec2 k = max(vec2(r) - edge, 0.0);\n"
         "    float inside = min(edge.x, edge.y) < r ? r - length(k) : min(edge.x, edge.y);\n"
         "    tube = clamp(inside + 0.5, 0.0, 1.0); // smooth over one pixel\n"
         "    if (tube <= 0.0) {\n"
         "      imageStore(u_dst, q, vec4(0.0, 0.0, 0.0, 1.0));\n"
         "      return;\n"
         "    }\n"
         "    vec2 e = clamp(uv, 0.0, 1.0);\n"
         "    tube *= mix(1.0, pow(16.0 * e.x * (1.0 - e.x) * e.y * (1.0 - e.y), 0.12), u_curve * 4.0);\n"
         "  }\n"
         "  float ly = uv.y * float(u_lines.y) - 0.5; // line centres at integers\n"
         "  int l0 = int(floor(ly));\n"
         "  vec3 acc = vec3(0.0);\n"
         "  for (int k = -1; k <= 2; ++k) {\n"
         "    int line = clamp(l0 + k, 0, u_lines.y - 1);\n"
         "    vec3 c = lineColor(uv.x, line);\n"
         "    float d = float(l0 + k) - ly;\n"
         "    vec3 w = mix(vec3(u_beam.x), vec3(u_beam.y), sqrt(c)); // brighter: wider beam\n"
         "    acc += c * exp(-0.5 * (d * d) / (w * w)) / (w * 2.5066283);\n"
         "  }\n"
         "  if (u_glow > 0.0) acc += u_glow * glow(uv);\n"
         "  acc *= mask(uv * vec2(u_dstSize), mdx, mdy) * u_gain * tube;\n"
         "  imageStore(u_dst, q, vec4(toSrgb(acc), 1.0));\n"
         "}\n";
    return s;
}

QRect Upscaler::crt(GLuint src, const QSize &srcSize, bool srcFlip, const QRect &srcDirty)
{
    struct Look {
        float beamDark, beamBright, soft;
        int mask;
        float maskStrength, glow, gain;
    };
    // beam widths in lines; soft in source pixels
    const Look look = m_config.crt == Crt::Subtle ? Look{0.30f, 0.42f, 0.50f, 0, 0.00f, 0.00f, 1.00f}
        : m_config.crt == Crt::Monitor             ? Look{0.22f, 0.36f, 0.45f, 1, 0.25f, 0.04f, 1.00f}
                                                   : Look{0.17f, 0.33f, 0.70f, 2, 0.40f, 0.12f, 1.05f};

    // what the changed source area reaches: 2 lines of beam, 1.5 lines of
    // glow and the horizontal taps; a curved screen moves everything
    QRect out(QPoint(0, 0), m_outSize);
    if (m_config.crtCurve == CrtCurve::Off) {
        const double fx = double(m_outSize.width()) / srcSize.width();
        const double fy = double(m_outSize.height()) / srcSize.height();
        const double lineToSrcY = double(srcSize.height()) / m_inSize.height();
        const double lineToSrcX = double(srcSize.width()) / m_inSize.width();
        const double mx = 4.0 + 2.0 * lineToSrcX, my = 2.0 + 3.5 * lineToSrcY;
        out = QRectF((srcDirty.x() - mx) * fx, (srcDirty.y() - my) * fy, (srcDirty.width() + 2 * mx) * fx,
                     (srcDirty.height() + 2 * my) * fy)
                  .toAlignedRect()
            & out;
    }
    if (out.isEmpty()) {
        return QRect();
    }
    glUseProgram(m_crt);
    glUniform4i(glGetUniformLocation(m_crt, "u_rect"), out.x(), out.y(), out.width(), out.height());
    glUniform2i(glGetUniformLocation(m_crt, "u_srcSize"), srcSize.width(), srcSize.height());
    glUniform2i(glGetUniformLocation(m_crt, "u_lines"), m_inSize.width(), m_inSize.height());
    glUniform2i(glGetUniformLocation(m_crt, "u_dstSize"), m_outSize.width(), m_outSize.height());
    glUniform1i(glGetUniformLocation(m_crt, "u_srcFlip"), srcFlip ? 1 : 0);
    glUniform1i(glGetUniformLocation(m_crt, "u_dstFlip"), m_outFlip ? 1 : 0);
    glUniform2f(glGetUniformLocation(m_crt, "u_beam"), look.beamDark, look.beamBright);
    glUniform1f(glGetUniformLocation(m_crt, "u_soft"), look.soft);
    glUniform1i(glGetUniformLocation(m_crt, "u_mask"), look.mask);
    glUniform1f(glGetUniformLocation(m_crt, "u_maskStrength"), look.maskStrength);
    glUniform1f(glGetUniformLocation(m_crt, "u_glow"), look.glow);
    glUniform1f(glGetUniformLocation(m_crt, "u_gain"), look.gain * m_config.crtBrightness / 100.0f);
    glUniform1f(glGetUniformLocation(m_crt, "u_curve"), float(crtCurveAmount(m_config.crtCurve)));
    glUniform1f(glGetUniformLocation(m_crt, "u_aspect"), float(m_outSize.width()) / m_outSize.height());
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, src);
    glBindImageTexture(0, m_output, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
    dispatch(out);
    barrier();
    return out;
}

void Upscaler::rebuild(const QSize &inSize, const QSize &outSize)
{
    releaseTargets();
    m_inSize = inSize;
    m_outSize = outSize;
    QSize cur = inSize;
    for (int n = 0; n < m_config.maxStages; ++n) {
        if (outSize.width() <= cur.width() * m_config.stageThreshold
            && outSize.height() <= cur.height() * m_config.stageThreshold) {
            break;
        }
        auto st = std::make_unique<Stage>();
        st->lr = cur;
        const int copies = m_perChannel ? 3 : 1;
        for (int i = 0; i < copies; ++i) {
            st->states.push_back(m_net->createState(cur));
        }
        if (!m_perChannel && m_color != ColorMode::Rgb) {
            st->chroma = createTexture2D(GL_RGBA16F, cur.width(), cur.height());
        }
        st->rgb = createTexture2D(GL_RGBA16F, cur.width() * 2, cur.height() * 2);
        m_stages.push_back(std::move(st));
        cur *= 2;
    }
    if (m_deband) {
        m_debanded = createTexture2D(GL_RGBA16F, inSize.width(), inSize.height());
    }
    m_tmpSize = QSize(outSize.width(), cur.height());
    m_tmp = createTexture2D(GL_RGBA16F, m_tmpSize.width(), m_tmpSize.height());
    m_output = createTexture2D(GL_RGBA8, outSize.width(), outSize.height());
}

qint64 Upscaler::memoryBytes() const
{
    if (!m_output) {
        return 0;
    }
    qint64 sum = textureBytes(4, m_outSize.width(), m_outSize.height()) + textureBytes(8, m_tmpSize.width(), m_tmpSize.height());
    if (m_debanded) {
        sum += textureBytes(8, m_inSize.width(), m_inSize.height());
    }
    for (const auto &st : m_stages) {
        for (const auto &state : st->states) {
            sum += m_net->stateBytes(*state);
        }
        if (st->chroma) {
            sum += textureBytes(8, st->lr.width(), st->lr.height());
        }
        sum += textureBytes(8, st->lr.width() * 2, st->lr.height() * 2);
    }
    return sum;
}

// Destination interval [d0, d1) whose filter footprint touches source [s0, s1).
static void mapRange(int s0, int s1, int srcN, int dstN, double support, Filter f, int *d0, int *d1)
{
    const double ratio = double(srcN) / dstN;
    const double sc = std::max(ratio, 1.0);
    const double rad = (f == Filter::Nearest ? 0.5 : support * sc) + 1.0;
    // dst x samples around (x + .5) * ratio - .5
    *d0 = std::max(0, int(std::floor((s0 - rad + 0.5) / ratio - 0.5)));
    *d1 = std::min(dstN, int(std::ceil((s1 - 1 + rad + 0.5) / ratio - 0.5)) + 1);
}

QRect Upscaler::resample(GLuint src, const QSize &srcSize, bool srcFlip, const QRect &srcDirty)
{
    // Sharp pixels only without a network: it would turn the network's
    // detail back into blocks.
    const bool sharp = m_config.sharpPixels && !m_net;
    const double support = sharp || m_config.filter == Filter::Bilinear ? 1.0 : m_config.filter == Filter::CatmullRom ? 2.0 : 3.0;
    const int filter = sharp                              ? 4
        : m_config.filter == Filter::Lanczos              ? 0
        : m_config.filter == Filter::Bilinear             ? 1
        : m_config.filter == Filter::Nearest              ? 2
                                                          : 3;
    const int antiRing = m_config.antiRing && filter != 2 && filter != 4 ? 1 : 0;
    const int linear = m_config.linearLight && filter != 2 ? 1 : 0;
    int x0, x1, y0, y1;
    const Filter rangeFilter = sharp ? Filter::Bilinear : m_config.filter;
    mapRange(srcDirty.left(), srcDirty.right() + 1, srcSize.width(), m_outSize.width(), support, rangeFilter, &x0, &x1);
    mapRange(srcDirty.top(), srcDirty.bottom() + 1, srcSize.height(), m_outSize.height(), support, rangeFilter, &y0, &y1);
    const QRect hRect(x0, srcDirty.top(), x1 - x0, srcDirty.height());
    const QRect vRect(x0, y0, x1 - x0, y1 - y0);
    if (hRect.isEmpty() || vRect.isEmpty()) {
        return QRect();
    }

    glUseProgram(m_resampleH);
    glUniform4i(glGetUniformLocation(m_resampleH, "u_rect"), hRect.x(), hRect.y(), hRect.width(), hRect.height());
    glUniform2i(glGetUniformLocation(m_resampleH, "u_srcSize"), srcSize.width(), srcSize.height());
    glUniform2i(glGetUniformLocation(m_resampleH, "u_dstSize"), m_outSize.width(), srcSize.height());
    glUniform1i(glGetUniformLocation(m_resampleH, "u_flip"), srcFlip ? 1 : 0);
    glUniform1i(glGetUniformLocation(m_resampleH, "u_filter"), filter);
    glUniform1i(glGetUniformLocation(m_resampleH, "u_antiring"), antiRing);
    glUniform1i(glGetUniformLocation(m_resampleH, "u_linear"), linear);
    glUniform1f(glGetUniformLocation(m_resampleH, "u_ratio"), float(srcSize.width()) / m_outSize.width());
    glUniform1f(glGetUniformLocation(m_resampleH, "u_support"), float(support));
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, src);
    glBindImageTexture(0, m_tmp, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16F);
    dispatch(hRect);
    barrier();

    glUseProgram(m_resampleV);
    glUniform4i(glGetUniformLocation(m_resampleV, "u_rect"), vRect.x(), vRect.y(), vRect.width(), vRect.height());
    glUniform2i(glGetUniformLocation(m_resampleV, "u_srcSize"), m_outSize.width(), srcSize.height());
    glUniform2i(glGetUniformLocation(m_resampleV, "u_dstSize"), m_outSize.width(), m_outSize.height());
    glUniform1i(glGetUniformLocation(m_resampleV, "u_flip"), m_outFlip ? 1 : 0);
    glUniform1i(glGetUniformLocation(m_resampleV, "u_filter"), filter);
    glUniform1i(glGetUniformLocation(m_resampleV, "u_antiring"), antiRing);
    glUniform1i(glGetUniformLocation(m_resampleV, "u_linear"), linear);
    glUniform1f(glGetUniformLocation(m_resampleV, "u_ratio"), float(srcSize.height()) / m_outSize.height());
    glUniform1f(glGetUniformLocation(m_resampleV, "u_support"), float(support));
    glBindTexture(GL_TEXTURE_2D, m_tmp);
    glBindImageTexture(0, m_output, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
    dispatch(vRect);
    barrier();
    return vRect;
}

void Upscaler::reset(const QSize &inSize, bool inFlipY, const QSize &outSize, bool outFlipY)
{
    if (inSize != m_inSize || outSize != m_outSize) {
        rebuild(inSize, outSize);
    }
    m_inFlip = inFlipY;
    m_outFlip = outFlipY;
    for (auto &st : m_stages) {
        for (auto &state : st->states) {
            state->valid = true;
        }
    }
    m_valid = true;
}

GLuint Upscaler::process(GLuint input, const QSize &inSize, bool inFlipY, const QRect &dirtyIn, const QSize &outSize,
                         bool outFlipY, QRect *outDirty)
{
    if (inSize.isEmpty() || outSize.isEmpty()) {
        return 0;
    }
    if (inSize != m_inSize || outSize != m_outSize) {
        rebuild(inSize, outSize);
        m_valid = false;
    }
    if (inFlipY != m_inFlip || outFlipY != m_outFlip) {
        m_inFlip = inFlipY;
        m_outFlip = outFlipY;
        m_valid = false;
    }
    QRect dirty = dirtyIn & QRect(QPoint(0, 0), inSize);
    if (!m_valid) {
        dirty = QRect(QPoint(0, 0), inSize);
        for (auto &st : m_stages) {
            for (auto &state : st->states) {
                state->valid = false;
            }
        }
    }
    if (dirty.isEmpty()) {
        if (outDirty) {
            *outDirty = QRect();
        }
        return m_output;
    }

    GLStateGuard guard;
    GLuint src = input;
    QSize srcSize = inSize;
    bool srcFlip = inFlipY;
    if (m_deband) {
        dirty = deband(input, inSize, inFlipY, dirty);
        src = m_debanded;
        srcFlip = false;
    }
    const Mat3 m = rgbToYuv(m_color);
    const Mat3 minv = inverse(m);

    for (auto &st : m_stages) {
        // extract
        glUseProgram(m_extract);
        glUniform4i(glGetUniformLocation(m_extract, "u_rect"), dirty.x(), dirty.y(), dirty.width(), dirty.height());
        glUniform2i(glGetUniformLocation(m_extract, "u_size"), srcSize.width(), srcSize.height());
        glUniform1i(glGetUniformLocation(m_extract, "u_flip"), srcFlip ? 1 : 0);
        glUniformMatrix3fv(glGetUniformLocation(m_extract, "u_m"), 1, GL_TRUE, m.data());
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, src);
        for (size_t i = 0; i < st->states.size(); ++i) {
            glBindImageTexture(GLuint(i), m_net->inputTexture(*st->states[i]), 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA16F);
        }
        if (st->chroma) {
            glBindImageTexture(1, st->chroma, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16F);
        }
        dispatch(dirty);
        barrier();

        // network
        QRect hr;
        for (auto &state : st->states) {
            hr = m_net->run(*state, dirty);
        }
        if (st->chroma) {
            // chroma is bilinearly upsampled in merge: grow by one low-res pixel
            const QRect c = dirty.adjusted(-1, -1, 1, 1) & QRect(QPoint(0, 0), st->lr);
            hr |= QRect(c.topLeft() * 2, c.size() * 2);
        }

        // merge
        glUseProgram(m_merge);
        glUniform4i(glGetUniformLocation(m_merge, "u_rect"), hr.x(), hr.y(), hr.width(), hr.height());
        glUniform2i(glGetUniformLocation(m_merge, "u_size"), st->lr.width(), st->lr.height());
        glUniformMatrix3fv(glGetUniformLocation(m_merge, "u_minv"), 1, GL_TRUE, minv.data());
        for (size_t i = 0; i < st->states.size(); ++i) {
            glActiveTexture(GL_TEXTURE0 + GLenum(i));
            glBindTexture(GL_TEXTURE_2D_ARRAY, m_net->outputTexture(*st->states[i]));
        }
        if (st->chroma) {
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, st->chroma);
        }
        glBindImageTexture(0, st->rgb, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16F);
        dispatch(hr);
        barrier();

        src = st->rgb;
        srcSize = st->lr * 2;
        srcFlip = false;
        dirty = hr;
    }

    const QRect out = m_crt ? crt(src, srcSize, srcFlip, dirty) : resample(src, srcSize, srcFlip, dirty);
    m_valid = true;
    if (outDirty) {
        *outDirty = out;
    }
    return m_output;
}

} // namespace kup
