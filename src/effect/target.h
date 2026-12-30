// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "settings.h"

#include <core/rect.h>
#include <core/region.h>

#include <QElapsedTimer>
#include <QMargins>
#include <QHash>
#include <QSet>
#include <QJsonObject>
#include <QMatrix4x4>
#include <QObject>
#include <QPointer>
#include <QRectF>
#include <QRegion>
#include <QTimer>

#include <memory>

namespace kup
{
class ChangeDetector;
class SourceExtractor;
class Upscaler;
}

namespace KWin
{

class EffectWindow;
class Frame;
class FrameImage;
class GLFramebuffer;
class GLTexture;
class LogicalOutput;
class OverlayWindow;
class RenderTarget;
class RenderViewport;
class SurfaceInterface;
class SurfaceItem;
class NeuralUpscalerEffect;
class Window;
class WindowPaintData;
struct LoadedModel;

/*
 * One upscaled game: a main window plus the other windows of its process
 * (menus, dialogs) that overlap it.
 *
 * Every frame the group is rendered by KWin's own item renderer into an
 * offscreen texture at the main surface's *buffer* resolution (so a 640x480
 * DirectDraw buffer that the compositor shows at 4K is captured as 640x480),
 * the damaged part is pushed through the network, and the result is drawn in
 * place of the window (surface mode), on an overlay covering the output
 * (fullscreen mode) or enlarged around the window (windowed mode).
 */
class Target : public QObject
{
    Q_OBJECT
public:
    Target(NeuralUpscalerEffect *effect, EffectWindow *window, const TargetSettings &settings);
    ~Target() override;

    EffectWindow *window() const { return m_window; }
    pid_t pid() const { return m_pid; }

    const TargetSettings &settings() const { return m_settings; }
    void setSettings(const TargetSettings &settings);
    // Changes for this window only, not saved (shortcuts, Windows page,
    // kupscale run options): config keys, "Profile" included.
    const QHash<QString, QString> &session() const { return m_session; }
    void setSession(const QHash<QString, QString> &session) { m_session = session; }
    // The profile in use ("" = Default) and whether the session changes the look.
    QString profile() const { return m_profile; }
    void setProfile(const QString &profile) { m_profile = profile; }
    PresentMode mode() const { return m_mode; } // resolved, never Auto

    // Group membership (same process, not deleted, has a surface).
    bool isMember(EffectWindow *w) const;
    bool isMember(Window *w) const;
    // A separate window of the game (message box, settings...) that is shown
    // as part of the image, see placeDialogs().
    bool isDialog(EffectWindow *w) const;

    // ---- per frame
    // Recomputes geometry and the resolved mode. Cheap; call from prePaintScreen.
    void updateLayout();
    // Shows/hides the overlay; call outside of painting.
    void updatePresentation();
    // Capture + network (GL context current, inside paintScreen).
    void update();
    void prePaintWindow(EffectWindow *w, int &mask);
    // Returns true when the window was handled (painted or suppressed).
    bool paintWindow(const RenderTarget &renderTarget, const RenderViewport &viewport, EffectWindow *w, int mask,
                     const Region &deviceRegion, WindowPaintData &data);
    EffectWindow *overlayWindow() const;
    bool overlayShown() const;

    // ---- input
    RectF paintRect() const { return m_dst; }
    // Window that should receive pointer input at the global position, with
    // the transformation from global to its surface-local coordinates.
    Window *inputWindowAt(const QPointF &globalPos, QMatrix4x4 *transformation) const;
    // Maps a global position on the upscaled image to the game window. With
    // a curved CRT look the mapping is not linear: pass the position the
    // matrix is for (it is exact there).
    QMatrix4x4 globalToNative(const QPointF &at = QPointF(-1e9, -1e9)) const;
    // Windowed and framed mode: the image is visible at pos (no foreign
    // window above).
    bool ownsImagePoint(const QPointF &globalPos) const;
    bool isGroupActive() const;
    // A click on the image, on this window of the game (null: beside them):
    // focus the game (and raise its frame).
    void activateForInput(Window *clicked = nullptr);
    // Global to surface coordinates of one of the game's windows.
    QMatrix4x4 inputTransformation(Window *w, const QPointF &globalPos) const;
    // The dialog in the image whose title bar or border is at the position.
    Window *dialogDecorationAt(const QPointF &globalPos) const;
    // Moves a dialog inside the image (native coordinates).
    void moveDialog(Window *w, const QPointF &topLeft);

