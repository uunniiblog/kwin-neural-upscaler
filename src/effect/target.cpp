// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "log.h"
#include "target.h"

#include "frame.h"
#include "frameimage.h"
#include "modelregistry.h"
#include "overlaywindow.h"
#include "changes.h"
#include "source.h"
#include "upscaler.h"
#include "neuralupscaler.h"

#include <compositor.h>
#include <core/backendoutput.h>
#include <core/output.h>
#include <core/renderdevice.h>
#include <core/rendertarget.h>
#include <core/renderviewport.h>
#include <effect/effecthandler.h>
#include <effect/effectwindow.h>
#include <main.h>
#include <opengl/glframebuffer.h>
#include <opengl/glshader.h>
#include <opengl/glshadermanager.h>
#include <opengl/gltexture.h>
#include <scene/decorationitem.h>
#include <scene/itemrenderer.h>
#include <scene/shadowitem.h>
#include <scene/surfaceitem_wayland.h>
#include <scene/windowitem.h>
#include <scene/workspacescene.h>
#include <wayland/surface.h>
#include <window.h>
#include <workspace.h>

#include <QFileInfo>
#include <QDir>
#include <QIcon>
#include <QImage>
#include <QJsonArray>
#include <QFontDatabase>
#include <QPainter>
#include <QPainterPath>
#include <QStandardPaths>
#include <QJsonObject>

#include <cmath>

namespace KWin
{

bool Target::Layout::operator==(const Layout &o) const
{
    return capture == o.capture && captureSize == o.captureSize && source == o.source && inputSize == o.inputSize && dst == o.dst && outSize == o.outSize && mode == o.mode
        && output == o.output && valid == o.valid;
}

Target::Target(NeuralUpscalerEffect *effect, EffectWindow *window, const TargetSettings &settings)
    : m_effect(effect)
    , m_window(window)
    , m_pid(window->pid())
    , m_settings(settings)
{
    m_statsTimer.setInterval(500);
    connect(&m_statsTimer, &QTimer::timeout, this, &Target::updateStats);
    m_statsTimer.start();
    m_fpsTimer.setSingleShot(true);
    m_fpsTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_fpsTimer, &QTimer::timeout, this, &Target::requestRepaint);
    m_clock.start();
    m_settleTimer.setSingleShot(true);
    connect(&m_settleTimer, &QTimer::timeout, this, [this]() {
        m_settled = true;
        requestRepaint();
    });
    connect(window, &EffectWindow::windowFrameGeometryChanged, this, [this]() {
        markFullDamage("window geometry");
    });
    // after the event at hand: windows are not moved while KWin paints or
    // is still busy with the change
    m_dialogTimer.setSingleShot(true);
    m_dialogTimer.setInterval(0);
    connect(&m_dialogTimer, &QTimer::timeout, this, &Target::placeDialogs);
    if (isGroupActive()) {
        m_lastActive = effects->activeWindow()->window();
    }
    updateLayout();
    markFullDamage("attached");
}

Target::~Target()
{
    for (const auto &c : std::as_const(m_surfaceConnections)) {
        disconnect(c);
    }
    destroyFrame();
    if (m_overlay) {
        delete m_overlay.data();
    }
}

void Target::releaseGL()
{
    m_primary.reset();
    m_preview.reset();
    m_primaryModel.reset();
    m_previewModel.reset();
    if (m_previous) {
        glDeleteTextures(1, &m_previous);
        m_previous = 0;
    }
    m_changes.reset();
    m_statsTexture.reset();
    m_statsTextureText.clear();
    for (GpuQuery &q : m_gpuQueries) {
        if (q.begin) {
            glDeleteQueriesEXT(1, &q.begin);
            glDeleteQueriesEXT(1, &q.end);
        }
        q = GpuQuery();
    }
    m_wrappers[0] = Wrapper();
    m_wrappers[1] = Wrapper();
    m_captureFbo.reset();
    m_captureTexture.reset();
    m_extractor.reset();
    if (m_sourceTexture) {
        glDeleteTextures(1, &m_sourceTexture);
        m_sourceTexture = 0;
        m_sourceTextureSize = QSize();
    }
}

void Target::setSettings(const TargetSettings &settings)
{
    if (settings.crop != m_settings.crop) {
        m_crop = QMargins();
        m_cropFor = QSize();
        m_cropChecks = 0;
    }
    m_settings = settings;
    m_detectPending = true;
    effects->makeOpenGLContextCurrent();
    m_primary.reset();
    m_preview.reset();
    m_primaryModel.reset();
    m_previewModel.reset();
    m_error.clear();
    updateLayout();
    markFullDamage("settings");
    updatePresentation();
}

bool Target::isMember(EffectWindow *w) const
{
    if (!w) {
        return false;
    }
    if (w == m_window) {
        return true;
    }
    return isMember(w->window());
}

bool Target::isMember(Window *w) const
{
    if (!w) {
        return false;
    }
    if (w == m_window->window()) {
        return true;
    }
    // No check for a surface: X11 windows get theirs only after they were
    // added and activated, and count from the start.
    if (w->isDeleted() || w->isInternal() || m_pid <= 0) {
        return false;
    }
    if (w->isDesktop() || w->isDock() || w->isOnScreenDisplay()) {
        return false;
    }
    if (w->pid() == m_pid) {
        return true;
    }
    // e.g. X11 override-redirect menus without _NET_WM_PID
    for (const Window *t = w->transientFor(); t; t = t->transientFor()) {
        if (t == m_window->window()) {
            return true;
        }
    }
    return false;
}

bool Target::isGroupActive() const
{
    return isMember(effects->activeWindow());
}

// ---------------------------------------------------------------- dialogs

// Message boxes, settings and the like are windows of their own. Where they
// appear depends on the driver: Wine's X11 driver centers them on the screen,
// with its Wayland driver KWin picks the place. Only what lies over the game's
// real window can be part of the upscaled image, so they are moved there;
// they are then upscaled and get their input like the rest of the picture.
bool Target::isDialog(EffectWindow *w) const
{
    if (w == m_window || !isMember(w)) {
        return false;
    }
    Window *win = w->window();
    // menus and tooltips are placed by the game, at the right spot already
    if (!win->isClient() || win->isUnmanaged() || win->isPopupWindow() || win->hasPopupGrab() || win->isTooltip() || win->isFullScreen()) {
        return false;
    }
    // engines such as KiriKiri keep an invisible 1x1 window
    if (w->width() < 16 || w->height() < 16) {
        return false;
    }
    // a program with several main windows (not Wine) keeps them apart
    return win->isDialog() || win->isModal() || win->transientFor() || isWineWindow();
}

QList<EffectWindow *> Target::dialogs() const
{
    QList<EffectWindow *> list;
    const auto stack = effects->stackingOrder();
    for (EffectWindow *w : stack) {
        if (isDialog(w) && !w->isMinimized() && w->isOnCurrentDesktop() && !w->isHidden()) {
            list.append(w);
        }
    }
    return list;
}

bool Target::dialogFits(EffectWindow *w) const
{
    const QSizeF size = w->frameGeometry().size();
    return size.width() <= m_layout.content.width() && size.height() <= m_layout.content.height();
}

bool Target::inImage(EffectWindow *w) const
{
    if (w == m_window) {
        return true;
    }
    // Neither captured nor drawn by KWin: its pixel would show as a dot.
    if (isInvisibleHelper(w->window())) {
        return true;
    }
    // a dialog larger than the game would be cut off: KWin draws it
    return isMember(w) && w->frameGeometry().intersects(m_layout.capture) && (!isDialog(w) || dialogFits(w));
}

QPointF Target::clampToContent(const RectF &g) const
{
    const RectF c = m_layout.content;
    // whole pixels, but never outside: `content` may start on a fraction
    const auto fit = [](double v, double lo, double hi) {
        v = std::round(v);
        return v < lo ? std::ceil(lo) : v > hi ? std::max(lo, std::floor(hi)) : v;
    };
    return QPointF(fit(g.x(), c.left(), c.right() - g.width()), fit(g.y(), c.top(), c.bottom() - g.height()));
}

void Target::placeDialogs()
{
    if (!m_layout.valid || m_mode == PresentMode::Surface || m_window->isDeleted()) {
        return;
    }
    const RectF content = m_layout.content;
    const auto list = dialogs();
    for (EffectWindow *w : list) {
        Window *win = w->window();
        if (!m_dialogs.contains(w)) {
            m_dialogs.insert(w, Dialog());
            connect(w, &EffectWindow::windowFrameGeometryChanged, this, [this]() {
                m_dialogTimer.start();
            });
            connect(win, &Window::interactiveMoveResizeFinished, this, [this]() {
                m_dialogTimer.start();
            });
            connect(w, &QObject::destroyed, this, [this, w]() {
                m_dialogs.remove(w);
            });
        }
        Dialog &d = m_dialogs[w];
        const RectF g = win->frameGeometry();
        if (g.isEmpty() || win->isInteractiveMove() || win->isInteractiveResize()) {
            continue;
        }
        if (!dialogFits(w)) {
            if (!d.placed) {
                d.placed = true;
                raiseLargeDialogs(); // the frame may have come up above it
            }
            continue;
        }
        RectF want = g;
        if (!d.placed) {
            const bool inside = g.left() >= content.left() && g.top() >= content.top() && g.right() <= content.right()
                && g.bottom() <= content.bottom();
            if (!inside) {
                want.moveTopLeft(content.center() - QPointF(g.width() / 2, g.height() / 2));
            }
        } else if (d.content != content.topLeft()) {
            want.moveTopLeft(content.topLeft() + d.offset); // the game moved: follow it
        }
        const QPointF tl = clampToContent(want);
        d.placed = true;
        d.content = content.topLeft();
        d.offset = tl - content.topLeft();
        if (std::abs(tl.x() - g.x()) < 1 && std::abs(tl.y() - g.y()) < 1) {
            continue;
        }
        // a program that insists on another place wins, instead of the two
        // moving the window back and forth
        if (!d.window.isValid() || d.window.elapsed() > 1000) {
            d.window.start();
            d.moves = 0;
        }
        if (++d.moves > 10) {
            continue;
        }
        if (g_kupDebug) {
            kuplog::info("debug: dialog \"%s\" moved from %.0f,%.0f to %.0f,%.0f, into the image", qPrintable(w->caption()), g.x(), g.y(), tl.x(),
                         tl.y());
        }
        const RectF old = g;
        win->move(tl);
        effects->addRepaint(old);
        markFullDamage("dialog placed");
    }
}

void Target::moveDialog(Window *w, const QPointF &topLeft)
{
    RectF g = w->frameGeometry();
    g.moveTopLeft(topLeft);
    w->move(clampToContent(g));
    markFullDamage("dialog moved");
}

void Target::raiseLargeDialogs()
{
    const auto list = dialogs();
    for (EffectWindow *w : list) {
        if (!dialogFits(w)) {
            workspace()->raiseWindow(w->window());
        }
    }
}

// ---------------------------------------------------------------- layout

static QSizeF surfaceBufferScale(SurfaceItem *item)
{
    if (!item || item->destinationSize().isEmpty() || item->bufferSize().isEmpty()) {
        return QSizeF(1, 1);
    }
    QSizeF src = item->bufferSourceBox().size();
    if (src.isEmpty()) {
        src = item->bufferSize();
    }
    if (item->bufferTransform().map(QSize(1, 2)).width() == 2) { // 90/270 degrees
        src.transpose();
    }
    return QSizeF(src.width() / item->destinationSize().width(), src.height() / item->destinationSize().height());
}

// Wine's Wayland driver draws the Windows title bar and borders into the
// window's surface. In framed mode (where the frame has its own title bar)
// they are cropped: a game client area of a standard size, centered at the
// bottom of a slightly larger buffer below a caption, is the Win32 client.
static QRect wineClientArea(const QSize &buffer, const QString &source)
{
    static const QSize standard[] = {
        {1920, 1080}, {1600, 1200}, {1600, 900}, {1440, 1080}, {1366, 768}, {1280, 1024}, {1280, 960}, {1280, 800}, {1280, 720},
        {1152, 864},  {1024, 768},  {1024, 600}, {1024, 576},  {960, 720},  {960, 540},   {854, 480},   {800, 600},   {800, 450},
        {720, 480},   {640, 480},   {640, 400},  {640, 360},   {320, 240},
    };
    QList<QSize> sizes;
    const QStringList explicitSize = source.split(QLatin1Char('x'));
    if (explicitSize.size() == 2) {
        sizes.append(QSize(explicitSize[0].toInt(), explicitSize[1].toInt()));
    } else {
        sizes.assign(std::begin(standard), std::end(standard));
    }
    for (const QSize &s : std::as_const(sizes)) {
        const int dw = buffer.width() - s.width();
        const int dh = buffer.height() - s.height();
        if (dw < 0 || dw > 20 || dw % 2 != 0) {
            continue;
        }
        const int border = dw / 2;
        const int caption = dh - 2 * border; // title bar height
        if (caption < 15 || caption > 48) {
            continue;
        }
        return QRect(border, dh - border, s.width(), s.height());
    }
    return QRect();
}

// Wine names windows after the program ("game.exe"), Proton started by
// Steam or a launcher may use "steam_app_<id>"; otherwise the process is
// Wine's loader (wine, wine64, wine-preloader, wine64-preloader).
bool Target::isWineWindow() const
{
    if (m_isWine < 0) {
        const QString cls = m_window->windowClass();
        bool wine = cls.endsWith(QLatin1String(".exe"), Qt::CaseInsensitive) || cls.startsWith(QLatin1String("steam_app_"));
        if (!wine && m_window->pid() > 0) {
            const QString exe = QFileInfo(QStringLiteral("/proc/%1/exe").arg(m_window->pid())).symLinkTarget();
            const QString name = QFileInfo(exe).fileName();
            wine = name == QLatin1String("wine") || name == QLatin1String("wine64") || name == QLatin1String("wine-preloader")
                || name == QLatin1String("wine64-preloader");
        }
        m_isWine = wine ? 1 : 0;
    }
    return m_isWine == 1;
}

