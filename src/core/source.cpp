// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "source.h"

#include <array>

#include <QHash>

#include <algorithm>
#include <cmath>
#include <vector>

namespace kup
{

static bool isContent(const uchar *p)
{
    return std::max({p[0], p[1], p[2]}) > 6;
}

// Luma-like value (R + 2G + B) of the content rect, every `step`th line
// along the other axis; returns lines x n (n along the tested axis).
static std::vector<int> sampleLines(const QImage &img, const QRect &r, bool horizontal, int step, int *lineCount)
{
    const int n = horizontal ? r.width() : r.height();
    const int lines = ((horizontal ? r.height() : r.width()) + step - 1) / step;
    std::vector<int> out;
    out.reserve(size_t(lines) * n);
    int count = 0;
    if (horizontal) {
        for (int y = r.top(); y <= r.bottom(); y += step, ++count) {
            const uchar *row = img.constScanLine(y);
            for (int x = r.left(); x <= r.right(); ++x) {
                const uchar *p = row + 4 * x;
                out.push_back(p[0] + 2 * p[1] + p[2]);
            }
        }
    } else {
        for (int x = r.left(); x <= r.right(); x += step, ++count) {
            for (int y = r.top(); y <= r.bottom(); ++y) {
                const uchar *p = img.constScanLine(y) + 4 * x;
                out.push_back(p[0] + 2 * p[1] + p[2]);
            }
        }
    }
    *lineCount = count;
    return out;
}

/*
 * Was this axis (lines x n values) produced by scaling m samples up to n?
 * Both replication and linear interpolation make each line piecewise
 * constant/linear between the sample grid's segment boundaries, so the second
 * difference vanishes wherever three consecutive pixels share a segment.
 * Returns 0 = no, 1 = replication, 2 = linear, -1 = not enough evidence.
 */
struct ScaleFit {
    int kind = 0; // -1: too flat to tell, 0: not scaled, 1: replication, 2: linear
    double phase = 0; // linear: position of native sample 0
};

// Is the line set `v` (lines x n values) a scaled-up version of m samples?
static ScaleFit scaledFrom(const std::vector<int> &v, int lines, int n, int m)
{
    constexpr int tol = 12; // 8-bit rounding of the scaled image, R+2G+B units
    const double s = double(n) / m;
    // per position j: how many lines bend at j (second difference), and how
    // many change between j and j + 1 (first difference)
    std::vector<int> bends(size_t(n), 0), steps(size_t(n), 0);
    long curvature = 0;
    for (int l = 0; l < lines; ++l) {
        const int *line = v.data() + size_t(l) * n;
        for (int j = 0; j < n - 1; ++j) {
            if (line[j + 1] != line[j]) {
                ++steps[j];
            }
            if (j > 0 && std::abs(line[j + 1] - 2 * line[j] + line[j - 1]) > tol) {
                ++bends[j];
                ++curvature;
            }
        }
    }
    if (curvature < 100) {
        return {-1, 0};
    }
    // Segments are the stretches between native samples: the knots of linear
    // interpolation, or the groups of replicated pixels. Nothing bends inside
    // a segment. Where the knots lie depends on the scaler's rounding
    // convention (pixel centres or corners aligned, and with a non-integer
    // factor like 800x600 at 3.6x anywhere in between), so it is searched.
    // Replication also never changes inside a segment; linear does.
    const auto test = [&](double off, long *changing, double *ratio = nullptr) {
        long inside = 0, violations = 0, pairs = 0;
        *changing = 0;
        for (int j = 1; j < n - 1; ++j) {
            const double seg = std::floor((j - off) / s);
            if (std::floor((j - 1 - off) / s) != std::floor((j + 1 - off) / s)) {
                continue;
            }
            inside += lines;
            violations += bends[j];
            if (std::floor((j + 1 - off) / s) == seg) {
                pairs += lines;
                *changing += steps[j];
            }
        }
        if (inside < 0.05 * lines * n || violations > 0.002 * inside) {
            return false;
        }
        if (ratio) {
            *ratio = double(violations) / inside;
        }
        *changing = pairs > 0 && *changing > 0.002 * pairs ? 1 : 0;
        return true;
    };
    long changing = 0;
    const double centres = 0.5 * s - 0.5;
    if (test(centres, &changing)) {
        return {changing ? 2 : 1, centres};
    }
    ScaleFit best;
    double bestRatio = 1;
    for (double off = -0.5; off < s - 0.5 + 1e-9; off += 0.05) {
        double ratio = 1;
        if (test(off, &changing, &ratio)) {
            if (!changing) {
                return {1, 0}; // replication: sampled at the group centres
            }
            if (ratio < bestRatio) { // the knots: where the fewest bends are left inside
                best = {2, off};
                bestRatio = ratio;
            }
        }
    }
    return best;
}

SourceDetection detectSource(const QImage &img)
{
    SourceDetection d;
    if (img.isNull() || img.format() != QImage::Format_RGBA8888) {
        return d;
    }
    const int w = img.width(), h = img.height();
    int x0 = w, x1 = -1, y0 = h, y1 = -1;
    for (int y = 0; y < h; ++y) {
        const uchar *row = img.constScanLine(y);
        for (int x = 0; x < w; ++x) {
            if (isContent(row + 4 * x)) {
                x0 = std::min(x0, x);
                x1 = std::max(x1, x);
                y0 = std::min(y0, y);
                y1 = std::max(y1, y);
            }
        }
    }
    if (x1 < x0 || y1 < y0) {
        return d;
    }
    d.ok = true;
    d.content = QRect(QPoint(x0, y0), QPoint(x1, y1));
    d.native = d.content.size();

    static const QSize modes[] = {
        {320, 200}, {320, 240}, {400, 300}, {512, 384}, {640, 400}, {640, 480}, {720, 480}, {800, 480}, {800, 600},
        {848, 480}, {960, 540}, {960, 720}, {1024, 576}, {1024, 600}, {1024, 768}, {1152, 864}, {1280, 720},
        {1280, 768}, {1280, 800}, {1280, 960}, {1280, 1024}, {1360, 768}, {1366, 768}, {1440, 900}, {1600, 900},
        {1600, 1200}, {1680, 1050}, {1920, 1080}, {1920, 1200},
    };
    // Scaling of a smaller standard mode (Wine's Wayland driver) is tested
    // first: 640x480 doubled is also a valid 1280x960 1:1 frame.
    int lx = 0, ly = 0;
    const std::vector<int> rows = sampleLines(img, d.content, true, 4, &lx);
    const std::vector<int> cols = sampleLines(img, d.content, false, 4, &ly);
    const int cw = d.content.width(), ch = d.content.height();
    for (const QSize &m : modes) {
        if (m.width() * 1.05 >= cw || m.height() * 1.05 >= ch) {
            continue;
        }
        const double sx = double(cw) / m.width(), sy = double(ch) / m.height();
        if (std::abs(sx - sy) > 0.01 * sx) {
            continue;
        }
        const ScaleFit fx = scaledFrom(rows, lx, cw, m.width());
        if (fx.kind <= 0) {
            continue;
        }
        const ScaleFit fy = scaledFrom(cols, ly, ch, m.height());
        if (fy.kind <= 0) {
            continue;
        }
        d.native = m;
        d.linear = fx.kind == 2 || fy.kind == 2;
        d.phase = QPointF(fx.kind == 2 ? fx.phase : 0.5 * sx - 0.5, fy.kind == 2 ? fy.phase : 0.5 * sy - 0.5);
        d.confident = true;
        return d;
    }
    // No replication found: a standard mode drawn 1:1 (the X11 case). The
    // content rect may be trimmed by dark edges, so allow a little slack.
    for (const QSize &m : modes) {
        if (std::abs(m.width() - d.content.width()) <= 2 && std::abs(m.height() - d.content.height()) <= 2) {
            d.native = m;
            d.content = QRect(d.content.topLeft(), m) & img.rect();
            d.confident = true;
            return d;
        }
    }
    return d; // native = content size, not confident
}

bool SourceExtractor::init(QString *error)
{
    std::string s = computeHeader();
    s += "layout(binding = 0) uniform highp sampler2D u_src;\n"
         "layout(rgba8, binding = 0) writeonly uniform highp image2D u_dst;\n"
         "uniform ivec4 u_rect;\n"
         "uniform ivec2 u_srcSize;\n"
         "uniform int u_flip;\n"
         "uniform int u_linear;\n"
         "uniform vec4 u_region; // x, y, w, h in source pixels\n"
         "uniform vec2 u_phase; // linear: position of sample 0 within the region\n"
         "uniform vec2 u_dstSize;\n"
         "vec3 F(int x, int y) {\n"
         "  x = clamp(x, 0, u_srcSize.x - 1); y = clamp(y, 0, u_srcSize.y - 1);\n"
         "  return texelFetch(u_src, ivec2(x, u_flip != 0 ? u_srcSize.y - 1 - y : y), 0).rgb;\n"
         "}\n"
         "// taps/weights recovering the sample at knot p (pixel-centre coordinates)\n"
         "// from the linear segment next to it; lo/hi bound the region\n"
         "void knot(float p, float s, float lo, float hi, out int t0, out int t1, out float w0, out float w1) {\n"
         "  int a = int(floor(p));\n"
         "  float f = p - float(a);\n"
         "  if (f < 1e-3) { t0 = a; t1 = a; w0 = 1.0; w1 = 0.0; return; }\n"
         "  if (float(a - 1) >= max(p - s, lo)) { t0 = a - 1; t1 = a; w0 = -f; w1 = 1.0 + f; return; }\n"
         "  if (float(a + 2) <= min(p + s, hi)) { float g = float(a + 1) - p; t0 = a + 1; t1 = a + 2; w0 = 1.0 + g; w1 = -g; return; }\n"
         "  t0 = a; t1 = a + 1; w0 = 1.0 - f; w1 = f;\n"
         "}\n"
         "void main() {\n"
         "  ivec2 p = u_rect.xy + ivec2(gl_GlobalInvocationID.xy);\n"
         "  if (p.x >= u_rect.x + u_rect.z || p.y >= u_rect.y + u_rect.w) return;\n"
         "  vec2 s = u_region.zw / u_dstSize;\n"
         "  vec3 c;\n"
         "  if (u_linear == 0) {\n"
         "    ivec2 q = ivec2(floor(u_region.xy + (vec2(p) + 0.5) * s));\n"
         "    c = F(q.x, q.y);\n"
         "  } else {\n"
         "    vec2 k = u_region.xy + vec2(p) * s + u_phase;\n"
         "    vec2 lo = u_region.xy, hi = u_region.xy + u_region.zw - 1.0;\n"
         "    int x0, x1, y0, y1; float wx0, wx1, wy0, wy1;\n"
         "    knot(k.x, s.x, lo.x, hi.x, x0, x1, wx0, wx1);\n"
         "    knot(k.y, s.y, lo.y, hi.y, y0, y1, wy0, wy1);\n"
         "    c = wy0 * (wx0 * F(x0, y0) + wx1 * F(x1, y0)) + wy1 * (wx0 * F(x0, y1) + wx1 * F(x1, y1));\n"
         "  }\n"
         "  imageStore(u_dst, p, vec4(clamp(c, 0.0, 1.0), 1.0));\n"
         "}\n";
    m_program = compileCompute(s, error);
    return m_program != 0;
}

SourceExtractor::~SourceExtractor()
{
    if (m_program) {
        glDeleteProgram(m_program);
    }
}

void SourceExtractor::run(GLuint src, const QSize &srcSize, bool srcFlipY, const QRectF &region, bool linear, const QPointF &phase,
                          GLuint dst, const QSize &dstSize, const QRect &dstDirty)
{
    const QRect rect = dstDirty & QRect(QPoint(0, 0), dstSize);
    if (rect.isEmpty()) {
        return;
    }
    GLStateGuard guard;
    glUseProgram(m_program);
    glUniform4i(glGetUniformLocation(m_program, "u_rect"), rect.x(), rect.y(), rect.width(), rect.height());
    glUniform2i(glGetUniformLocation(m_program, "u_srcSize"), srcSize.width(), srcSize.height());
    glUniform1i(glGetUniformLocation(m_program, "u_flip"), srcFlipY ? 1 : 0);
    glUniform1i(glGetUniformLocation(m_program, "u_linear"), linear ? 1 : 0);
    glUniform2f(glGetUniformLocation(m_program, "u_phase"), phase.x(), phase.y());
    glUniform4f(glGetUniformLocation(m_program, "u_region"), region.x(), region.y(), region.width(), region.height());
    glUniform2f(glGetUniformLocation(m_program, "u_dstSize"), dstSize.width(), dstSize.height());
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, src);
    glBindImageTexture(0, dst, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
    dispatch(rect);
    barrier();
}


// ---- menu bar

static bool exactGameSize(const QSize &s)
{
    static const QSize standard[] = {
        {1920, 1080}, {1600, 1200}, {1600, 900}, {1440, 1080}, {1366, 768}, {1280, 1024}, {1280, 960}, {1280, 800}, {1280, 720},
        {1152, 864},  {1024, 768},  {1024, 600}, {1024, 576},  {960, 720},  {960, 540},   {854, 480},   {800, 600},   {800, 450},
        {720, 480},   {640, 480},   {640, 400},  {640, 360},   {320, 240},
    };
    return std::find(std::begin(standard), std::end(standard), s) != std::end(standard);
}

static bool standardGameSize(const QSize &s)
{
    static const QSize standard[] = {
        {1920, 1080}, {1600, 1200}, {1600, 900}, {1440, 1080}, {1366, 768}, {1280, 1024}, {1280, 960}, {1280, 800}, {1280, 720},
        {1152, 864},  {1024, 768},  {1024, 600}, {1024, 576},  {960, 720},  {960, 540},   {854, 480},   {800, 600},   {800, 450},
        {720, 480},   {640, 480},   {640, 400},  {640, 360},   {320, 240},
    };
    for (const QSize &t : standard) {
        if (t == s) {
            return true;
        }
    }
    // 4:3, 16:9, 16:10 within a pixel
    const int w = s.width(), h = s.height();
    return std::abs(w * 3 - h * 4) <= 4 || std::abs(w * 9 - h * 16) <= 16 || std::abs(w * 10 - h * 16) <= 16;
}

int detectMenuBar(const QImage &top, const QSize &windowSize)
{
    const int w = top.width();
    const int rows = std::min(top.height(), 64);
    if (w < 200 || rows < 40 || windowSize.width() != w) {
        return 0;
    }
    const auto px = [&](int x, int y) {
        const uchar *p = top.constScanLine(y) + 4 * x;
        return std::array<int, 3>{p[0], p[1], p[2]};
    };
    // background: the most common colour of the first rows
    QHash<quint32, int> counts;
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < w; x += 2) {
            const auto c = px(x, y);
            ++counts[quint32(c[0]) << 16 | quint32(c[1]) << 8 | quint32(c[2])];
        }
    }
    quint32 bgKey = 0;
    int best = 0;
    for (auto it = counts.cbegin(); it != counts.cend(); ++it) {
        if (it.value() > best) {
            best = it.value();
            bgKey = it.key();
        }
    }
    const int bg[3] = {int(bgKey >> 16 & 255), int(bgKey >> 8 & 255), int(bgKey & 255)};
    if (0.299 * bg[0] + 0.587 * bg[1] + 0.114 * bg[2] < 140) {
        return 0; // Win32 menus are light
    }
    std::vector<double> frac(rows);
    for (int y = 0; y < rows; ++y) {
        int n = 0;
        for (int x = 0; x < w; ++x) {
            const auto c = px(x, y);
            n += std::abs(c[0] - bg[0]) <= 8 && std::abs(c[1] - bg[1]) <= 8 && std::abs(c[2] - bg[2]) <= 8;
        }
        frac[y] = double(n) / w;
    }
    if (frac[0] < 0.9 || frac[1] < 0.9) {
        return 0; // a margin above the text
    }
    for (int m = 14; m <= std::min(48, rows - 4); ++m) {
        // the bar: background nearly everywhere, text in some rows
        bool bar = true;
        double minFrac = 1.0;
        for (int y = 0; y < m; ++y) {
            bar &= frac[y] >= 0.6;
            minFrac = std::min(minFrac, frac[y]);
        }
        if (!bar) {
            return 0; // the strip ended without a clear edge
        }
        // the picture: clearly different from the bar, right below it
        const bool edge = frac[m] < 0.5 && frac[m + 1] < 0.5 && frac[m + 2] < 0.5 && frac[m + 3] < 0.5;
        if (!edge) {
            continue;
        }
        if (minFrac > 0.995) {
            return 0; // no text: an empty strip, not a menu
        }
        // a standard picture size must remain (one menu row, or a
        // separator line of a pixel or two included in the bar)
        for (int d = 0; d <= 2; ++d) {
            if (exactGameSize(QSize(w, windowSize.height() - m - d))) {
                return m + d;
            }
        }
        for (int d = 0; d <= 2; ++d) {
            if (standardGameSize(QSize(w, windowSize.height() - m - d))) {
                return m + d;
            }
        }
        return 0;
    }
    return 0;
}

