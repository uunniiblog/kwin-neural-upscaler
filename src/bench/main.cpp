// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// kupscale-bench: run the upscaler headless on an image (EGL, surfaceless GLES 3.2,
// the same API KWin composites with). Used for benchmarking, for numerical
// validation against tools/vnm.py, and for testing partial (dirty-rect) updates.

#include "convnet.h"
#include "source.h"
#include "upscaler.h"

#include <epoxy/egl.h>

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QImage>

#include <cstdio>

using namespace kup;

static bool initEgl()
{
    EGLDisplay dpy = EGL_NO_DISPLAY;
    if (epoxy_has_egl_extension(EGL_NO_DISPLAY, "EGL_MESA_platform_surfaceless")) {
        dpy = eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
    }
    if (dpy == EGL_NO_DISPLAY) {
        dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    }
    if (!eglInitialize(dpy, nullptr, nullptr) || !eglBindAPI(EGL_OPENGL_ES_API)) {
        fprintf(stderr, "EGL init failed\n");
        return false;
    }
    const EGLint ctxAttribs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2, EGL_NONE};
    EGLContext ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, ctxAttribs);
    if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
        fprintf(stderr, "EGL context creation failed (0x%x)\n", eglGetError());
        return false;
    }
    fprintf(stderr, "GL: %s | %s\n", glGetString(GL_VERSION), glGetString(GL_RENDERER));
    return true;
}

static GLuint upload(const QImage &img)
{
    const QImage rgba = img.convertToFormat(QImage::Format_RGBA8888);
    GLuint t = createTexture2D(GL_RGBA8, rgba.width(), rgba.height());
    glBindTexture(GL_TEXTURE_2D, t);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, rgba.width(), rgba.height(), GL_RGBA, GL_UNSIGNED_BYTE, rgba.constBits());
    return t;
}

static QImage readback(GLuint tex, const QSize &size)
{
    GLuint fbo;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    QImage img(size, QImage::Format_RGBA8888);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, size.width(), size.height(), GL_RGBA, GL_UNSIGNED_BYTE, img.bits());
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    return img;
}