Target::Layout Target::computeLayout() const
{
    Layout l;
    Window *win = m_window->window();
    if (!win || m_window->isDeleted() || !win->surfaceItem()) {
        return l;
    }
    l.output = win->output();
    if (!l.output) {
        return l;
    }
    const RectF client = win->clientGeometry();
    if (client.isEmpty()) {
        return l;
    }
    const QSizeF bs = surfaceBufferScale(win->surfaceItem());
    const double outScale = l.output->scale();
    l.capture = client;
    l.captureScale = bs.width();
    l.captureSize = QSize(std::max(1, int(std::lround(client.width() * bs.width()))),
                          std::max(1, int(std::lround(client.height() * bs.height()))));
    l.source = QRectF(QPointF(0, 0), QSizeF(l.captureSize));
    l.inputSize = l.captureSize;
    l.content = client;
    if (m_sourceRegion.isValid() && !m_sourceNative.isEmpty() && l.source.contains(m_sourceRegion)) {
        const double sx = l.captureSize.width() / client.width();
        const double sy = l.captureSize.height() / client.height();
        l.source = m_sourceRegion;
        l.inputSize = m_sourceNative;
        l.content = RectF(client.x() + m_sourceRegion.x() / sx, client.y() + m_sourceRegion.y() / sy, m_sourceRegion.width() / sx,
                          m_sourceRegion.height() / sy);
        l.cropped = true;
    } else if (!m_crop.isNull() && m_cropFor == l.captureSize) {
        const QRect area = QRect(QPoint(0, 0), l.captureSize).marginsRemoved(m_crop);
        if (area.width() >= 32 && area.height() >= 32) {
            const double sx = l.captureSize.width() / client.width();
            const double sy = l.captureSize.height() / client.height();
            l.source = area;
            l.inputSize = area.size();
            l.content = RectF(client.x() + area.x() / sx, client.y() + area.y() / sy, area.width() / sx, area.height() / sy);
            l.cropped = true;
        }
    } else if ((m_settings.crop == QLatin1String("auto") && (m_settings.mode == PresentMode::Framed || isWineWindow()))
               && m_settings.source != QLatin1String("full") && m_window->isWaylandClient()) {
        // also takes the menu bar, which Wine draws below the title bar.
        // Only when removing edges was asked for: "off" keeps the whole window.
        const QRect area = wineClientArea(l.captureSize, m_settings.source);
        if (area.isValid()) {
            const double sx = l.captureSize.width() / client.width();
            const double sy = l.captureSize.height() / client.height();
            l.source = area;
            l.inputSize = area.size();
            l.content = RectF(client.x() + area.x() / sx, client.y() + area.y() / sy, area.width() / sx, area.height() / sy);
            l.cropped = true;
        }
    }

    PresentMode mode = m_settings.mode;
    if (mode == PresentMode::Auto) {
        // The compositor already scales this surface up (viewporter mode
        // emulation in Wine/Xwayland): upscale in place.
        const bool scaledUp = l.inputSize.width() < l.content.width() * outScale * 0.85
            || l.inputSize.height() < l.content.height() * outScale * 0.85;
        mode = scaledUp || win->isFullScreen() ? PresentMode::Surface : m_settings.autoFallback;
    }
    if (l.cropped && mode == PresentMode::Surface) {
        // The game frame is only part of the window (Wine mode emulation):
        // present it fit to the output, with input mapped back.
        mode = PresentMode::Fullscreen;
    }
    l.mode = mode;

    const RectF out = l.output->geometryF();
    const QSizeF outDev = out.size() * outScale;
    const QSizeF cap = l.inputSize;
    const RectF content = l.content;
    switch (mode) {
    case PresentMode::Auto:
    case PresentMode::Surface:
        l.dst = content;
        l.outSize = QSize(std::lround(content.width() * outScale), std::lround(content.height() * outScale));
        break;
    case PresentMode::Fullscreen: {
        double f = std::min(outDev.width() / cap.width(), outDev.height() / cap.height());
        if (!m_settings.fillScreen) {
            f = std::min(f, 2.0);
        }
        l.outSize = QSize(std::lround(cap.width() * f), std::lround(cap.height() * f));
        const double ox = std::floor((outDev.width() - l.outSize.width()) / 2.0);
        const double oy = std::floor((outDev.height() - l.outSize.height()) / 2.0);
        l.dst = RectF(out.x() + ox / outScale, out.y() + oy / outScale, l.outSize.width() / outScale, l.outSize.height() / outScale);
        break;
    }
    case PresentMode::Windowed: {
        double k = m_settings.windowedScale;
        if (k <= 0) {
            k = std::max(1.0, std::floor(std::min(outDev.width() * 0.95 / cap.width(), outDev.height() * 0.95 / cap.height())));
        }
        l.outSize = QSize(std::lround(cap.width() * k), std::lround(cap.height() * k));
        const QSizeF size(l.outSize.width() / outScale, l.outSize.height() / outScale);
        // grow around the native window, then keep it on its output
        QPointF tl = content.center() - QPointF(size.width() / 2, size.height() / 2);
        tl.setX(std::clamp(tl.x(), out.left(), std::max(out.left(), out.right() - size.width())));
        tl.setY(std::clamp(tl.y(), out.top(), std::max(out.top(), out.bottom() - size.height())));
        // snap to the device pixel grid
        tl = QPointF(std::round(tl.x() * outScale) / outScale, std::round(tl.y() * outScale) / outScale);
        l.dst = RectF(tl, size);
        break;
    }
    case PresentMode::Framed: {
        // fit into the frame's client area, keeping the aspect ratio (the
        // frame paints the bars black)
        EffectWindow *fw = frameWindow();
        Window *frame = fw ? fw->window() : nullptr;
        if (!frame || fw->isMinimized() || !frame->output()) {
            return l; // not there (yet): the game is drawn natively
        }
        l.output = frame->output();
        const double s = l.output->scale();
        const RectF area = frame->clientGeometry();
        if (area.isEmpty()) {
            return l;
        }
        const double ar = cap.width() / cap.height();
        QSizeF size = area.size();
        if (size.width() > size.height() * ar) {
            size.setWidth(size.height() * ar);
        } else {
            size.setHeight(size.width() / ar);
        }
        QSize out(std::max(1, int(std::floor(size.width() * s))), std::max(1, int(std::floor(size.height() * s))));
        // With fractional output scales a whole logical size rarely is the
        // exact multiple of the input: the frame is made slightly larger
        // (see frameClientSize()). Use the exact size then, to not resample
        // the whole image for a pixel or two.
        const QSizeF areaDev = area.size() * s;
        const double fit = std::min(areaDev.width() / cap.width(), areaDev.height() / cap.height());
        for (const double k : {m_settings.windowedScale, std::floor(fit + 1e-6)}) {
            if (k <= 0) {
                continue;
            }
            const QSize exact(std::lround(cap.width() * k), std::lround(cap.height() * k));
            const double dx = areaDev.width() - exact.width(), dy = areaDev.height() - exact.height();
            if (!exact.isEmpty() && std::min(dx, dy) > -0.01 && std::min(dx, dy) < s + 1) {
                out = exact;
                break;
            }
        }
        const QSizeF dsize(out.width() / s, out.height() / s);
        QPointF tl = area.center() - QPointF(dsize.width() / 2, dsize.height() / 2);
        tl = QPointF(std::round(tl.x() * s) / s, std::round(tl.y() * s) / s);
        l.dst = RectF(tl, dsize);
        l.outSize = out;
        if (frame->isInteractiveResize() && m_layout.valid && m_layout.mode == PresentMode::Framed && !m_layout.outSize.isEmpty()) {
            // while the user drags, the last image is stretched; the network
            // runs again at the final size
            l.outSize = m_layout.outSize;
        }
        break;
    }
    }
    l.valid = !l.outSize.isEmpty() && !l.captureSize.isEmpty() && !l.inputSize.isEmpty();
    return l;
}

void Target::updateLayout()
{
    const Layout l = computeLayout();
    if (l == m_layout) {
        return;
    }
    const RectF oldDst = m_dst;
    const bool modeChanged = l.mode != m_layout.mode;
    if (g_kupDebug) {
        kuplog::info("debug: %s: layout valid=%d mode=%s capture=%.1f,%.1f %.1fx%.1f buffer=%dx%d input=%dx%d dst=%.1f,%.1f %.1fx%.1f out=%dx%d",
              qPrintable(m_window->caption()), l.valid, qPrintable(modeName(l.mode)), l.capture.x(), l.capture.y(), l.capture.width(),
              l.capture.height(), l.captureSize.width(), l.captureSize.height(), l.inputSize.width(), l.inputSize.height(), l.dst.x(), l.dst.y(),
              l.dst.width(), l.dst.height(), l.outSize.width(), l.outSize.height());
    }
    // only the place on screen changed (a frame being moved or resized):
    // the network output stays valid
    const bool sameContent = l.capture == m_layout.capture && l.captureSize == m_layout.captureSize && l.source == m_layout.source
        && l.inputSize == m_layout.inputSize && l.outSize == m_layout.outSize && l.mode == m_layout.mode && l.output == m_layout.output
        && l.valid == m_layout.valid;
    const QSize oldInput = m_layout.inputSize;
    m_layout = l;
    m_mode = l.mode;
    m_dst = l.dst;
    updateFrameImage();
    m_dialogTimer.start();
    if (m_frame && l.valid && !oldInput.isEmpty() && l.inputSize != oldInput) {
        QMetaObject::invokeMethod(this, &Target::refitFrame, Qt::QueuedConnection);
    }
    if (sameContent) {
        requestRepaint();
    } else {
        markFullDamage("layout");
    }
    if (oldDst.isValid()) {
        effects->addRepaint(oldDst);
    }
    if (modeChanged || (m_overlay && m_overlay->isVisible())) {
        QMetaObject::invokeMethod(this, &Target::updatePresentation, Qt::QueuedConnection);
    }
}

void Target::updatePresentation()
{
    updateFrame();
    m_dialogTimer.start(); // a window was added, activated...
    const bool want = m_layout.valid && m_mode == PresentMode::Fullscreen && isGroupActive() && !m_window->isMinimized()
        && m_window->isOnCurrentDesktop();
    if (!want) {
        if (m_overlay && m_overlay->isVisible()) {
            m_overlay->hide();
            effects->addRepaintFull();
        }
        return;
    }
    if (!m_overlay) {
        m_overlay = new OverlayWindow();
    }
    const QRect geometry = m_layout.output->geometry();
    if (m_overlay->geometry() != geometry) {
        m_overlay->setGeometry(geometry);
    }
    if (!m_overlay->isVisible()) {
        m_overlay->show();
    }
    requestRepaint();
}

EffectWindow *Target::overlayWindow() const
{
    if (!m_overlay || !m_overlay->isVisible()) {
        return nullptr;
    }
    if (!m_overlayEffectWindow) {
        m_overlayEffectWindow = effects->findWindow(m_overlay.data());
    }
    return qobject_cast<EffectWindow *>(m_overlayEffectWindow.data());
}

bool Target::overlayShown() const
{
    return overlayWindow() != nullptr;
}

QList<EffectWindow *> Target::captureWindows() const
{
    if (m_mode == PresentMode::Surface) {
        return {m_window};
    }
    // The game first: a dialog must not get lost behind it when a click
    // raises the game (KWin only keeps those above that name their parent).
    QList<EffectWindow *> list{m_window}, above;
    const auto stack = effects->stackingOrder();
    for (EffectWindow *w : stack) {
        if (w == m_window || w->isMinimized() || !w->isOnCurrentDesktop() || w->isHidden() || !inImage(w) || !w->window()->surface()
            || !w->window()->readyForPainting() || isInvisibleHelper(w->window())) {
            continue;
        }
        above.append(w);
    }
    return list + above;
}

// ---------------------------------------------------------------- frame rate

// MaxFps: true when a new game frame came too early to be upscaled now. The
// old upscaled image stays on screen and the damage is kept; a timer asks for
// a repaint when the frame may be upscaled, so the last frame of a burst is
// never lost. Layout changes (full damage) are never held back.
bool Target::throttled()
{
    if (m_settings.maxFps <= 0 || m_fullDamage) {
        m_nextFrameNs = 0;
    } else {
        const qint64 now = m_clock.nsecsElapsed();
        const qint64 interval = 1000000000LL / m_settings.maxFps;
        constexpr qint64 slack = 1000000; // 1 ms of vblank jitter
        if (now + slack < m_nextFrameNs) {
            if (!m_fpsTimer.isActive()) {
                m_fpsTimer.start(int((m_nextFrameNs - now + 999999) / 1000000));
            }
            return true;
        }
        // keep a steady cadence (deadline + interval), but do not bank time
        // after an idle stretch
        m_nextFrameNs = now - m_nextFrameNs > interval ? now + interval : m_nextFrameNs + interval;
    }
    m_fpsTimer.stop();
    ++m_upscaledFrames;
    if (!m_fpsWindow.isValid()) {
        m_fpsWindow.start();
    } else if (m_fpsWindow.elapsed() >= 1000) {
        m_measuredFps = m_upscaledFrames * 1000.0 / m_fpsWindow.restart();
        m_upscaledFrames = 0;
    }
    return false;
}

// ---------------------------------------------------------------- damage

void Target::noteTrigger(const QString &why)
{
    ++m_triggers[why];
}

bool Target::imageShown() const
{
    if (!m_layout.valid || m_window->isDeleted() || m_window->isMinimized() || !m_window->isOnCurrentDesktop()) {
        return false;
    }
    switch (m_mode) {
    case PresentMode::Fullscreen:
        return overlayShown(); // stepped aside: the game is drawn natively
    case PresentMode::Framed: {
        EffectWindow *fw = frameWindow();
        return !fw || (!fw->isMinimized() && fw->isOnCurrentDesktop());
    }
    default:
        return true;
    }
}

void Target::requestRepaint()
{
    if (!imageShown()) {
        return; // nothing of ours on screen: KWin repaints the game itself
    }
    if (m_mode == PresentMode::Fullscreen && m_overlay && m_overlay->isVisible()) {
        effects->addRepaint(m_layout.output->geometry());
    } else if (m_dst.isValid()) {
        effects->addRepaint(m_dst);
    }
}

void Target::markFullDamage(const char *why)
{
    noteTrigger(QLatin1String(why));
    m_fullDamage = true;
    m_captureNeeded = true;
    requestRepaint();
}

void Target::invalidate(const char *why)
{
    markFullDamage(why);
}

static void collectSurfaceItems(Item *item, QList<SurfaceItemWayland *> &out)
{
    if (auto s = qobject_cast<SurfaceItemWayland *>(item)) {
        out.append(s);
    }
    const auto children = item->childItems();
    for (Item *child : children) {
        collectSurfaceItems(child, out);
    }
}