    // ---- framed mode
    bool isFrame(EffectWindow *w) const;
    bool claimFrame(EffectWindow *w); // a new window: is it our frame?
    EffectWindow *frameWindow() const;
    void activeWindowChanged(EffectWindow *active);

    // ---- control
    QJsonObject status() const;
    bool dumpFrame(const QString &path, QString *error);
    // Reads back the image on screen (upscaled) and, if wanted, what the
    // network was given (the game at its own resolution). Top-down.
    bool grabImages(QImage *upscaled, QImage *original, QString *error);
    QString windowId() const;
    QString caption() const;
    QString windowClass() const;
    const TargetSettings &currentSettings() const { return m_settings; }
    QSize inputSize() const { return m_layout.inputSize; }
    void invalidate(const char *why = "other"); // full recompute
    void releaseGL(); // GL context must be current

Q_SIGNALS:
    void repaintNeeded();

private:
    struct Layout {
        RectF capture; // logical scene rect that is captured (main client area)
        QSize captureSize; // texture size (main surface buffer pixels)
        double captureScale = 1.0;
        QRectF source; // part of the capture fed to the network (capture pixels)
        QSize inputSize; // network input size (game resolution)
        RectF content; // logical rect of `source`
        bool cropped = false;
        RectF dst; // logical destination
        QSize outSize; // device pixels of dst
        PresentMode mode = PresentMode::Surface;
        LogicalOutput *output = nullptr;
        bool valid = false;
        bool operator==(const Layout &o) const;
    };

    Layout computeLayout() const;
    bool isWineWindow() const;
    QSize frameClientSize(LogicalOutput *out) const;
    void refitFrame();
    QList<EffectWindow *> captureWindows() const;
    // the game's dialogs that are on screen, bottom to top
    QList<EffectWindow *> dialogs() const;
    bool dialogFits(EffectWindow *w) const;
    // drawn into the upscaled image, not by KWin
    bool inImage(EffectWindow *w) const;
    void placeDialogs();
    void raiseLargeDialogs();
    QPointF clampToContent(const RectF &geometry) const;
    void trackSurfaces(const QList<EffectWindow *> &windows);
    void surfaceDamaged(SurfaceInterface *surface, const Region &bufferRegion);
    void markFullDamage(const char *why = "other");
    // what asked for new captures (Status "captureTriggers", per second)
    void noteTrigger(const QString &why);
    // the upscaled image is on screen (not minimized, not on another
    // desktop, a fullscreen overlay not stepped aside for another window)
    bool imageShown() const;
    void requestRepaint();
    bool ensureUpscalers(QString *error);
    bool capture(const QList<EffectWindow *> &windows);
    QRect takeDamage();
    double estimateMs(const QRect &rect, const LoadedModel *model) const;
    bool wantsDetection() const;
    void detectSource();
    QRect captureToInput(const QRect &r) const;
    void refine();
    bool paintTexture(const RenderTarget &renderTarget, const RenderViewport &viewport, const Region &deviceRegion,
                      bool clearOutput);
    // the window the image is drawn at in the stacking order
    EffectWindow *imageWindow() const;
public:
    void updateFrame();
private:
    void destroyFrame();
    void placeGameUnderFrame();
    void syncFrameActive();
    void memberActiveChanged();
    void forwardActivation();
    // Of the game and its frame, only one is listed in the taskbar and the
    // task switcher.
    void updateListed();
    void keepGameHidden();
    // Old programs (Delphi, Visual Basic and the like) own their main window
    // through an invisible one, which is what the taskbar lists.
    bool isInvisibleHelper(const Window *w) const;
    bool helpersListedWrong() const;
    void updateHelpers();
    void restoreHelpers();
    void syncMinimized(bool fromFrame);
    QString saveIcon() const;
    GLuint currentOutput() const;