// Raw float dump of channel 0..C-1 of a network output tensor (layer 0).
static bool dumpRaw(GLuint arrayTex, const QSize &size, int channels, const QString &path)
{
    GLuint fbo;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, arrayTex, 0, 0);
    std::vector<float> px(size_t(size.width()) * size.height() * 4);
    glReadPixels(0, 0, size.width(), size.height(), GL_RGBA, GL_FLOAT, px.data());
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        return false;
    }
    // layout: C x H x W float32, row 0 = top
    for (int c = 0; c < channels; ++c) {
        for (int y = 0; y < size.height(); ++y) {
            for (int x = 0; x < size.width(); ++x) {
                const float v = px[(size_t(y) * size.width() + x) * 4 + c];
                f.write(reinterpret_cast<const char *>(&v), 4);
            }
        }
    }
    return true;
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QCommandLineParser p;
    p.addHelpOption();
    p.addOptions({
        {{QStringLiteral("m"), QStringLiteral("model")}, QStringLiteral("model .vnm"), QStringLiteral("file")},
        {{QStringLiteral("i"), QStringLiteral("input")}, QStringLiteral("input image"), QStringLiteral("file")},
        {{QStringLiteral("o"), QStringLiteral("output")}, QStringLiteral("output png"), QStringLiteral("file")},
        {QStringLiteral("size"), QStringLiteral("output size WxH (default 2x)"), QStringLiteral("WxH")},
        {QStringLiteral("stages"), QStringLiteral("max 2x stages (default 2)"), QStringLiteral("n"), QStringLiteral("2")},
        {QStringLiteral("filter"), QStringLiteral("lanczos|catmullrom|bilinear|nearest"), QStringLiteral("f"), QStringLiteral("lanczos")},
        {QStringLiteral("antiring"), QStringLiteral("final resize: clamp halos at hard edges")},
        {QStringLiteral("linear-light"), QStringLiteral("final resize in linear light")},
        {QStringLiteral("sharp-pixels"), QStringLiteral("with -m none: nearest by whole factors, bilinear for the rest")},
        {QStringLiteral("crt"), QStringLiteral("CRT look instead of the final resize: subtle, monitor or tv"), QStringLiteral("look")},
        {QStringLiteral("crt-curve"), QStringLiteral("curved screen for --crt: light or crt"), QStringLiteral("amount")},
        {QStringLiteral("crt-brightness"), QStringLiteral("tube brightness for --crt, percent"), QStringLiteral("pct")},
        {QStringLiteral("deband"), QStringLiteral("deband before the network: off, low, medium, high"), QStringLiteral("level")},
        {QStringLiteral("per-channel"), QStringLiteral("run luma models on R,G,B separately")},
        {QStringLiteral("iters"), QStringLiteral("benchmark iterations"), QStringLiteral("n"), QStringLiteral("0")},
        {QStringLiteral("raw"), QStringLiteral("dump raw network output of stage 1 (float32 CxHxW)"), QStringLiteral("file")},
        {QStringLiteral("update"), QStringLiteral("second image for a partial update test"), QStringLiteral("file")},
        {QStringLiteral("dirty"), QStringLiteral("dirty rect x,y,w,h for --update"), QStringLiteral("rect")},
        {QStringLiteral("detect"), QStringLiteral("only run the source (emulated display mode) detection on this image"), QStringLiteral("file")},
        {QStringLiteral("menubar"), QStringLiteral("only run the menu bar detection on this window image"), QStringLiteral("file")},
        {QStringLiteral("extract"), QStringLiteral("with --detect: save the recovered native frame"), QStringLiteral("png")},
    });
    p.process(app);

    if (p.isSet(QStringLiteral("menubar"))) {
        const QImage img = QImage(p.value(QStringLiteral("menubar"))).convertToFormat(QImage::Format_RGBA8888);
        const int h = kup::detectMenuBar(img.copy(0, 0, img.width(), std::min(img.height(), 64)), img.size());
        const int e = h > 0 ? kup::detectClientEdge(img, h) : 0;
        printf("menu bar: %d px, client edge %d px (window %dx%d)\n", h, e, img.width(), img.height());
        return 0;
    }
    if (p.isSet(QStringLiteral("detect"))) {
        const QImage img = QImage(p.value(QStringLiteral("detect"))).convertToFormat(QImage::Format_RGBA8888);
        QElapsedTimer t;
        t.start();
        const SourceDetection d = detectSource(img);
        printf("ok=%d confident=%d linear=%d phase=%.2f,%.2f content=%dx%d+%d+%d native=%dx%d (%.1f ms)\n", d.ok, d.confident, d.linear,
               d.phase.x(), d.phase.y(), d.content.width(), d.content.height(), d.content.x(), d.content.y(), d.native.width(),
               d.native.height(), t.nsecsElapsed() / 1e6);
        if (d.confident && p.isSet(QStringLiteral("extract"))) {
            // recover the native frame on the GPU, as the effect does
            if (!initEgl()) {
                return 1;
            }
            SourceExtractor ex;
            QString err;
            if (!ex.init(&err)) {
                fprintf(stderr, "%s\n", qPrintable(err));
                return 1;
            }
            const GLuint src = upload(img);
            const GLuint dst = createTexture2D(GL_RGBA8, d.native.width(), d.native.height());
            ex.run(src, img.size(), false, QRectF(d.content), d.linear, d.phase, dst, d.native, QRect(QPoint(0, 0), d.native));
            glFinish();
            readback(dst, d.native).save(p.value(QStringLiteral("extract")));
        }
        return d.confident ? 0 : 2;
    }

    if (!initEgl()) {
        return 1;
    }
    QString err;
    // "-m none": no network, only the final resize (like the effect's "none")
    const bool none = p.value(QStringLiteral("model")) == QLatin1String("none");
    std::optional<Model> model = none ? std::optional<Model>(Model{}) : Model::load(p.value(QStringLiteral("model")), &err);
    if (!model) {
        fprintf(stderr, "%s\n", qPrintable(err));
        return 1;
    }
    if (none) {
        model->name = QStringLiteral("none");
    }
    QElapsedTimer t;
    t.start();
    std::shared_ptr<ConvNet> net = none ? nullptr : ConvNet::create(*model, &err);
    if (!net && !none) {
        fprintf(stderr, "%s\n", qPrintable(err));
        return 1;
    }
    UpscalerConfig cfg;
    cfg.maxStages = p.value(QStringLiteral("stages")).toInt();
    cfg.perChannel = p.isSet(QStringLiteral("per-channel"));
    const QString f = p.value(QStringLiteral("filter"));
    cfg.filter = f == QLatin1String("nearest")  ? Filter::Nearest
        : f == QLatin1String("bilinear")        ? Filter::Bilinear
        : f == QLatin1String("catmullrom")      ? Filter::CatmullRom
                                                : Filter::Lanczos;
    cfg.antiRing = p.isSet(QStringLiteral("antiring"));
    cfg.linearLight = p.isSet(QStringLiteral("linear-light"));
    cfg.sharpPixels = p.isSet(QStringLiteral("sharp-pixels"));
    const QString crt = p.value(QStringLiteral("crt"));
    cfg.crt = crt == QLatin1String("subtle") ? Crt::Subtle : crt == QLatin1String("monitor") ? Crt::Monitor : crt == QLatin1String("tv") ? Crt::Tv : Crt::Off;
    const QString curve = p.value(QStringLiteral("crt-curve"));
    cfg.crtCurve = curve == QLatin1String("crt") ? CrtCurve::Strong : curve == QLatin1String("light") ? CrtCurve::Light : CrtCurve::Off;
    if (p.isSet(QStringLiteral("deband"))) {
        cfg.deband = QStringList{QStringLiteral("off"), QStringLiteral("low"), QStringLiteral("medium"), QStringLiteral("high")}.indexOf(p.value(QStringLiteral("deband")));
        if (cfg.deband < 0) {
            fprintf(stderr, "unknown --deband level\n");
            return 1;
        }
    }
    if (p.isSet(QStringLiteral("crt-brightness"))) {
        cfg.crtBrightness = p.value(QStringLiteral("crt-brightness")).toInt();
    }
    auto up = Upscaler::create(net, *model, cfg, &err);
    if (!up) {
        fprintf(stderr, "%s\n", qPrintable(err));
        return 1;
    }
    glFinish();
    fprintf(stderr, "model %s: %ld params, receptive radius %d, compiled in %lld ms\n", qPrintable(model->name),
            model->paramCount(), net ? net->receptiveRadius() : 0, t.elapsed());

    QImage img(p.value(QStringLiteral("input")));
    if (img.isNull()) {
        fprintf(stderr, "cannot read input image\n");
        return 1;
    }
    QSize outSize = img.size() * 2;
    if (p.isSet(QStringLiteral("size"))) {
        const auto parts = p.value(QStringLiteral("size")).split(QLatin1Char('x'));
        outSize = QSize(parts.value(0).toInt(), parts.value(1).toInt());
    }
    GLuint in = upload(img);
    const QRect full(QPoint(0, 0), img.size());

    t.restart();
    QRect od;
    GLuint out = up->process(in, img.size(), false, full, outSize, false, &od);
    glFinish();
    fprintf(stderr, "first run (includes allocation): %.2f ms, %d stage(s)\n", t.nsecsElapsed() / 1e6, up->stageCount());
    if (!out) {
        fprintf(stderr, "process failed\n");
        return 1;
    }

    const int iters = p.value(QStringLiteral("iters")).toInt();
    if (iters > 0) {
        // warm up, then time full-frame updates
        for (int i = 0; i < 3; ++i) {
            up->process(in, img.size(), false, full, outSize, false, &od);
        }
        glFinish();
        t.restart();
        for (int i = 0; i < iters; ++i) {
            up->process(in, img.size(), false, full, outSize, false, &od);
        }
        glFinish();
        const double ms = t.nsecsElapsed() / 1e6 / iters;
        printf("%s %dx%d -> %dx%d full frame: %.2f ms (%.1f fps)\n", qPrintable(model->name), img.width(), img.height(),
               outSize.width(), outSize.height(), ms, 1000.0 / ms);
    }

    if (p.isSet(QStringLiteral("raw")) && net) {
        // Run the bare network on a fresh state. The input plane is written directly:
        // RGB for RGB models, else Y = 0.25R + 0.5G + 0.25B like tools/vnm.py load_gray
        // (use a grey image so that every model colour space sees the same luma).
        auto st = net->createState(img.size());
        const QImage g = img.convertToFormat(QImage::Format_RGBA8888);
        std::vector<float> plane(size_t(g.width()) * g.height() * 4, 0.f);
        for (int y = 0; y < g.height(); ++y) {
            const uchar *row = g.constScanLine(y);
            for (int x = 0; x < g.width(); ++x) {
                const float r = row[x * 4] / 255.f, gg = row[x * 4 + 1] / 255.f, b = row[x * 4 + 2] / 255.f;
                float *dst = &plane[(size_t(y) * g.width() + x) * 4];
                if (net->inputChannels() == 3) {
                    dst[0] = r;
                    dst[1] = gg;
                    dst[2] = b;
                } else {
                    dst[0] = 0.25f * r + 0.5f * gg + 0.25f * b;
                }
            }
        }
        glBindTexture(GL_TEXTURE_2D_ARRAY, net->inputTexture(*st));
        glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0, g.width(), g.height(), 1, GL_RGBA, GL_FLOAT, plane.data());
        net->run(*st, full);
        glFinish();
        if (!dumpRaw(net->outputTexture(*st), img.size() * 2, net->outputChannels(), p.value(QStringLiteral("raw")))) {
            fprintf(stderr, "cannot write raw dump\n");
            return 1;
        }
    }

    if (p.isSet(QStringLiteral("update"))) {
        // partial update must equal a full recompute
        QImage img2(p.value(QStringLiteral("update")));
        const auto d = p.value(QStringLiteral("dirty")).split(QLatin1Char(','));
        const QRect dirty(d.value(0).toInt(), d.value(1).toInt(), d.value(2).toInt(), d.value(3).toInt());
        GLuint in2 = upload(img2);
        t.restart();
        up->process(in2, img2.size(), false, dirty, outSize, false, &od);
        glFinish();
        fprintf(stderr, "partial update of %dx%d: %.2f ms, output dirty %d,%d %dx%d\n", dirty.width(), dirty.height(),
                t.nsecsElapsed() / 1e6, od.x(), od.y(), od.width(), od.height());
        const QImage partial = readback(up->outputTexture(), outSize);
        auto fresh = Upscaler::create(net, *model, cfg, &err);
        fresh->process(in2, img2.size(), false, QRect(QPoint(0, 0), img2.size()), outSize, false, &od);
        glFinish();
        const QImage full2 = readback(fresh->outputTexture(), outSize);
        int maxDiff = 0;
        long ndiff = 0;
        for (int y = 0; y < outSize.height(); ++y) {
            const uchar *a = partial.constScanLine(y), *b = full2.constScanLine(y);
            for (int x = 0; x < outSize.width() * 4; ++x) {
                const int dd = std::abs(int(a[x]) - int(b[x]));
                maxDiff = std::max(maxDiff, dd);
                ndiff += dd != 0;
            }
        }
        printf("partial-vs-full: max diff %d, differing bytes %ld\n", maxDiff, ndiff);
        out = up->outputTexture();
    }

    if (p.isSet(QStringLiteral("output"))) {
        readback(out, outSize).save(p.value(QStringLiteral("output")));
    }
    return 0;
}