void Target::trackSurfaces(const QList<EffectWindow *> &windows)
{
    QList<SurfaceItemWayland *> items;
    for (EffectWindow *w : windows) {
        if (WindowItem *wi = w->window()->windowItem()) {
            if (wi->surfaceItem()) {
                const qsizetype first = items.size();
                collectSurfaceItems(wi->surfaceItem(), items);
                for (qsizetype i = first; i < items.size(); ++i) {
                    if (SurfaceInterface *surface = items[i]->surface()) {
                        if (w == m_window) {
                            m_gameSurfaces.insert(surface);
                        }
                        m_surfaceLabels.insert(surface, w->caption().left(40) + QStringLiteral(" (") + w->windowClass().section(QLatin1Char(' '), 0, 0)
                                                            + QLatin1Char(')'));
                    }
                }
            }
        }
    }
    QSet<SurfaceInterface *> seen;
    for (SurfaceItemWayland *item : std::as_const(items)) {
        SurfaceInterface *surface = item->surface();
        if (!surface) {
            continue;
        }
        seen.insert(surface);
        if (m_surfaces.value(surface) == item) {
            continue;
        }
        m_surfaces.insert(surface, item);
        if (!m_surfaceConnections.contains(surface)) {
            m_surfaceConnections.insert(surface, connect(surface, &SurfaceInterface::damaged, this, [this, surface](const Region &r) {
                surfaceDamaged(surface, r);
            }));
            connect(surface, &QObject::destroyed, this, [this, surface]() {
                m_surfaces.remove(surface);
                m_gameSurfaces.remove(surface);
                m_surfaceLabels.remove(surface);
                m_surfaceConnections.remove(surface);
                markFullDamage("surface destroyed");
            });
        }
        // a surface that just joined: its content is new to us
        noteTrigger(QStringLiteral("surface joined"));
        m_fullDamage = true;
    }
    for (auto it = m_surfaceConnections.begin(); it != m_surfaceConnections.end();) {
        if (!seen.contains(it.key())) {
            disconnect(it.value());
            m_surfaces.remove(it.key());
            m_surfaceLabels.remove(it.key());
            m_gameSurfaces.remove(it.key());
            it = m_surfaceConnections.erase(it);
            noteTrigger(QStringLiteral("surface left"));
            m_fullDamage = true;
        } else {
            ++it;
        }
    }
}

void Target::surfaceDamaged(SurfaceInterface *surface, const Region &bufferRegion)
{
    SurfaceItem *item = m_surfaces.value(surface);
    if ((m_window->window() && surface == m_window->window()->surface()) || m_gameSurfaces.contains(surface)) {
        ++m_gameFrames;
        noteTrigger(QStringLiteral("game frame"));
    } else {
        noteTrigger(QStringLiteral("other surface: ") + m_surfaceLabels.value(surface, QStringLiteral("?")));
    }
    if (!item) {
        m_fullDamage = true;
    } else {
        const RectF local = item->mapFromBuffer(bufferRegion).boundingRect();
        const RectF scene = item->mapToScene(local);
        const QRectF r = QRectF(scene).adjusted(-1, -1, 1, 1);
        m_damage = m_damage.isNull() ? r : m_damage.united(r);
    }
    m_captureNeeded = true;
    requestCapture();
}

// A new game frame needs a paint pass to be captured in, but not a repaint of
// the whole upscaled image: many games present unchanged frames all the time.
// KWin already repaints the game window's own area for its damage; only what
// the upscaler then changes is repainted (repaintOutput), on the next frame.
void Target::requestCapture()
{
    if (!imageShown()) {
        return;
    }
    Window *game = m_window->window();
    const RectF g = game ? game->frameGeometry() : RectF();
    bool onScreen = false;
    if (g.isValid()) {
        const auto outputs = workspace()->outputs();
        for (LogicalOutput *o : outputs) {
            if (o->geometryF().intersects(g)) {
                onScreen = true;
                break;
            }
        }
    }
    if (!onScreen || m_window->isMinimized()) {
        requestRepaint(); // KWin will not repaint it for us
    }
}

void Target::repaintOutput(const QRect &outRect)
{
    if (outRect.isEmpty() || m_layout.outSize.isEmpty() || !m_dst.isValid() || !imageShown()) {
        return;
    }
    const double sx = m_dst.width() / m_layout.outSize.width();
    const double sy = m_dst.height() / m_layout.outSize.height();
    const QRectF r(m_dst.x() + outRect.x() * sx, m_dst.y() + outRect.y() * sy, outRect.width() * sx, outRect.height() * sy);
    effects->addRepaint(RectF(QRectF(r.toAlignedRect().adjusted(-1, -1, 1, 1))));
}

QRect Target::takeDamage()
{
    const QRect full(QPoint(0, 0), m_layout.captureSize);
    QRect dirty;
    if (m_fullDamage) {
        dirty = full;
    } else if (!m_damage.isNull()) {
        const double sx = m_layout.captureSize.width() / m_layout.capture.width();
        const double sy = m_layout.captureSize.height() / m_layout.capture.height();
        const QRectF d = m_damage.translated(-QPointF(m_layout.capture.x(), m_layout.capture.y()));
        dirty = QRectF(d.x() * sx, d.y() * sy, d.width() * sx, d.height() * sy).toAlignedRect().adjusted(-1, -1, 1, 1) & full;
    }
    m_fullDamage = false;
    m_damage = QRectF();
    return captureToInput(dirty);
}

// ---------------------------------------------------------------- source detection

bool Target::wantsDetection() const
{
    if (m_settings.source == QLatin1String("full")) {
        return false;
    }
    if ((m_settings.crop == QLatin1String("auto") && (m_settings.mode == PresentMode::Framed || isWineWindow()))
        && m_window->isWaylandClient() && wineClientArea(m_layout.captureSize, m_settings.source).isValid()) {
        return false; // the Win32 client area, see computeLayout()
    }
    if (m_settings.source != QLatin1String("auto")) {
        return true; // explicit game resolution
    }
    // Wine only emulates display modes in fullscreen windows
    Window *win = m_window->window();
    if (!win || !m_layout.output) {
        return false;
    }
    const RectF client = win->clientGeometry();
    const RectF out = m_layout.output->geometryF();
    const bool coversOutput = std::abs(client.x() - out.x()) < 2 && std::abs(client.y() - out.y()) < 2
        && std::abs(client.width() - out.width()) < 2 && std::abs(client.height() - out.height()) < 2;
    return coversOutput || win->isFullScreen();
}

// Explicit margins, or a Win32 menu bar found in the top rows. A size is
// checked a few times (the first frames may be a loading screen); once a bar
// is found it stays for that window size.
void Target::updateCrop()
{
    const QSize size = m_layout.captureSize;
    QMargins crop;
    if (m_settings.crop == QLatin1String("off") || (m_settings.crop == QLatin1String("auto") && !isWineWindow())) {
        // nothing (menu bars are only looked for in Wine windows)
    } else if (m_settings.crop != QLatin1String("auto")) {
        const QStringList v = m_settings.crop.split(QLatin1Char(','));
        const auto at = [&](int i) {
            return int(std::lround(v.value(i).toDouble() * m_layout.captureScale));
        };
        crop = v.size() == 4 ? QMargins(at(3), at(0), at(1), at(2)) : QMargins(0, at(0), 0, 0);
    } else {
        if (m_cropFor == size && (!m_crop.isNull() || m_cropChecks >= 5)) {
            return; // decided for this size
        }
        if (m_cropFor == size && m_lastCropCheck.isValid() && m_lastCropCheck.elapsed() < 1000) {
            return;
        }
        if (m_cropFor != size) {
            m_cropChecks = 0;
        }
        ++m_cropChecks;
        m_lastCropCheck.start();
        QImage img(size, QImage::Format_RGBA8888);
        GLFramebuffer::pushFramebuffer(m_captureFbo.get());
        glReadPixels(0, 0, size.width(), size.height(), GL_RGBA, GL_UNSIGNED_BYTE, img.bits());
        GLFramebuffer::popFramebuffer();
        img = img.flipped(Qt::Vertical);
        const int bar = kup::detectMenuBar(img.copy(0, 0, size.width(), std::min(size.height(), 64)), size);
        const int edge = bar > 0 ? kup::detectClientEdge(img, bar) : 0;
        crop = QMargins(edge, bar + edge, edge, edge);
    }
    if (crop == m_crop && size == m_cropFor) {
        return;
    }
    const bool changed = crop != m_crop;
    m_crop = crop;
    m_cropFor = size;
    if (changed) {
        kuplog::info("crop %s: top %d, right %d, bottom %d, left %d (%s)", qPrintable(m_window->caption()), crop.top(), crop.right(),
                     crop.bottom(), crop.left(), m_settings.crop == QLatin1String("auto") ? "menu bar" : "setting");
        updateLayout();
        m_primary.reset();
        m_preview.reset();
        QString error;
        ensureUpscalers(&error);
    }
}

void Target::detectSource()
{
    m_detectPending = false;
    m_lastDetect.start();
    const QSize size = m_layout.captureSize;
    QImage img(size, QImage::Format_RGBA8888);
    GLFramebuffer::pushFramebuffer(m_captureFbo.get());
    glReadPixels(0, 0, size.width(), size.height(), GL_RGBA, GL_UNSIGNED_BYTE, img.bits());
    GLFramebuffer::popFramebuffer();
    img = img.flipped(Qt::Vertical);

    const kup::SourceDetection d = kup::detectSource(img);
    if (!d.ok) {
        return; // black frame (loading?): keep what we have
    }
    QRectF region;
    QSize native;
    bool confident = d.confident;
    const QStringList explicitSize = m_settings.source.split(QLatin1Char('x'));
    if (m_settings.source != QLatin1String("auto") && explicitSize.size() == 2) {
        native = QSize(explicitSize[0].toInt(), explicitSize[1].toInt());
        region = d.content;
        confident = true;
    } else if (d.confident) {
        native = d.native;
        region = d.content;
    } else {
        // unproven: leave the frame alone rather than risk a wrong crop
        m_sourceConfident = false;
        return;
    }
    if (QRectF(region) == QRectF(QPointF(0, 0), QSizeF(size)) && native == size) {
        region = QRectF();
        native = QSize();
    }
    m_sourceConfident = confident;
    if (d.linear != m_sourceLinear || d.phase != m_sourcePhase) {
        m_sourceLinear = d.linear;
        m_sourcePhase = d.phase;
        m_fullDamage = true;
    }
    if (region != m_sourceRegion || native != m_sourceNative) {
        kuplog::info("source %s: content %dx%d+%d+%d, game resolution %dx%d", qPrintable(m_window->caption()),
              int(region.width()), int(region.height()), int(region.x()), int(region.y()), native.width(), native.height());
        m_sourceRegion = region;
        m_sourceNative = native;
        updateLayout();
        m_primary.reset(); // the preview decision depends on the input size
        m_preview.reset();
        QString error;
        ensureUpscalers(&error);
    }
}

QRect Target::captureToInput(const QRect &r) const
{
    if (!m_layout.cropped || r.isEmpty()) {
        return r;
    }
    const QRectF s = m_layout.source;
    const double fx = m_layout.inputSize.width() / s.width();
    const double fy = m_layout.inputSize.height() / s.height();
    const QRectF mapped((r.x() - s.x()) * fx, (r.y() - s.y()) * fy, r.width() * fx, r.height() * fy);
    return mapped.toAlignedRect().adjusted(-1, -1, 1, 1) & QRect(QPoint(0, 0), m_layout.inputSize);
}

// ---------------------------------------------------------------- processing

bool Target::ensureUpscalers(QString *error)
{
    if (m_primary) {
        return true;
    }
    ModelRegistry &registry = m_effect->models();
    m_primaryModel = registry.get(m_settings.model, error);
    if (!m_primaryModel) {
        return false;
    }
    m_primary = kup::Upscaler::create(m_primaryModel->net, m_primaryModel->model, m_settings.upscaler, error);
    if (!m_primary) {
        return false;
    }
    m_freshUpscalers = true;
    m_fullDamage = true;
    m_captureNeeded = true;
    // A preview model is only needed when the primary cannot keep up with a
    // full-frame change inside the frame budget.
    m_preview.reset();
    m_previewModel.reset();
    if (m_layout.valid && estimateMs(QRect(QPoint(0, 0), m_layout.inputSize), m_primaryModel.get()) > m_settings.refineBudgetMs) {
        QString name = m_settings.previewModel;
        if (name == QLatin1String("auto")) {
            name = registry.defaultPreview();
        }
        if (name.isEmpty() || name == m_settings.model) {
            name = QStringLiteral("none");
        }
        QString previewError;
        m_previewModel = registry.get(name, &previewError);
        if (m_previewModel) {
            m_preview = kup::Upscaler::create(m_previewModel->net, m_previewModel->model, m_settings.upscaler, &previewError);
        }
        if (!m_preview) {
            kuplog::warning("preview model %s: %s", qPrintable(name), qPrintable(previewError));
            m_previewModel.reset();
        }
    }
    return true;
}

double Target::estimateMs(const QRect &rect, const LoadedModel *model) const
{
    if (!model || !model->net) {
        return 0.1;
    }
    // stages chained until the target size is reached
    double factor = 0;
    QSizeF cur = m_layout.inputSize;
    double area = 1;
    for (int n = 0; n < m_settings.upscaler.maxStages; ++n) {
        if (m_layout.outSize.width() <= cur.width() * m_settings.upscaler.stageThreshold
            && m_layout.outSize.height() <= cur.height() * m_settings.upscaler.stageThreshold) {
            break;
        }
        factor += area;
        area *= 4;
        cur *= 2;
    }
    const int copies = (m_settings.upscaler.perChannel && model->model.color != kup::ColorMode::Rgb) ? 3 : 1;
    const int r = model->net->receptiveRadius();
    const double px = double(rect.width() + 2 * r) * (rect.height() + 2 * r);
    return px * model->macsPerPixel * factor * copies / m_settings.gpuMacPerMs;
}