int detectClientEdge(const QImage &img, int top)
{
    const int w = img.width();
    const int h = img.height();
    constexpr int e = 2;
    if (w < 200 || h - top < 200 || exactGameSize(QSize(w, h - top)) || !exactGameSize(QSize(w - 2 * e, h - top - 2 * e))) {
        return 0;
    }
    // each edge line is one colour (the light and dark lines of the 3D look)
    const auto uniform = [&](int x0, int y0, int dx, int dy, int n) {
        const QRgb ref = img.pixel(x0 + dx * (n / 2), y0 + dy * (n / 2));
        int same = 0;
        for (int i = 0; i < n; ++i) {
            const QRgb c = img.pixel(x0 + dx * i, y0 + dy * i);
            same += std::abs(qRed(c) - qRed(ref)) <= 8 && std::abs(qGreen(c) - qGreen(ref)) <= 8 && std::abs(qBlue(c) - qBlue(ref)) <= 8;
        }
        return same >= n * 0.95;
    };
    for (int i = 0; i < e; ++i) {
        if (!uniform(e, top + i, 1, 0, w - 2 * e) || !uniform(e, h - 1 - i, 1, 0, w - 2 * e) || !uniform(i, top + e, 0, 1, h - top - 2 * e)
            || !uniform(w - 1 - i, top + e, 0, 1, h - top - 2 * e)) {
            return 0;
        }
    }
    return e;
}

} // namespace kup