    NeuralUpscalerEffect *m_effect;
    EffectWindow *m_window;
    struct Dialog {
        QPointF offset; // in the game's picture
        QPointF content; // where the picture was then
        bool placed = false;
        int moves = 0; // since `window` started
        QElapsedTimer window;
    };
    QHash<EffectWindow *, Dialog> m_dialogs;
    QTimer m_dialogTimer;
    QPointer<Window> m_lastActive; // the game's window that had the focus last
    pid_t m_pid = 0;
    TargetSettings m_settings;
    QHash<QString, QString> m_session;
    QString m_profile;
    PresentMode m_mode = PresentMode::Surface;
    Layout m_layout;
    RectF m_dst;

    std::shared_ptr<LoadedModel> m_primaryModel, m_previewModel;
    std::unique_ptr<kup::Upscaler> m_primary, m_preview;
    QString m_error;

    std::unique_ptr<GLTexture> m_captureTexture;
    std::unique_ptr<GLFramebuffer> m_captureFbo;
    struct Wrapper {
        std::unique_ptr<GLTexture> texture;
        GLuint id = 0;
        QSize size;
    };
    Wrapper m_wrappers[2]; // primary, preview output
    GLTexture *wrap(int slot, GLuint tex, const QSize &size);
    void debugPaintState(const char *state);
public:
    // debug: log the windows stacked above the game that overlap its image
    void debugStacking();
    // debug: per output frame, check that the part of the image inside the
    // repainted region really got drawn
    void beginFrameCheck(const RenderTarget &renderTarget, const RenderViewport &viewport, const Region &deviceRegion);
    void endFrameCheck(LogicalOutput *screen);
private:
    QString m_stackingState;
    struct FrameCheck {
        bool active = false;
        Region expected; // device region of the image that must be drawn
        Region painted; // device region the image was drawn into
        Region screen; // repaint region of the frame
        Region dstRegion; // the whole image on this output
        int windowCalls = 0;
        Region windowRegion; // region KWin gave the main window
        int windowMask = 0;
        Region covered; // parts under windows stacked above the game
        QList<EffectWindow *> coveredBy;
        int missed = 0; // frames logged
        int frames = 0, occluded = 0, unexplained = 0; // for the summary
        double areaSum = 0; // share of the image in the repaint, summed
        QElapsedTimer summaryTimer;
    } m_frameCheck;
    QList<EffectWindow *> windowsAboveImage() const;
    const char *m_paintState = "";
    Region pendingDeviceRegion(const RenderViewport &viewport) const;
    // fullscreen: windows above the game on its output that are not drawn
    bool hiddenByFullscreen(EffectWindow *w) const;

    // damage in scene coordinates since the last capture
    bool m_fullDamage = true;
    QHash<QString, int> m_triggers; // since the last stats tick
    QJsonObject m_triggerRates; // per second, last stats tick
    QElapsedTimer m_triggerWindow;
    QHash<SurfaceInterface *, QString> m_surfaceLabels;
    bool m_wasShown = false;
    QSet<SurfaceInterface *> m_gameSurfaces; // the game window's own surfaces (game fps)
    QRect m_outDirty; // upscaled pixels changed by this update (top-down)
    void repaintOutput(const QRect &outRect);
    void requestCapture();
    bool m_captureNeeded = true;
    QRectF m_damage;
    QHash<SurfaceInterface *, QPointer<SurfaceItem>> m_surfaces;
    QHash<SurfaceInterface *, QMetaObject::Connection> m_surfaceConnections;

    // menu bar / explicit crop (Settings::crop), in capture pixels
    void updateCrop();
    QMargins m_crop;
    QSize m_cropFor; // capture size m_crop was found for
    int m_cropChecks = 0; // detections on m_cropFor
    QSize m_frameRequestedSize; // the frame client size last asked for
    mutable int m_isWine = -1; // isWineWindow(), once known
    QElapsedTimer m_lastCropCheck;
    // source detection (Wine display mode emulation)
    QRectF m_sourceRegion; // invalid: whole capture
    QSize m_sourceNative;
    bool m_sourceConfident = false;
    bool m_sourceLinear = false;
    QPointF m_sourcePhase;
    bool m_detectPending = true;
    QElapsedTimer m_lastDetect;
    std::unique_ptr<kup::SourceExtractor> m_extractor;
    GLuint m_sourceTexture = 0;
    QSize m_sourceTextureSize;
    // previous input, to find what really changed (clients over-report damage)
    QRegion filterUnchanged(const QRect &dirty);
    std::unique_ptr<kup::ChangeDetector> m_changes;
    GLuint m_previous = 0;
    QSize m_previousSize;
    bool m_previousFlip = true;
    qint64 m_lastChangedPixels = 0;
    GLuint m_input = 0; // texture the upscalers read
    bool m_inputFlip = true;