bool Target::capture(const QList<EffectWindow *> &windows)
{
    const QSize size = m_layout.captureSize;
    if (!m_captureTexture || m_captureTexture->size() != size) {
        m_captureFbo.reset();
        m_captureTexture = GLTexture::allocate(GL_RGBA8, size);
        if (!m_captureTexture) {
            m_error = QStringLiteral("failed to allocate capture texture");
            return false;
        }
        m_captureTexture->setFilter(GL_NEAREST);
        // GLTexture applies filters lazily on its own bind(); the compute
        // shaders bind the raw id, and a mipmap min filter would make the
        // texture incomplete (texelFetch returns 0).
        {
            GLint previous = 0;
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
            glBindTexture(GL_TEXTURE_2D, m_captureTexture->texture());
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
            glBindTexture(GL_TEXTURE_2D, previous);
        }
        m_captureFbo = std::make_unique<GLFramebuffer>(m_captureTexture.get());
        if (!m_captureFbo->valid()) {
            m_error = QStringLiteral("capture framebuffer incomplete");
            m_captureFbo.reset();
            m_captureTexture.reset();
            return false;
        }
        m_fullDamage = true;
    }

    RenderDevice *device = Compositor::self()->primaryDevice();
    ItemRenderer *renderer = kwinApp()->scene()->renderer(device);
    if (!renderer) {
        m_error = QStringLiteral("no item renderer");
        return false;
    }
    RenderTarget renderTarget(m_captureFbo.get());
    RenderViewport viewport(m_layout.capture, m_layout.captureScale, renderTarget, QPoint());

    GLFramebuffer::pushFramebuffer(m_captureFbo.get());
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    bool ok = true;
    for (EffectWindow *w : windows) {
        WindowItem *item = w->window()->windowItem();
        if (!item) {
            continue;
        }
        const bool main = w == m_window;
        ok = renderer->renderItem(renderTarget, viewport, item, Scene::PAINT_WINDOW_TRANSFORMED, Region::infinite(), WindowPaintData{},
                                  [item, main](Item *i) {
                                      return i == static_cast<Item *>(item->shadowItem()) || (main && i == static_cast<Item *>(item->decorationItem()));
                                  },
                                  {})
            && ok;
    }
    GLFramebuffer::popFramebuffer();
    return ok;
}

void Target::update()
{
    const bool shown = imageShown();
    if (shown && !m_wasShown) {
        // back on screen: whatever changed meanwhile is compared again
        m_fullDamage = true;
    }
    m_wasShown = shown;
    if (!shown) {
        return; // damage keeps collecting until the image is shown again
    }
    if (!m_error.isEmpty() && !m_primary) {
        return; // failed permanently until settings change
    }
    QElapsedTimer timer;
    timer.start();
    collectGpuTimes();
    GpuQuery *gpu = nullptr;
    const auto startGpuTimer = [&]() {
        if (gpu || !m_effect->measuringUsage()) {
            return;
        }
        if (m_gpuTimerSupport < 0) {
            m_gpuTimerSupport = epoxy_is_desktop_gl() ? (epoxy_gl_version() >= 33 || epoxy_has_gl_extension("GL_ARB_timer_query"))
                                                      : epoxy_has_gl_extension("GL_EXT_disjoint_timer_query");
            if (!m_gpuTimerSupport) {
                kuplog::info("no GPU timer queries: the stats show CPU time");
            }
        }
        ++m_gpuRuns;
        GpuQuery &q = m_gpuQueries[m_gpuQueryNext];
        if (!m_gpuTimerSupport || q.pending) {
            return; // results still outstanding: skip this frame
        }
        if (!q.begin) {
            glGenQueriesEXT(1, &q.begin);
            glGenQueriesEXT(1, &q.end);
        }
        GLint disjoint = 0; // reading the flag resets it
        glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
        glQueryCounterEXT(q.begin, GL_TIMESTAMP_EXT);
        gpu = &q;
    };
    const auto stopGpuTimer = [&]() {
        if (gpu) {
            glQueryCounterEXT(gpu->end, GL_TIMESTAMP_EXT);
            gpu->pending = true;
            m_gpuQueryNext = (m_gpuQueryNext + 1) % 4;
            gpu = nullptr;
        }
    };

    if (!ensureUpscalers(&m_error)) {
        kuplog::warning("%s", qPrintable(m_error));
        return;
    }

    const QList<EffectWindow *> windows = captureWindows();
    trackSurfaces(windows);
    if ((m_captureNeeded || m_fullDamage) && !throttled()) {
        startGpuTimer();
        if (!capture(windows)) {
            stopGpuTimer();
            kuplog::warning("capture failed: %s", qPrintable(m_error));
            return;
        }
        m_captureNeeded = false;
        if (wantsDetection()) {
            if (m_detectPending || !m_lastDetect.isValid() || m_lastDetect.elapsed() > (m_sourceConfident ? 10000 : 2000)) {
                detectSource();
            }
        } else {
            if (m_sourceRegion.isValid()) {
                m_sourceRegion = QRectF();
                m_sourceNative = QSize();
                updateLayout();
            }
            updateCrop();
        }
        const QRect dirty = takeDamage();
        const QSize in = m_layout.inputSize;
        const QSize out = m_layout.outSize;
        if (m_layout.cropped) {
            if (!m_extractor) {
                m_extractor = std::make_unique<kup::SourceExtractor>();
                if (!m_extractor->init(&m_error)) {
                    m_extractor.reset();
                    kuplog::warning("%s", qPrintable(m_error));
                    return;
                }
            }
            if (m_sourceTextureSize != in) {
                if (m_sourceTexture) {
                    glDeleteTextures(1, &m_sourceTexture);
                }
                m_sourceTexture = kup::createTexture2D(GL_RGBA8, in.width(), in.height());
                m_sourceTextureSize = in;
            }
            m_extractor->run(m_captureTexture->texture(), m_layout.captureSize, true, m_layout.source, m_sourceLinear, m_sourcePhase, m_sourceTexture,
                             in, dirty);
            m_input = m_sourceTexture;
            m_inputFlip = false;
        } else {
            m_input = m_captureTexture->texture();
            m_inputFlip = true;
        }
        const GLuint input = m_input;
        const bool flip = m_inputFlip;
        QRegion changed = filterUnchanged(dirty);
        if (m_freshUpscalers) {
            // a still picture would otherwise stay empty in the new upscaler
            changed = QRegion(QRect(QPoint(0, 0), in));
            m_freshUpscalers = false;
        }
        m_lastChangedPixels = 0;
        for (const QRect &r : changed) {
            m_lastChangedPixels += qint64(r.width()) * r.height();
        }
        // a few separate changes (text box, cursor) are processed one by one
        QList<QRect> parts;
        if (changed.rectCount() <= 8) {
            for (const QRect &r : changed) {
                parts.append(r);
            }
        } else {
            parts.append(changed.boundingRect());
        }
        for (const QRect &dirty : std::as_const(parts)) {
        const bool fullFrame = dirty == QRect(QPoint(0, 0), in);
        if (!dirty.isEmpty()) {
            if (m_preview && (fullFrame || estimateMs(dirty, m_primaryModel.get()) > m_settings.refineBudgetMs)) {
                // Too expensive for one frame: the preview covers it until the
                // primary has refined it (big changes also restart the settle
                // time, so animations do not waste refinement work).
                if (fullFrame || m_primary->outputSize() != out) {
                    m_primary->reset(in, flip, out, true);
                    m_pending = QRegion(QRect(QPoint(0, 0), in));
                } else {
                    m_pending += dirty;
                }
                m_settled = false;
                m_settleTimer.start(m_settings.settleMs);
                QRect od;
                m_preview->process(input, in, flip, dirty, out, true, &od);
                m_outDirty |= od;
            } else {
                QRect od;
                m_primary->process(input, in, flip, dirty, out, true, &od);
                m_outDirty |= od;
                if (m_preview) {
                    m_preview->process(input, in, flip, dirty, out, true, &od);
                }
            }
        }
        }
    }
    if (!m_pending.isEmpty()) {
        startGpuTimer();
        refine();
    }
    stopGpuTimer();
    if (!m_outDirty.isEmpty()) {
        repaintOutput(m_outDirty); // shown in full on the next frame
        frameImageChanged();
        m_outDirty = QRect();
    }
    m_lastCpuMs = timer.nsecsElapsed() / 1e6;
    ++m_frames;
}

QRegion Target::filterUnchanged(const QRect &dirty)
{
    const QSize in = m_layout.inputSize;
    if (dirty.isEmpty()) {
        return QRegion();
    }
    const bool fresh = !m_previous || m_previousSize != in || m_previousFlip != m_inputFlip;
    if (fresh) {
        if (m_previous) {
            glDeleteTextures(1, &m_previous);
        }
        m_previous = kup::createTexture2D(GL_RGBA8, in.width(), in.height());
        m_previousSize = in;
        m_previousFlip = m_inputFlip;
    }
    if (!m_changes) {
        m_changes = std::make_unique<kup::ChangeDetector>();
        QString error;
        if (!m_changes->init(&error)) {
            kuplog::warning("%s", qPrintable(error));
            m_changes.reset();
        }
    }
    if (!m_changes) {
        return QRegion(QRect(QPoint(0, 0), in));
    }
    // also brings m_previous up to date with what the upscalers will see
    const QRegion changed = m_changes->run(m_input, m_previous, in, m_inputFlip, fresh ? QRect(QPoint(0, 0), in) : dirty);
    return fresh ? QRegion(QRect(QPoint(0, 0), in)) : changed;
}

void Target::refine()
{
    if (!m_settled || !m_primary) {
        return;
    }
    if (m_lastRefine.isValid() && m_lastRefine.elapsed() < 4) {
        return; // one chunk per frame, even with several outputs
    }
    m_lastRefine.start();
    const GLuint input = m_input;
    const QSize in = m_layout.inputSize;
    const QSize out = m_layout.outSize;
    double budget = m_settings.refineBudgetMs;
    // horizontal strips of the pending area, as many as fit in the budget
    while (!m_pending.isEmpty() && budget > 0) {
        const QRect r = *m_pending.begin();
        const double perRow = std::max(1e-6, estimateMs(QRect(0, 0, r.width(), 1), m_primaryModel.get()));
        const int r2 = 2 * (m_primaryModel->net ? m_primaryModel->net->receptiveRadius() : 0);
        // estimateMs(w x h) ~ perRow * (h + 2r) / (1 + 2r)
        const double rowCost = perRow / (1 + r2);
        int rows = int(budget / rowCost) - r2;
        rows = std::clamp(rows, 8, r.height());
        const QRect strip(r.x(), r.y(), r.width(), rows);
        QRect od;
        m_primary->process(input, in, m_inputFlip, strip, out, true, &od);
        m_pending -= strip;
        budget -= rowCost * (rows + r2);
    }
    requestRepaint(); // shows the primary once done, or keeps refining
    if (m_pending.isEmpty()) {
        frameImageChanged();
    }
}

GLuint Target::currentOutput() const
{
    // whole-frame view for DumpFrame: the preview until refinement is done
    if (m_preview && !m_pending.isEmpty()) {
        return m_preview->outputTexture();
    }
    return m_primary ? m_primary->outputTexture() : 0;
}

// ---------------------------------------------------------------- painting

void Target::prePaintWindow(EffectWindow *w, int &mask)
{
    switch (m_mode) {
    case PresentMode::Windowed:
        if (w == m_window) {
            mask |= Effect::PAINT_WINDOW_TRANSFORMED; // paints outside of its geometry
        } else if (isMember(w)) {
            mask |= Effect::PAINT_WINDOW_TRANSLUCENT; // drawn into the main image, must not occlude it
        }
        break;
    case PresentMode::Framed:
        if (!m_layout.valid || !frameWindow()) {
            break;
        }
        if (inImage(w)) {
            mask |= Effect::PAINT_WINDOW_TRANSLUCENT; // not painted, must not occlude
        }
        break;
    case PresentMode::Fullscreen:
        if (!overlayShown()) {
            break;
        }
        if (w == m_window) {
            mask |= Effect::PAINT_WINDOW_TRANSFORMED; // covers the whole output
        } else if (isMember(w) || w == overlayWindow() || hiddenByFullscreen(w)) {
            mask |= Effect::PAINT_WINDOW_TRANSLUCENT; // not painted, must not occlude
        }
        break;
    default:
        break;
    }
}

bool Target::paintWindow(const RenderTarget &renderTarget, const RenderViewport &viewport, EffectWindow *w, int mask,
                         const Region &deviceRegion, WindowPaintData &data)
{
    if (m_frameCheck.active && w == m_window) {
        ++m_frameCheck.windowCalls;
        m_frameCheck.windowRegion |= deviceRegion;
        m_frameCheck.windowMask = mask;
    }
    // An output that does not match the layout yet (the window was just
    // resized or rescaled) is still drawn, stretched, until the next update:
    // falling back to the native window for a frame would let whatever lies
    // beneath the enlarged image show through.
    if (!m_layout.valid || !m_primary || m_primary->outputTexture() == 0) {
        if (w == m_window) {
            debugPaintState(!m_layout.valid ? "native: layout invalid" : "native: no output yet");
        }
        return false;
    }
    switch (m_mode) {
    case PresentMode::Auto:
    case PresentMode::Surface:
        if (w != m_window) {
            return false;
        }
        // decoration and shadow natively, then the client area on top
        if (!effects->paintWindow(renderTarget, viewport, w, mask, deviceRegion, data)) {
            return true;
        }
        return paintTexture(renderTarget, viewport, deviceRegion, false);
    case PresentMode::Fullscreen: {
        EffectWindow *overlay = overlayWindow();
        if (!overlay) {
            return false;
        }
        // The image is drawn in the game's place in the stacking order, and
        // the windows above it on this output are left out, like for a real
        // fullscreen window. The overlay itself (only there to keep the
        // pointer focus) draws nothing: KWin puts internal windows above
        // on-screen displays, which must stay visible.
        if (w == overlay) {
            return true;
        }
        if (w == m_window) {
            paintTexture(renderTarget, viewport, deviceRegion, true);
            return true;
        }
        if (inImage(w)) {
            return true;
        }
        return hiddenByFullscreen(w);
    }
    case PresentMode::Windowed:
        if (w == m_window) {
            paintTexture(renderTarget, viewport, deviceRegion, false);
            return true;
        }
        return inImage(w);
    case PresentMode::Framed: {
        EffectWindow *fw = frameWindow();
        if (!fw) {
            return false;
        }
        if (w == fw) {
            // While an animation (opening, minimizing, ...) transforms the
            // frame, KWin draws the image as a part of it (m_frameImage).
            const bool animated = data.opacity() < 1.0 || data.xScale() != 1.0 || data.yScale() != 1.0 || !data.translation().isNull();
            // title bar and black client area natively, the image on top
            if (m_frameImage) {
                m_frameImage->setPainted(animated);
            }
            const bool ok = effects->paintWindow(renderTarget, viewport, w, mask, deviceRegion, data);
            if (m_frameImage) {
                m_frameImage->setPainted(true);
            }
            if (!ok || animated) {
                return true;
            }
            paintTexture(renderTarget, viewport, deviceRegion, false);
            return true;
        }
        // hidden under the frame, or part of the image
        return inImage(w);
    }
    }
    return false;
}

EffectWindow *Target::imageWindow() const
{
    if (m_mode == PresentMode::Framed) {
        if (EffectWindow *fw = frameWindow()) {
            return fw;
        }
    }
    return m_window;
}

// ---------------------------------------------------------------- framed mode

EffectWindow *Target::frameWindow() const
{
    return m_frame ? m_frame->window() : nullptr;
}

bool Target::isFrame(EffectWindow *w) const
{
    return m_frame && m_frame->owns(w);
}

bool Target::claimFrame(EffectWindow *w)
{
    return m_frame && m_frame->claim(w);
}

QString Target::saveIcon() const
{
    const QIcon icon = m_window->icon();
    if (icon.isNull()) {
        return QString();
    }
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation) + QStringLiteral("/kwin-neural-upscaler");
    if (!QDir().mkpath(dir)) {
        return QString();
    }
    const QString path = dir + QStringLiteral("/icon-%1.png").arg(m_pid);
    return icon.pixmap(QSize(128, 128)).toImage().save(path) ? path : QString();
}
// The frame's first size: like windowed mode, but always inside the work
// area (logical pixels).
QSize Target::frameClientSize(LogicalOutput *out) const
{
    Window *game = m_window->window();
    const double s = out->scale();
    const QSizeF cap = !m_layout.inputSize.isEmpty() ? QSizeF(m_layout.inputSize) : game->clientGeometry().size() * s;
    const RectF area = workspace()->clientArea(MaximizeArea, game, out);
    const QSizeF areaDev = area.size() * s * 0.9;
    double k = m_settings.windowedScale;
    if (k <= 0) {
        k = std::max(1.0, std::floor(std::min(areaDev.width() / cap.width(), areaDev.height() / cap.height())));
    }
    k = std::min(k, std::min(areaDev.width() / cap.width(), areaDev.height() / cap.height()));
    const QSizeF minSize = game->frameGeometry().size();
    // rounded up, so that the exact size in device pixels always fits
    // (computeLayout() leaves out the excess)
    const auto logical = [s](double device) {
        return std::ceil(std::round(device) / s - 1e-6);
    };
    return QSize(std::max(std::ceil(minSize.width()), logical(cap.width() * k)),
                 std::max(std::ceil(minSize.height()), logical(cap.height() * k)));
}

// The picture's size changed (a menu bar found and cropped): a frame the
// user has not resized follows it, staying centered.
void Target::refitFrame()
{
    Window *frame = m_frame ? m_frame->client() : nullptr;
    if (!frame || m_window->isDeleted() || !frame->output() || frame->isFullScreen() || frame->requestedMaximizeMode() != MaximizeRestore
        || frame->isInteractiveMove() || frame->isInteractiveResize()) {
        return;
    }
    const QSizeF current = frame->clientGeometry().size();
    if (std::abs(current.width() - m_frameRequestedSize.width()) > 1 || std::abs(current.height() - m_frameRequestedSize.height()) > 1) {
        return; // resized by the user
    }
    const QSize client = frameClientSize(frame->output());
    if (client == m_frameRequestedSize) {
        return;
    }
    m_frameRequestedSize = client;
    const QSizeF size = frame->clientSizeToFrameSize(QSizeF(client));
    const QPointF center = frame->frameGeometry().center();
    frame->moveResize(RectF(center - QPointF(std::round(size.width() / 2), std::round(size.height() / 2)), size));
}


void Target::updateFrame()
{
    const bool want = m_settings.mode == PresentMode::Framed && !m_window->isDeleted();
    if (!want) {
        destroyFrame();
        return;
    }
    if (m_frame) {
        return;
    }
    Window *game = m_window->window();
    LogicalOutput *out = game->output();
    if (!out) {
        return;
    }

    const QSizeF minSize = game->frameGeometry().size();
    const QSize client = frameClientSize(out);
    m_frameRequestedSize = client;
    const QPointF center = m_layout.valid ? m_layout.content.center() : game->clientGeometry().center();

    m_saved = SavedState{
        .valid = true,
        .skipTaskbar = game->skipTaskbar(),
        .skipSwitcher = game->skipSwitcher(),
        .skipPager = game->skipPager(),
        .keepBelow = game->keepBelow(),
    };
    // The frame stands for the game in the taskbar and the task switcher.
    // Kept below, the hidden game cannot take clicks meant for other windows.
    updateListed();
    game->setKeepBelow(true);
    // Wine's X11 driver writes its own window state when the game gets the
    // focus, which lists the game again.
    m_hideCount = 0;
    for (const auto signal : {&Window::skipTaskbarChanged, &Window::skipSwitcherChanged, &Window::skipPagerChanged}) {
        m_frameConnections << connect(game, signal, this, &Target::keepGameHidden);
    }
    // helper windows that are added later
    m_frameConnections << connect(workspace(), &Workspace::windowAdded, this, &Target::keepGameHidden);
    m_focusInside = isGroupActive();

    m_frame = std::make_unique<Frame>(m_window->caption(), client, QSize(std::ceil(minSize.width()), std::ceil(minSize.height())), center,
                                      saveIcon(), m_pid);
    connect(m_frame.get(), &Frame::closeRequested, this, [this]() {
        if (!m_window->isDeleted()) {
            m_window->window()->closeWindow();
        }
    });
    connect(m_frame.get(), &Frame::failedChanged, this, [this]() {
        // fall back to the windowed mode (after this signal returns)
        QTimer::singleShot(0, this, [this]() {
            if (m_frame && m_frame->failed()) {
                m_effect->osd(QStringLiteral("Upscaler: the frame window failed, using windowed mode"));
                m_settings.mode = PresentMode::Windowed;
                destroyFrame();
                updateLayout();
                markFullDamage("frame failed");
            }
        });
    });
    connect(m_frame.get(), &Frame::appeared, this, [this]() {
        Window *frame = m_frame->client();
        Window *game = m_window->window();
        m_frameConnections << connect(frame, &Window::minimizedChanged, this, [this]() {
            syncMinimized(true);
        });
        m_frameConnections << connect(frame, &Window::desktopsChanged, this, [this]() {
            Window *frame = m_frame ? m_frame->client() : nullptr;
            if (frame && !m_window->isDeleted() && m_window->window()->desktops() != frame->desktops()) {
                m_window->window()->setDesktops(frame->desktops());
            }
        });
        m_frameConnections << connect(frame, &Window::frameGeometryChanged, this, [this]() {
            placeGameUnderFrame();
            updateFrameImage();
            requestRepaint();
        });
        m_frameConnections << connect(frame, &Window::interactiveMoveResizeFinished, this, [this]() {
            placeGameUnderFrame();
            requestRepaint();
        });
        m_frameConnections << connect(game, &Window::captionChanged, this, [this]() {
            if (m_frame && !m_window->isDeleted()) {
                m_frame->setTitle(m_window->caption());
            }
        });
        m_frameConnections << connect(game, &Window::frameGeometryChanged, this, [this](const RectF &old) {
            if (!m_frame || m_window->isDeleted()) {
                return;
            }
            const QSizeF size = m_window->window()->frameGeometry().size();
            if (size != old.size()) {
                m_frame->setMinimumSize(QSize(std::ceil(size.width()), std::ceil(size.height())));
                placeGameUnderFrame();
            }
        });
        m_frameConnections << connect(game, &Window::minimizedChanged, this, [this]() {
            syncMinimized(false);
        });
        if (game->desktops() != frame->desktops()) {
            game->setDesktops(frame->desktops());
        }
        placeGameUnderFrame();
        if (isGroupActive()) {
            workspace()->raiseWindow(frame);
        } else if (effects->activeWindow() == frameWindow()) {
            forwardActivation(); // KWin focused the new window before it was ours
        }
        updateListed();
        syncFrameActive();
        updateLayout();
        markFullDamage("frame appeared");
    });
}

// Window screenshots, screencasts and thumbnails of the frame show the image
// through this item: they do not go through paintWindow().
void Target::updateFrameImage()
{
    Window *frame = m_frame ? m_frame->client() : nullptr;
    WindowItem *item = frame ? frame->windowItem() : nullptr;
    if (!item || m_mode != PresentMode::Framed || !m_layout.valid) {
        return;
    }
    if (!m_frameImage) {
        m_frameImage = std::make_unique<FrameImage>(item->windowContainer(), [this](QSize *size) -> GLuint {
            const GLuint tex = currentOutput();
            if (tex) {
                *size = tex == m_primary->outputTexture() ? m_primary->outputSize() : m_preview->outputSize();
            }
            return tex;
        });
    }
    m_frameImage->setRect(m_dst.translated(-frame->pos()));
}

// Lets thumbnails and window screencasts of the frame follow the game.
void Target::frameImageChanged()
{
    if (!m_frameImage) {
        return;
    }
    // not from inside a frame being painted
    QMetaObject::invokeMethod(this, [this]() {
        if (Window *frame = m_frame ? m_frame->client() : nullptr) {
            Q_EMIT frame->damaged(frame);
        }
    }, Qt::QueuedConnection);
}

// whether the flags are not what updateListed() sets
static bool listedWrong(const Window *game, bool inSwitcher)
{
    return !game->skipTaskbar() || !game->skipPager() || game->skipSwitcher() == inSwitcher;
}

void Target::updateListed()
{
    if (!m_saved.valid || m_window->isDeleted()) {
        return;
    }
    Window *game = m_window->window();
    game->setSkipTaskbar(true);
    game->setSkipPager(true);
    // The task switcher starts at the active window. If that is not listed,
    // the first Alt+Tab goes to the first entry, the game's own frame. So
    // while the game has the focus, it is listed in place of the frame (and
    // one of its dialogs in place of both).
    Window *active = workspace()->activeWindow();
    game->setSkipSwitcher(active != game);
    if (Window *frame = m_frame ? m_frame->client() : nullptr) {
        frame->setSkipSwitcher(active == game || (isMember(active) && !active->skipSwitcher()));
    }
    updateHelpers();
}

bool Target::isInvisibleHelper(const Window *w) const
{
    if (w == m_window->window() || !isMember(const_cast<Window *>(w)) || !w->isClient() || w->isUnmanaged() || w->isPopupWindow()) {
        return false;
    }
    // Only what nobody can see: a real second window keeps its entry.
    const QSizeF size = w->clientGeometry().size();
    return size.width() < 16 && size.height() < 16;
}

bool Target::helpersListedWrong() const
{
    for (const Helper &h : m_helpers) {
        if (h.window && !h.window->isDeleted() && !isInvisibleHelper(h.window)) {
            return true; // it became a real window
        }
    }
    const auto windows = workspace()->windows();
    return std::any_of(windows.begin(), windows.end(), [this](const Window *w) {
        return isInvisibleHelper(w) && listedWrong(w, false);
    });
}

void Target::updateHelpers()
{
    for (qsizetype i = m_helpers.size() - 1; i >= 0; --i) {
        const Window *w = m_helpers[i].window;
        if (!w || w->isDeleted() || !isInvisibleHelper(w)) {
            restoreHelper(m_helpers.takeAt(i));
        }
    }
    const auto windows = workspace()->windows();
    for (Window *w : windows) {
        if (!isInvisibleHelper(w) || !listedWrong(w, false)) {
            continue;
        }
        const bool known = std::any_of(m_helpers.cbegin(), m_helpers.cend(), [w](const Helper &h) {
            return h.window == w;
        });
        if (!known) {
            Helper h;
            h.window = w;
            h.saved.skipTaskbar = w->skipTaskbar();
            h.saved.skipSwitcher = w->skipSwitcher();
            h.saved.skipPager = w->skipPager();
            for (const auto signal : {&Window::skipTaskbarChanged, &Window::skipSwitcherChanged, &Window::skipPagerChanged}) {
                h.connections << connect(w, signal, this, &Target::keepGameHidden);
            }
            h.connections << connect(w, &Window::frameGeometryChanged, this, &Target::keepGameHidden);
            m_helpers.append(h);
        }
        w->setSkipTaskbar(true);
        w->setSkipSwitcher(true);
        w->setSkipPager(true);
    }
}

void Target::restoreHelper(const Helper &h)
{
    for (const auto &c : h.connections) {
        disconnect(c);
    }
    if (h.window && !h.window->isDeleted()) {
        h.window->setSkipTaskbar(h.saved.skipTaskbar);
        h.window->setSkipSwitcher(h.saved.skipSwitcher);
        h.window->setSkipPager(h.saved.skipPager);
    }
}

void Target::restoreHelpers()
{
    const QList<Helper> helpers = std::exchange(m_helpers, {});
    for (const Helper &h : helpers) {
        restoreHelper(h);
    }
}

void Target::keepGameHidden()
{
    if (m_hidePending) {
        return;
    }
    m_hidePending = true;
    // not while KWin is still applying the program's request
    QTimer::singleShot(0, this, [this]() {
        m_hidePending = false;
        if (!m_frame || !m_saved.valid || m_window->isDeleted()) {
            return;
        }
        const Window *game = m_window->window();
        if (!listedWrong(game, workspace()->activeWindow() == game) && !helpersListedWrong()) {
            return;
        }
        // a program that insists would otherwise keep KWin busy forever
        if (!m_hideTimer.isValid() || m_hideTimer.elapsed() > 1000) {
            m_hideTimer.start();
            m_hideCount = 0;
        }
        if (++m_hideCount > 20) {
            if (m_hideCount == 21) {
                kuplog::warning("the game keeps listing itself in the taskbar");
            }
            return;
        }
        updateListed();
    });
}

void Target::destroyFrame()
{
    for (const auto &c : std::as_const(m_frameConnections)) {
        disconnect(c);
    }
    m_frameConnections.clear();
    if (m_frameImage) {
        effects->makeOpenGLContextCurrent();
        m_frameImage.reset();
    }
    if (m_frame) {
        m_frame.reset();
        effects->addRepaintFull();
    }
    restoreHelpers();
    if (m_saved.valid && !m_window->isDeleted()) {
        Window *game = m_window->window();
        game->setKeepBelow(m_saved.keepBelow);
        game->setSkipTaskbar(m_saved.skipTaskbar);
        game->setSkipSwitcher(m_saved.skipSwitcher);
        game->setSkipPager(m_saved.skipPager);
    }
    m_saved.valid = false;
}