    // heavy model refinement: capture pixels the primary has not computed yet
    QRegion m_pending;
    QTimer m_settleTimer;
    // MaxFps: when the next game frame may be upscaled, and the timer that
    // upscales a frame that came in too early once it may.
    qint64 m_nextFrameNs = 0;
    QTimer m_fpsTimer;
    // New upscalers (other model or settings) have empty outputs: their first
    // frame is processed whole, even where the game did not change.
    bool m_freshUpscalers = false;
    QElapsedTimer m_clock;
    int m_upscaledFrames = 0; // since m_fpsWindow started, for status()
    QElapsedTimer m_fpsWindow;
    double m_measuredFps = 0;
    bool throttled();
    bool m_settled = true;
    QElapsedTimer m_lastRefine;

    std::unique_ptr<Frame> m_frame;
    std::unique_ptr<FrameImage> m_frameImage; // for window screenshots and thumbnails
    void updateFrameImage();
    void frameImageChanged();
    struct SavedState {
        bool valid = false;
        bool skipTaskbar = false, skipSwitcher = false, skipPager = false, keepBelow = false;
    } m_saved;
    struct Helper {
        QPointer<Window> window;
        SavedState saved;
        QList<QMetaObject::Connection> connections;
    };
    QList<Helper> m_helpers; // the invisible windows hidden along with the game
    static void restoreHelper(const Helper &h);
    // since when, and how often, the game's hidden state was put back
    QElapsedTimer m_hideTimer;
    int m_hideCount = 0;
    bool m_hidePending = false;
    bool m_focusInside = false; // the game or its frame had the focus last
    QList<QMetaObject::Connection> m_frameConnections;

    QPointer<OverlayWindow> m_overlay;
    mutable QPointer<QObject> m_overlayEffectWindow;

    // on-screen stats (NeuralUpscalerEffect::statsShown())
public:
    void updateStats();
    // Ends a period of the GPU usage and starts the next one. The effect calls it
    // when it reads KWin's own usage, so that both cover the same time.
    void endUsagePeriod(double seconds);
    void restartUsage();
    double gpuPercent() const { return m_gpuPercent; } // share of the time; -1 = unknown
    bool gpuTimersWork() const { return m_gpuTimerSupport != 0; }
    // GPU memory of this window's images. The networks' weights are shared
    // between windows: added to `nets` (network -> bytes) if given, else counted.
    qint64 vramBytes(QHash<const void *, qint64> *nets = nullptr) const;
private:
    QString statsText() const;
    QString vrrState() const;
    void paintStats(const RenderViewport &viewport, const Region &scissor);
    QTimer m_statsTimer;
    QString m_statsText;
    std::unique_ptr<GLTexture> m_statsTexture;
    QString m_statsTextureText;
    double m_statsTextureScale = 0;
    // GPU time of the upscaling work, from timestamp queries
    struct GpuQuery {
        unsigned int begin = 0, end = 0;
        bool pending = false;
    };
    GpuQuery m_gpuQueries[4];
    int m_gpuQueryNext = 0;
    int m_gpuTimerSupport = -1; // -1 unknown
    void collectGpuTimes();
    double m_gpuMsSum = 0, m_gpuMsPeak = 0;
    int m_gpuMsCount = 0;
    double m_gpuMs = -1, m_gpuMsMax = 0; // last second
    // the current usage period
    int m_gpuRuns = 0; // upscales, also those without a free query
    int m_usageCount = 0; // timed ones
    double m_usageMs = 0;
    double m_gpuPercent = -1;
    // frames the game committed (main surface)
    int m_gameFrames = 0;
    QElapsedTimer m_gameWindow;
    double m_gameFps = 0;

    // stats
    double m_lastCpuMs = 0;
    qint64 m_frames = 0;
};

} // namespace KWin