void Target::placeGameUnderFrame()
{
    Window *frame = m_frame ? m_frame->client() : nullptr;
    if (!frame || m_window->isDeleted()) {
        return;
    }
    Window *game = m_window->window();
    if (frame->isInteractiveMove() || frame->isInteractiveResize() || game->isInteractiveMove() || game->isInteractiveResize()
        || game->isFullScreen()) {
        if (g_kupDebug) {
            kuplog::info("debug: game not placed under the frame: frame move=%d resize=%d, game move=%d resize=%d fullscreen=%d",
                  frame->isInteractiveMove(), frame->isInteractiveResize(), game->isInteractiveMove(), game->isInteractiveResize(),
                  game->isFullScreen());
        }
        return;
    }
    // Centered in the frame's client area, the hidden game is only ever
    // under its own image, where input is routed to it anyway.
    const RectF area = frame->clientGeometry();
    const RectF g = game->frameGeometry();
    QPointF tl = area.center() - QPointF(g.width() / 2, g.height() / 2);
    tl.setX(std::clamp(tl.x(), area.left(), std::max(area.left(), area.right() - g.width())));
    tl.setY(std::clamp(tl.y(), area.top(), std::max(area.top(), area.bottom() - g.height())));
    tl = QPointF(std::round(tl.x()), std::round(tl.y()));
    if (std::abs(tl.x() - g.x()) >= 0.5 || std::abs(tl.y() - g.y()) >= 0.5) {
        game->move(tl);
        if (g_kupDebug) {
            kuplog::info("debug: game placed under the frame at %.0f,%.0f (now %.0f,%.0f)", tl.x(), tl.y(), game->frameGeometry().x(),
                  game->frameGeometry().y());
        }
    }
}

void Target::syncFrameActive()
{
    Window *frame = m_frame ? m_frame->client() : nullptr;
    if (!frame) {
        return;
    }
    // The game has the focus, but the frame is what the user sees: give it
    // the active look (only the look, KWin's focus stays with the game).
    if (isGroupActive()) {
        connect(workspace()->activeWindow(), &Window::activeChanged, this, &Target::memberActiveChanged, Qt::UniqueConnection);
    }
    frame->setActive(isGroupActive() || effects->activeWindow() == frameWindow());
}

void Target::memberActiveChanged()
{
    // The game or a dialog lost the focus. The frame has to lose its active
    // look before the next window gets it: the taskbar would otherwise go on
    // showing it as active.
    Window *frame = m_frame ? m_frame->client() : nullptr;
    if (frame && !m_window->isDeleted() && !m_window->window()->isActive() && !(m_lastActive && m_lastActive->isActive())
        && workspace()->activeWindow() != frame) {
        frame->setActive(false);
    }
}

void Target::syncMinimized(bool fromFrame)
{
    Window *frame = m_frame ? m_frame->client() : nullptr;
    if (!frame || m_window->isDeleted()) {
        return;
    }
    Window *game = m_window->window();
    if (fromFrame) {
        if (game->isMinimized() != frame->isMinimized()) {
            game->setMinimized(frame->isMinimized());
        }
    } else if (frame->isMinimized() != game->isMinimized()) {
        frame->setMinimized(game->isMinimized());
    }
    updateLayout();
    requestRepaint();
}

void Target::activeWindowChanged(EffectWindow *active)
{
    if (isMember(active)) {
        m_lastActive = active->window();
    }
    if (!m_frame) {
        return;
    }
    if (active && active == frameWindow()) {
        forwardActivation();
        m_focusInside = true;
    } else if (isMember(active)) {
        // The game was chosen directly, not through its frame (it asked for
        // the focus, or KWin gave it back): what the user sees is the frame.
        Window *frame = m_frame->client();
        if (!m_focusInside && frame) {
            workspace()->raiseWindow(frame);
            raiseLargeDialogs();
        }
        m_focusInside = true;
    } else if (active) {
        m_focusInside = false;
    }
    if (active) {
        updateListed();
    }
    syncFrameActive();
}

void Target::forwardActivation()
{
    // The frame was activated (click on its title bar, taskbar, task
    // switcher): the keyboard belongs to the game.
    QTimer::singleShot(0, this, [this]() {
        EffectWindow *fw = frameWindow();
        if (!fw || m_window->isDeleted() || effects->activeWindow() != fw) {
            return;
        }
        Window *game = m_window->window();
        if (game->isMinimized()) {
            game->setMinimized(false);
        }
        // back to the open dialog, if it had the keyboard
        Window *last = m_lastActive;
        workspace()->activateWindow(last && isMember(last) && !last->isMinimized() ? last : game);
        raiseLargeDialogs(); // KWin raised the frame above them
    });
}

void Target::activateForInput(Window *clicked)
{
    const auto dialog = [this](Window *w) {
        return w && w->effectWindow() && isDialog(w->effectWindow());
    };
    Window *active = workspace()->activeWindow();
    if (isGroupActive()) {
        // from the game to a dialog and back, like a click on the real
        // windows; menus leave the focus alone
        if (clicked && clicked != active && (dialog(clicked) || (clicked == m_window->window() && dialog(active)))) {
            workspace()->activateWindow(clicked);
        }
        return;
    }
    Window *target = dialog(clicked) ? clicked : m_window->window();
    Window *frame = m_frame ? m_frame->client() : nullptr;
    if (frame) {
        // The task switcher orders windows by their last focus and lists the
        // frame, not the game: let the frame have it for a moment.
        m_lastActive = target;
        workspace()->activateWindow(frame);
    }
    workspace()->activateWindow(target);
    if (frame) {
        workspace()->raiseWindow(frame);
        raiseLargeDialogs();
    }
}

static QString describeWindow(EffectWindow *w)
{
    const RectF g = w->frameGeometry();
    QString kind = w->internalWindow() ? QStringLiteral("internal") : w->isX11Client() ? QStringLiteral("x11") : QStringLiteral("wayland");
    if (w->isPopupWindow()) {
        kind += QStringLiteral(",popup");
    }
    return QStringLiteral("\"%1\" [%2] %3 type=%4 pid=%5 opacity=%6 at %7,%8 %9x%10")
        .arg(w->caption().left(40), w->windowClass(), kind)
        .arg(w->windowTypeInt())
        .arg(w->pid())
        .arg(w->opacity(), 0, 'g', 3)
        .arg(g.x(), 0, 'f', 0)
        .arg(g.y(), 0, 'f', 0)
        .arg(g.width(), 0, 'f', 0)
        .arg(g.height(), 0, 'f', 0);
}

QList<EffectWindow *> Target::windowsAboveImage() const
{
    QList<EffectWindow *> above;
    const QList<EffectWindow *> order = effects->stackingOrder();
    for (qsizetype i = order.indexOf(imageWindow()) + 1; i > 0 && i < order.size(); ++i) {
        EffectWindow *w = order[i];
        if (w->isDeleted() || isMember(w) || !w->isOnCurrentDesktop() || w->isMinimized() || !w->isVisible()
            || !w->frameGeometry().intersects(m_dst)) {
            continue;
        }
        above.append(w);
    }
    return above;
}

void Target::debugStacking()
{
    if (!g_kupDebug || !m_layout.valid || m_mode == PresentMode::Surface) {
        return;
    }
    QStringList above;
    const auto windows = windowsAboveImage();
    for (EffectWindow *w : windows) {
        above.append(describeWindow(w));
    }
    const QString state = above.isEmpty() ? QStringLiteral("nothing") : above.join(QStringLiteral(", "));
    if (state != m_stackingState) {
        m_stackingState = state;
        kuplog::info("debug: %s: above the image: %s", qPrintable(m_window->caption()), qPrintable(state));
    }
}

void Target::beginFrameCheck(const RenderTarget &renderTarget, const RenderViewport &viewport, const Region &deviceRegion)
{
    FrameCheck &f = m_frameCheck;
    f.active = g_kupDebug && m_mode != PresentMode::Surface && !m_dst.isEmpty() && imageShown();
    if (!f.active) {
        return;
    }
    const Region dst = Region(viewport.mapToDeviceCoordinatesAligned(m_dst)) & renderTarget.transformedRect();
    f.dstRegion = dst;
    f.expected = deviceRegion & dst;
    f.active = !f.expected.isEmpty();
    // parts covered by windows stacked above the game are legitimately not
    // drawn (KWin culls them when those windows are opaque)
    f.covered = Region();
    f.coveredBy.clear();
    if (f.active) {
        const auto windows = windowsAboveImage();
        for (EffectWindow *w : windows) {
            const Region r = Region(viewport.mapToDeviceCoordinatesAligned(w->frameGeometry())) & f.expected;
            if (!r.isEmpty()) {
                f.covered |= r;
                f.coveredBy.append(w);
            }
        }
    }
    f.painted = Region();
    f.screen = deviceRegion;
    f.windowCalls = 0;
    f.windowRegion = Region();
    f.windowMask = 0;
}

static QString regionString(const Region &r)
{
    QStringList parts;
    const auto rects = r.rects();
    for (const Rect &rect : rects) {
        parts.append(QStringLiteral("%1,%2 %3x%4").arg(rect.x()).arg(rect.y()).arg(rect.width()).arg(rect.height()));
        if (parts.size() == 6) {
            parts.append(QStringLiteral("... (%1 rects)").arg(rects.size()));
            break;
        }
    }
    return parts.isEmpty() ? QStringLiteral("empty") : parts.join(QStringLiteral(" + "));
}

void Target::endFrameCheck(LogicalOutput *screen)
{
    FrameCheck &f = m_frameCheck;
    if (!f.active) {
        return;
    }
    f.active = false;
    ++f.frames;
    {
        double area = 0, full = 0;
        for (const Rect &r : f.expected.rects()) {
            area += double(r.width()) * r.height();
        }
        const Region dst = f.dstRegion;
        for (const Rect &r : dst.rects()) {
            full += double(r.width()) * r.height();
        }
        f.areaSum += full > 0 ? area / full : 0;
    }
    const Region missing = f.expected - f.painted;
    const Region unexplained = missing - f.covered;
    if (!missing.isEmpty()) {
        ++(unexplained.isEmpty() ? f.occluded : f.unexplained);
    }
    if (!f.summaryTimer.isValid()) {
        f.summaryTimer.start();
    } else if (f.summaryTimer.elapsed() > 2000) {
        kuplog::info("debug: frames with image in the repaint: %d, fully drawn: %d, partly behind windows above: %d, UNEXPLAINED misses: %d, "
                     "repainted share of the image: %.1f%%",
              f.frames, f.frames - f.occluded - f.unexplained, f.occluded, f.unexplained, f.frames ? 100.0 * f.areaSum / f.frames : 0.0);
        f.frames = f.occluded = f.unexplained = 0;
        f.areaSum = 0;
        f.summaryTimer.restart();
    }
    if (unexplained.isEmpty() || ++f.missed > 300) {
        return;
    }
    QStringList covering;
    for (EffectWindow *w : std::as_const(f.coveredBy)) {
        covering.append(describeWindow(w));
    }
    kuplog::info("debug: MISSED image on %s: unexplained=[%s] repaint=[%s] window calls=%d mask=0x%x window region=[%s] painted=[%s] dst=%.1f,%.1f %.1fx%.1f above: %s",
          screen ? qPrintable(screen->name()) : "?", qPrintable(regionString(unexplained)), qPrintable(regionString(f.screen)), f.windowCalls,
          f.windowMask, qPrintable(regionString(f.windowRegion)), qPrintable(regionString(f.painted)), m_dst.x(), m_dst.y(), m_dst.width(),
          m_dst.height(), covering.isEmpty() ? "none" : qPrintable(covering.join(QStringLiteral("; "))));
}

void Target::debugPaintState(const char *state)
{
    if (g_kupDebug && qstrcmp(state, m_paintState) != 0) {
        kuplog::info("debug: %s: paint %s", qPrintable(m_window->caption()), state);
    }
    m_paintState = state;
}

bool Target::hiddenByFullscreen(EffectWindow *w) const
{
    if (w == m_window || isMember(w) || !m_layout.output || effects->isScreenLocked()) {
        return false;
    }
    if (w->isOnScreenDisplay() || w->isCriticalNotification() || w->isInputMethod() || w->isLockScreen()) {
        return false;
    }
    // Layer-shell overlays (pop-up dictionaries such as MaruPop, screen
    // annotation tools) stay above a real fullscreen window too.
    if (w->window() && w->window()->layer() == OverlayLayer && !w->window()->isInternal()) {
        return false;
    }
    if (!w->frameGeometry().intersects(m_layout.output->geometryF())) {
        return false;
    }
    const QList<EffectWindow *> order = effects->stackingOrder();
    return order.indexOf(w) > order.indexOf(m_window);
}

GLTexture *Target::wrap(int slot, GLuint tex, const QSize &size)
{
    Wrapper &w = m_wrappers[slot];
    if (!w.texture || w.id != tex || w.size != size) {
        w.texture = GLTexture::createNonOwningWrapper(tex, GL_RGBA8, size);
        w.id = tex;
        w.size = size;
        if (w.texture) {
            w.texture->setFilter(GL_LINEAR);
            w.texture->setWrapMode(GL_CLAMP_TO_EDGE);
        }
    }
    return w.texture.get();
}

Region Target::pendingDeviceRegion(const RenderViewport &viewport) const
{
    // Output pixels that still depend on unrefined input: the pending area
    // grown by the network's receptive field and the resampling support.
    Region region;
    if (m_pending.isEmpty() || !m_primaryModel) {
        return region;
    }
    const int grow = (m_primaryModel->net ? m_primaryModel->net->receptiveRadius() : 0) + 3;
    const double fx = m_dst.width() / m_layout.inputSize.width();
    const double fy = m_dst.height() / m_layout.inputSize.height();
    for (const QRect &r : m_pending) {
        const QRect g = r.adjusted(-grow, -grow, grow, grow);
        const RectF logical(m_dst.x() + g.x() * fx, m_dst.y() + g.y() * fy, g.width() * fx, g.height() * fy);
        region |= viewport.mapToDeviceCoordinatesAligned(logical);
    }
    return region;
}

bool Target::paintTexture(const RenderTarget &renderTarget, const RenderViewport &viewport, const Region &deviceRegion,
                          bool clearOutput)
{
    const GLuint primary = m_primary ? m_primary->outputTexture() : 0;
    if (!primary) {
        return false;
    }
    const Region clipped = deviceRegion & renderTarget.transformedRect();
    const QSize fbSize = GLFramebuffer::currentFramebuffer()->size();
    const auto toScissor = [&](const Region &device) {
        return viewport.transform().map(device & renderTarget.transformedRect(), renderTarget.transformedSize());
    };

    if (clearOutput) {
        // letterbox
        const Rect outRect = viewport.mapToDeviceCoordinatesAligned(m_layout.output->geometryF());
        const Region bars = toScissor(clipped & outRect);
        glEnable(GL_SCISSOR_TEST);
        glClearColor(0, 0, 0, 1);
        for (const Rect &r : bars.rects()) {
            glScissor(r.x(), fbSize.height() - (r.y() + r.height()), r.width(), r.height());
            glClear(GL_COLOR_BUFFER_BIT);
        }
        glDisable(GL_SCISSOR_TEST);
    }

    const double scale = viewport.scale();
    QMatrix4x4 model;
    model.translate(m_dst.x() * scale, m_dst.y() * scale);
    const QSizeF size(m_dst.width() * scale, m_dst.height() * scale);

    GLShader *shader = ShaderManager::instance()->pushShader(ShaderTrait::MapTexture | ShaderTrait::TransformColorspace);
    shader->setUniform(GLShader::Mat4Uniform::ModelViewProjectionMatrix, viewport.projectionMatrix() * model);
    shader->setColorspaceUniforms(ColorDescription::sRGB, renderTarget.colorDescription(), RenderingIntent::Perceptual);
    glDisable(GL_BLEND);
    const bool stale = m_primary->outputSize() != m_layout.outSize;
    debugPaintState(stale ? "image: stale size, stretched" : "image");
    const Region pending = (!stale && m_preview && !m_pending.isEmpty() && m_preview->outputSize() == m_layout.outSize)
        ? pendingDeviceRegion(viewport) & clipped
        : Region();
    // GLTexture::render() with hardware clipping only sets the scissor
    // rectangles: the test itself must be on, or the whole image is drawn,
    // also outside the repainted region, over windows that are stacked above
    // the game but are not repainted this frame (they then flicker as the
    // swapchain buffers alternate).
    glEnable(GL_SCISSOR_TEST);
    if (!pending.isEmpty()) {
        if (GLTexture *t = wrap(1, m_preview->outputTexture(), m_preview->outputSize())) {
            t->render(toScissor(pending), size, true);
        }
    }
    if (GLTexture *t = wrap(0, primary, m_primary->outputSize())) {
        t->render(toScissor(clipped - pending), size, true);
    }
    glDisable(GL_SCISSOR_TEST);
    if (m_frameCheck.active) {
        m_frameCheck.painted |= clipped & Region(viewport.mapToDeviceCoordinatesAligned(m_dst));
    }
    ShaderManager::instance()->popShader();
    paintStats(viewport, toScissor(clipped));
    return true;
}

// ---------------------------------------------------------------- input

QMatrix4x4 Target::globalToNative(const QPointF &at) const
{
    const RectF c = m_layout.content;
    QMatrix4x4 m;
    if (m_dst.isEmpty()) {
        return m;
    }
    m.translate(c.x(), c.y());
    m.scale(c.width() / m_dst.width(), c.height() / m_dst.height());
    m.translate(-m_dst.x(), -m_dst.y());
    if (m_settings.upscaler.crt != kup::Crt::Off && m_settings.upscaler.crtCurve != kup::CrtCurve::Off && at.x() > -1e8) {
        // the curved image shows the point crtWarp(uv) at uv: shift so that
        // `at` lands where its pixel really comes from
        const QPointF uv((at.x() - m_dst.x()) / m_dst.width(), (at.y() - m_dst.y()) / m_dst.height());
        const QPointF w = kup::crtWarp(uv, kup::crtCurveAmount(m_settings.upscaler.crtCurve), m_dst.width() / m_dst.height());
        m.translate((w.x() - uv.x()) * m_dst.width(), (w.y() - uv.y()) * m_dst.height());
    }
    return m;
}

QMatrix4x4 Target::inputTransformation(Window *w, const QPointF &globalPos) const
{
    EffectWindow *e = w->effectWindow();
    if (e && isDialog(e) && !dialogFits(e)) {
        return w->inputTransformation(); // drawn where it really is
    }
    return w->inputTransformation() * globalToNative(globalPos);
}

Window *Target::dialogDecorationAt(const QPointF &globalPos) const
{
    const QPointF q = globalToNative(globalPos).map(globalPos);
    const auto windows = captureWindows();
    for (auto it = windows.crbegin(); it != windows.crend(); ++it) {
        Window *w = (*it)->window();
        if (!w->frameGeometry().contains(q) || !w->hitTest(q)) {
            continue;
        }
        return *it != m_window && w->decoration() && !w->clientGeometry().contains(q) ? w : nullptr;
    }
    return nullptr;
}

Window *Target::inputWindowAt(const QPointF &globalPos, QMatrix4x4 *transformation) const
{
    if (m_mode == PresentMode::Fullscreen) {
        // the overlay lies over the dialogs that KWin draws
        const auto list = dialogs();
        for (auto it = list.crbegin(); it != list.crend(); ++it) {
            Window *w = (*it)->window();
            if (!inImage(*it) && w->surface() && w->clientGeometry().contains(globalPos) && w->hitTest(globalPos)) {
                if (transformation) {
                    *transformation = inputTransformation(w, globalPos);
                }
                return w;
            }
        }
    }
    if (dialogDecorationAt(globalPos)) {
        return nullptr; // not for the game below it
    }
    const QMatrix4x4 toNative = globalToNative(globalPos);
    const QPointF q = toNative.map(globalPos);
    const auto windows = captureWindows();
    for (auto it = windows.crbegin(); it != windows.crend(); ++it) {
        Window *w = (*it)->window();
        if (!w->surface() || !w->bufferGeometry().contains(q) || !w->hitTest(q)) {
            continue;
        }
        if (transformation) {
            *transformation = w->inputTransformation() * toNative;
        }
        return w;
    }
    return nullptr;
}

bool Target::ownsImagePoint(const QPointF &globalPos) const
{
    if ((m_mode != PresentMode::Windowed && m_mode != PresentMode::Framed) || !m_layout.valid || !m_dst.contains(globalPos)) {
        return false;
    }
    EffectWindow *image = imageWindow();
    if (image->isMinimized() || !image->isOnCurrentDesktop() || (m_mode == PresentMode::Framed && image == m_window)) {
        return false;
    }
    const auto &stack = workspace()->stackingOrder();
    for (auto it = stack.crbegin(); it != stack.crend(); ++it) {
        Window *w = *it;
        if (isInvisibleHelper(w)) {
            continue; // not drawn, says nothing about what is on top here
        }
        if (m_mode == PresentMode::Framed) {
            if (w == image->window()) {
                return true; // reached the frame before any foreign window
            }
            if (isMember(w) && (!w->effectWindow() || inImage(w->effectWindow()))) {
                continue; // hidden, part of the image
            }
        } else if (isMember(w) && (!w->effectWindow() || inImage(w->effectWindow()))) {
            return true; // reached our group before any foreign window
        }
        if (w->isDeleted() || w->isMinimized() || !w->isOnCurrentDesktop() || w->isHidden() || !w->readyForPainting()) {
            continue;
        }
        if (w->frameGeometry().contains(globalPos) && w->hitTest(globalPos)) {
            return false;
        }
    }
    return false;
}

// ---------------------------------------------------------------- control

// ---------------------------------------------------------------- on-screen stats

void Target::collectGpuTimes()
{
    for (GpuQuery &q : m_gpuQueries) {
        if (!q.pending) {
            continue;
        }
        GLuint available = 0;
        glGetQueryObjectuivEXT(q.end, GL_QUERY_RESULT_AVAILABLE_EXT, &available);
        if (!available) {
            continue;
        }
        q.pending = false;
        GLint disjoint = 0;
        glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
        GLuint64 t0 = 0, t1 = 0;
        glGetQueryObjectui64vEXT(q.begin, GL_QUERY_RESULT_EXT, &t0);
        glGetQueryObjectui64vEXT(q.end, GL_QUERY_RESULT_EXT, &t1);
        if (disjoint || t1 < t0) {
            continue; // clock changed in between: no reliable time
        }
        const double ms = (t1 - t0) / 1e6;
        m_gpuMsSum += ms;
        m_gpuMsPeak = std::max(m_gpuMsPeak, ms);
        ++m_gpuMsCount;
        m_usageMs += ms;
        ++m_usageCount;
    }
}

qint64 Target::vramBytes(QHash<const void *, qint64> *nets) const
{
    qint64 sum = 0;
    const auto add = [&sum](const QSize &size) {
        sum += kup::textureBytes(4, size.width(), size.height());
    };
    if (m_captureTexture) {
        add(m_captureTexture->size());
    }
    if (m_sourceTexture) {
        add(m_sourceTextureSize);
    }
    if (m_previous) {
        add(m_previousSize);
    }
    if (m_statsTexture) {
        add(m_statsTexture->size());
    }
    QHash<const void *, qint64> own;
    for (const auto &[upscaler, model] : {std::pair(m_primary.get(), m_primaryModel.get()), std::pair(m_preview.get(), m_previewModel.get())}) {
        if (upscaler) {
            sum += upscaler->memoryBytes();
        }
        if (model && model->net) {
            own.insert(model->net.get(), model->net->weightBytes());
        }
    }
    if (nets) {
        nets->insert(own);
    } else {
        for (const qint64 bytes : std::as_const(own)) {
            sum += bytes;
        }
    }
    return sum;
}

void Target::restartUsage()
{
    m_gpuRuns = m_usageCount = 0;
    m_usageMs = 0;
    m_gpuPercent = -1;
}

void Target::endUsagePeriod(double seconds)
{
    if (m_gpuTimerSupport != 0 && seconds > 0) {
        // upscales that found no free query took as long as the timed ones
        const double ms = m_usageCount ? m_usageMs / m_usageCount * std::max(m_gpuRuns, m_usageCount) : 0;
        m_gpuPercent = std::min(100.0, ms / (seconds * 1000) * 100);
    }
    m_gpuRuns = m_usageCount = 0;
    m_usageMs = 0;
}

void Target::updateStats()
{
    if (!m_gameWindow.isValid()) {
        m_gameWindow.start();
    } else if (m_gameWindow.elapsed() >= 1000) {
        const double secs = m_gameWindow.restart() / 1000.0;
        m_gameFps = m_gameFrames / secs;
        m_gameFrames = 0;
        m_triggerRates = QJsonObject();
        for (auto it = m_triggers.cbegin(); it != m_triggers.cend(); ++it) {
            m_triggerRates.insert(it.key(), std::round(it.value() / secs * 10) / 10);
        }
        m_triggers.clear();
        if (m_gpuMsCount) {
            m_gpuMs = m_gpuMsSum / m_gpuMsCount;
            m_gpuMsMax = m_gpuMsPeak;
        } else if (m_gpuTimerSupport == 1) {
            m_gpuMs = 0; // nothing upscaled in the last second
            m_gpuMsMax = 0;
        }
        m_gpuMsSum = m_gpuMsPeak = 0;
        m_gpuMsCount = 0;
        if (m_fpsWindow.isValid() && m_fpsWindow.elapsed() > 1500) {
            m_measuredFps = 0; // no upscaled frame for a while
        }
    }
    if (!m_effect->statsShown()) {
        if (!m_statsText.isEmpty()) {
            m_statsText.clear();
            requestRepaint();
        }
        return;
    }
    const QString text = statsText();
    if (text != m_statsText) {
        m_statsText = text;
        requestRepaint();
    }
}

// KWin turns on adaptive sync for an output (Compositor::composite) when the
// output can and its policy is Always, or Automatic and the active window on
// it wants it: a fullscreen window, or one with a window rule that forces it.
QString Target::vrrState() const
{
    LogicalOutput *output = m_layout.output;
    BackendOutput *backend = output ? output->backendOutput() : nullptr;
    if (!backend || !(backend->capabilities() & BackendOutput::Capability::Vrr)) {
        return QStringLiteral("not supported by this screen");
    }
    switch (backend->vrrPolicy()) {
    case VrrPolicy::Never:
        return QStringLiteral("off (screen set to Never)");
    case VrrPolicy::Always:
        return QStringLiteral("on (screen set to Always)");
    case VrrPolicy::Automatic:
        break;
    }
    // Automatic: KWin follows the active window on this screen, which wants
    // it when it is fullscreen or a window rule says so (the AdaptiveSync
    // setting writes such a rule for upscaled games)
    Window *active = workspace()->activeWindow();
    if (!active || !active->frameGeometry().intersects(output->geometryF())) {
        return QStringLiteral("off (the active window is on another screen)");
    }
    const bool ours = isMember(active) || (m_frame && m_frame->client() == active);
    if (!ours) {
        return active->wantsAdaptiveSync() ? QStringLiteral("on (for the active window, not the game)")
                                           : QStringLiteral("off (another window is active)");
    }
    if (active->wantsAdaptiveSync()) {
        return QStringLiteral("on");
    }
    if (!m_settings.adaptiveSync) {
        return QStringLiteral("off (disabled in the upscaler settings)");
    }
    return QStringLiteral("off (a window rule for this game turns it off)");
}

QString Target::statsText() const
{
    const kup::UpscalerConfig &u = m_settings.upscaler;
    const QString times = QStringLiteral("×");
    QStringList lines;
    const int stages = m_primary ? m_primary->stageCount() : 0;
    QString model = m_settings.model;
    if (m_primaryModel && m_primaryModel->net) {
        model += stages == 1 ? QStringLiteral(" · 1 pass (2%1)").arg(times)
                             : QStringLiteral(" · %1 passes (%2%3)").arg(stages).arg(1 << stages).arg(times);
    }
    QString last;
    if (u.crt != kup::Crt::Off) {
        static const char *looks[] = {"", "subtle", "PC monitor", "TV"};
        last = QStringLiteral("CRT %1").arg(QLatin1String(looks[int(u.crt)]));
    } else if (u.sharpPixels && !(m_primaryModel && m_primaryModel->net)) {
        last = QStringLiteral("sharp pixels");
    } else {
        static const char *filters[] = {"lanczos", "bilinear", "nearest", "catmull-rom"};
        last = QLatin1String(filters[int(u.filter)]);
    }
    {
        // the profile, and what shortcuts changed for this session
        QString profile = m_profile.isEmpty() ? QStringLiteral("Default") : m_profile;
        QStringList changed;
        for (auto it = m_session.cbegin(); it != m_session.cend(); ++it) {
            if (it.key() != QLatin1String("Profile")) {
                changed << it.key().toLower();
            }
        }
        changed.sort();
        if (!changed.isEmpty()) {
            profile += QStringLiteral(" (changed: %1)").arg(changed.join(QStringLiteral(", ")));
        }
        lines << QStringLiteral("Profile: ") + profile;
    }
    // the model's own output, which the filter then resizes to the final size
    const QSize in = m_layout.inputSize, out = m_layout.outSize;
    const QSize scaled = in * (1 << stages);
    if (!in.isEmpty() && !out.isEmpty() && scaled != out) {
        last += QStringLiteral(" (%1%2)").arg(double(out.width()) / scaled.width(), 0, 'f', 2).arg(times);
    } else if (stages > 0 && u.crt == kup::Crt::Off) {
        last.clear(); // already the exact size: the filter changes nothing
    }
    lines << (last.isEmpty() ? model : model + QStringLiteral(" → ") + last);
    if (u.deband > 0) {
        static const char *levels[] = {"", "low", "medium", "high"};
        lines.last() += QStringLiteral(" · deband %1").arg(QLatin1String(levels[std::clamp(u.deband, 0, 3)]));
    }
    if (!in.isEmpty() && !out.isEmpty()) {
        const auto sizeText = [&times](const QSize &size) {
            return QStringLiteral("%1%2%3").arg(size.width()).arg(times).arg(size.height());
        };
        QStringList sizes{sizeText(in)};
        if (stages > 0 && scaled != out) {
            sizes << sizeText(scaled);
        }
        sizes << sizeText(out);
        lines << QStringLiteral("%1 (%2%3) · %4")
                     .arg(sizes.join(QStringLiteral(" → ")))
                     .arg(double(out.width()) / in.width(), 0, 'f', 2)
                     .arg(times, modeName(m_mode));
    }
    if (m_gpuTimerSupport == 0) {
        lines << QStringLiteral("CPU %1 ms per frame").arg(m_lastCpuMs, 0, 'f', 2);
    } else if (m_gpuMs >= 0) {
        lines << QStringLiteral("GPU %1 ms per frame (max %2)").arg(m_gpuMs, 0, 'f', 2).arg(m_gpuMsMax, 0, 'f', 1);
    } else {
        lines << QStringLiteral("GPU measuring…");
    }
    lines << m_effect->usageLines(this);
    QString fps = QStringLiteral("Game %1 fps · upscaled %2 fps").arg(qRound(m_gameFps)).arg(qRound(m_measuredFps));
    if (m_settings.maxFps > 0) {
        fps += QStringLiteral(" (limit %1)").arg(m_settings.maxFps);
    }
    lines << fps;
    lines << QStringLiteral("Adaptive sync: ") + vrrState();
    if (!m_pending.isEmpty() && !in.isEmpty()) {
        qint64 n = 0;
        for (const QRect &r : m_pending) {
            n += qint64(r.width()) * r.height();
        }
        lines << QStringLiteral("Refining %1% (preview %2 shown)")
                     .arg(100 - int(100 * n / (qint64(in.width()) * in.height())))
                     .arg(m_previewModel ? m_previewModel->name : QString());
    }
    if (!m_error.isEmpty()) {
        lines << m_error;
    }
    return lines.join(QLatin1Char('\n'));
}

// Drawn over the top left corner of the image, in device pixels.
void Target::paintStats(const RenderViewport &viewport, const Region &scissor)
{
    if (m_statsText.isEmpty() || !m_effect->statsShown()) {
        return;
    }
    const double scale = viewport.scale();
    if (!m_statsTexture || m_statsTextureText != m_statsText || m_statsTextureScale != scale) {
        QFont font = QFontDatabase::systemFont(QFontDatabase::FixedFont);
        font.setPixelSize(std::max(8, qRound(13 * scale)));
        const QFontMetrics fm(font);
        const QStringList lines = m_statsText.split(QLatin1Char('\n'));
        int w = 0;
        for (const QString &l : lines) {
            w = std::max(w, fm.horizontalAdvance(l));
        }
        const int pad = qRound(8 * scale);
        QImage image(w + 2 * pad, fm.height() * lines.size() + 2 * pad, QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::transparent);
        QPainter p(&image);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(0, 0, 0, 170));
        p.drawRoundedRect(image.rect(), 6 * scale, 6 * scale);
        p.setFont(font);
        p.setPen(QColor(235, 235, 235));
        for (int i = 0; i < lines.size(); ++i) {
            p.drawText(pad, pad + i * fm.height() + fm.ascent(), lines[i]);
        }
        p.end();
        m_statsTexture = GLTexture::upload(image);
        if (!m_statsTexture) {
            return;
        }
        m_statsTexture->setFilter(GL_NEAREST);
        m_statsTextureText = m_statsText;
        m_statsTextureScale = scale;
    }
    const QSize size = m_statsTexture->size();
    QMatrix4x4 model;
    const double margin = 12 * scale;
    model.translate(std::round(m_dst.x() * scale + margin), std::round(m_dst.y() * scale + margin));
    GLShader *shader = ShaderManager::instance()->pushShader(ShaderTrait::MapTexture);
    shader->setUniform(GLShader::Mat4Uniform::ModelViewProjectionMatrix, viewport.projectionMatrix() * model);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glEnable(GL_SCISSOR_TEST);
    m_statsTexture->render(scissor, QSizeF(size), true);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    ShaderManager::instance()->popShader();
}

QJsonObject Target::status() const
{
    QJsonObject o;
    o[QStringLiteral("id")] = windowId();
    o[QStringLiteral("caption")] = m_window->caption();
    o[QStringLiteral("class")] = m_window->windowClass();
    o[QStringLiteral("pid")] = int(m_pid);
    o[QStringLiteral("mode")] = modeName(m_settings.mode);
    o[QStringLiteral("resolvedMode")] = modeName(m_mode);
    o[QStringLiteral("model")] = m_settings.model;
    o[QStringLiteral("profile")] = m_profile.isEmpty() ? QStringLiteral("Default") : m_profile;
    QJsonObject session;
    for (auto it = m_session.cbegin(); it != m_session.cend(); ++it) {
        session[it.key()] = it.value();
    }
    o[QStringLiteral("session")] = session;
    o[QStringLiteral("maxFps")] = m_settings.maxFps;
    o[QStringLiteral("crt")] = m_settings.upscaler.crt == kup::Crt::Off ? QStringLiteral("off")
        : m_settings.upscaler.crt == kup::Crt::Subtle                  ? QStringLiteral("subtle")
        : m_settings.upscaler.crt == kup::Crt::Monitor                 ? QStringLiteral("monitor")
                                                                       : QStringLiteral("tv");
    o[QStringLiteral("crtCurvature")] = m_settings.upscaler.crtCurve == kup::CrtCurve::Strong ? QStringLiteral("crt")
        : m_settings.upscaler.crtCurve == kup::CrtCurve::Light                                  ? QStringLiteral("light")
                                                                                                : QStringLiteral("off");
    o[QStringLiteral("crtBrightness")] = m_settings.upscaler.crtBrightness;
    // frames upscaled per second, over the last second with new frames
    o[QStringLiteral("upscaledFps")] = std::round(m_measuredFps * 10) / 10;
    o[QStringLiteral("gameFps")] = std::round(m_gameFps * 10) / 10;
    o[QStringLiteral("gpuMs")] = m_gpuMs;
    o[QStringLiteral("gpuPercent")] = std::round(m_gpuPercent * 10) / 10;
    o[QStringLiteral("vramMiB")] = std::round(vramBytes() / 1048576.0);
    o[QStringLiteral("adaptiveSync")] = vrrState();
    // what KWin's window rules make of the game (Window::wantsAdaptiveSync())
    o[QStringLiteral("gameWantsAdaptiveSync")] = m_window->window() && m_window->window()->wantsAdaptiveSync();
    o[QStringLiteral("preview")] = m_previewModel ? m_previewModel->name : QString();
    o[QStringLiteral("capture")] = QStringLiteral("%1x%2").arg(m_layout.captureSize.width()).arg(m_layout.captureSize.height());
    o[QStringLiteral("output")] = QStringLiteral("%1x%2").arg(m_layout.outSize.width()).arg(m_layout.outSize.height());
    const auto rect = [](const RectF &r) {
        return QJsonArray{r.x(), r.y(), r.width(), r.height()};
    };
    o[QStringLiteral("dstRect")] = rect(m_dst);
    o[QStringLiteral("captureRect")] = rect(m_layout.capture);
    o[QStringLiteral("source")] = m_settings.source;
    o[QStringLiteral("crop")] = QJsonArray{m_crop.top(), m_crop.right(), m_crop.bottom(), m_crop.left()};
    o[QStringLiteral("shown")] = imageShown();
    o[QStringLiteral("captureTriggers")] = m_triggerRates;
    o[QStringLiteral("input")] = QStringLiteral("%1x%2").arg(m_layout.inputSize.width()).arg(m_layout.inputSize.height());
    o[QStringLiteral("sourceRegion")] = QJsonArray{m_layout.source.x(), m_layout.source.y(), m_layout.source.width(), m_layout.source.height()};
    o[QStringLiteral("sourceConfident")] = m_sourceConfident;
    o[QStringLiteral("sourceLinear")] = m_sourceLinear;
    o[QStringLiteral("sourcePhase")] = QJsonArray{m_sourcePhase.x(), m_sourcePhase.y()};
    o[QStringLiteral("stages")] = m_primary ? m_primary->stageCount() : 0;
    o[QStringLiteral("lastChangedPixels")] = double(m_lastChangedPixels);
    o[QStringLiteral("pendingRefinePixels")] = [this]() {
        qint64 n = 0;
        for (const QRect &r : m_pending) {
            n += qint64(r.width()) * r.height();
        }
        return double(n);
    }();
    o[QStringLiteral("estimatedFullFrameMs")] = m_layout.valid && m_primaryModel
        ? estimateMs(QRect(QPoint(0, 0), m_layout.inputSize), m_primaryModel.get())
        : 0.0;
    o[QStringLiteral("lastCpuMs")] = m_lastCpuMs;
    o[QStringLiteral("frames")] = double(m_frames);
    o[QStringLiteral("overlay")] = overlayShown();
    o[QStringLiteral("frame")] = frameWindow() != nullptr;
    if (EffectWindow *fw = frameWindow()) {
        o[QStringLiteral("frameRect")] = rect(fw->frameGeometry());
    }
    if (!m_error.isEmpty()) {
        o[QStringLiteral("error")] = m_error;
    }
    return o;
}

QString Target::windowId() const
{
    return m_window->internalId().toString(QUuid::WithoutBraces);
}

QString Target::caption() const
{
    return m_window->caption();
}

QString Target::windowClass() const
{
    return m_window->windowClass();
}

bool Target::grabImages(QImage *upscaled, QImage *original, QString *error)
{
    const GLuint tex = currentOutput();
    if (!tex || !m_layout.valid || !effects->makeOpenGLContextCurrent()) {
        *error = QStringLiteral("nothing upscaled on screen yet");
        return false;
    }
    auto wrapper = GLTexture::createNonOwningWrapper(tex, GL_RGBA8, m_layout.outSize);
    GLFramebuffer fbo(wrapper.get());
    QImage img(m_layout.outSize, QImage::Format_RGBA8888);
    GLFramebuffer::pushFramebuffer(&fbo);
    glReadPixels(0, 0, img.width(), img.height(), GL_RGBA, GL_UNSIGNED_BYTE, img.bits());
    GLFramebuffer::popFramebuffer();
    img.flip(Qt::Vertical); // stored bottom-up
    *upscaled = img.convertedTo(QImage::Format_RGBX8888);
    if (!original) {
        return true;
    }
    *original = QImage();
    if (m_layout.cropped && m_sourceTexture) {
        auto srcWrapper = GLTexture::createNonOwningWrapper(m_sourceTexture, GL_RGBA8, m_sourceTextureSize);
        GLFramebuffer sfbo(srcWrapper.get());
        QImage src(m_sourceTextureSize, QImage::Format_RGBA8888);
        GLFramebuffer::pushFramebuffer(&sfbo);
        glReadPixels(0, 0, src.width(), src.height(), GL_RGBA, GL_UNSIGNED_BYTE, src.bits());
        GLFramebuffer::popFramebuffer();
        *original = src.convertedTo(QImage::Format_RGBX8888); // stored top-down
    } else if (m_captureTexture) {
        GLFramebuffer cfbo(m_captureTexture.get());
        QImage cap(m_captureTexture->size(), QImage::Format_RGBA8888);
        GLFramebuffer::pushFramebuffer(&cfbo);
        glReadPixels(0, 0, cap.width(), cap.height(), GL_RGBA, GL_UNSIGNED_BYTE, cap.bits());
        GLFramebuffer::popFramebuffer();
        cap.flip(Qt::Vertical);
        *original = cap.copy(m_layout.source.toAlignedRect()).convertedTo(QImage::Format_RGBX8888);
    }
    return true;
}

bool Target::dumpFrame(const QString &path, QString *error)
{
    const GLuint tex = currentOutput();
    if (!tex || !effects->makeOpenGLContextCurrent()) {
        *error = QStringLiteral("no output yet");
        return false;
    }
    auto wrapper = GLTexture::createNonOwningWrapper(tex, GL_RGBA8, m_layout.outSize);
    GLFramebuffer fbo(wrapper.get());
    QImage img(m_layout.outSize, QImage::Format_RGBA8888);
    GLFramebuffer::pushFramebuffer(&fbo);
    glReadPixels(0, 0, img.width(), img.height(), GL_RGBA, GL_UNSIGNED_BYTE, img.bits());
    GLFramebuffer::popFramebuffer();
    img = img.flipped(Qt::Vertical); // stored bottom-up
    if (!img.save(path)) {
        *error = QStringLiteral("cannot write %1").arg(path);
        return false;
    }
    if (m_captureTexture) {
        GLFramebuffer cfbo(m_captureTexture.get());
        QImage cap(m_captureTexture->size(), QImage::Format_RGBA8888);
        GLFramebuffer::pushFramebuffer(&cfbo);
        glReadPixels(0, 0, cap.width(), cap.height(), GL_RGBA, GL_UNSIGNED_BYTE, cap.bits());
        GLFramebuffer::popFramebuffer();
        QString capPath = path;
        capPath.insert(capPath.lastIndexOf(QLatin1Char('.')) < 0 ? capPath.size() : capPath.lastIndexOf(QLatin1Char('.')), QStringLiteral("-capture"));
        cap.flipped(Qt::Vertical).save(capPath);
    }
    if (m_layout.cropped && m_sourceTexture) {
        auto srcWrapper = GLTexture::createNonOwningWrapper(m_sourceTexture, GL_RGBA8, m_sourceTextureSize);
        GLFramebuffer sfbo(srcWrapper.get());
        QImage src(m_sourceTextureSize, QImage::Format_RGBA8888);
        GLFramebuffer::pushFramebuffer(&sfbo);
        glReadPixels(0, 0, src.width(), src.height(), GL_RGBA, GL_UNSIGNED_BYTE, src.bits());
        GLFramebuffer::popFramebuffer();
        QString srcPath = path;
        srcPath.insert(srcPath.lastIndexOf(QLatin1Char('.')) < 0 ? srcPath.size() : srcPath.lastIndexOf(QLatin1Char('.')), QStringLiteral("-source"));
        src.save(srcPath); // stored top-down
    }
    return true;
}

} // namespace KWin

#include "moc_target.cpp"
