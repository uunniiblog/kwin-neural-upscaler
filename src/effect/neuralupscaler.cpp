// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "neuralupscaler.h"

#include "inputrouter.h"
#include "log.h"
#include "screenshot.h"
#include "target.h"

#include <effect/effecthandler.h>
#include <effect/effectwindow.h>
#include <input.h>
#include <opengl/eglcontext.h>
#include <opengl/egldisplay.h>
#include <pointer_input.h>
#include <rules.h>
#include <window.h>
#include <workspace.h>

#include <KConfigGroup>
#include <kconfig_version.h>
#include <KGlobalAccel>
#include <KSharedConfig>

#include <QAction>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusConnectionInterface>
#include <QDateTime>
#include <QBuffer>
#include <QClipboard>
#include <QCoreApplication>
#include <QPixmap>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMimeData>
#include <QPointer>
#include <QThreadPool>
#include <QUrl>

#include <dlfcn.h>
#include <utility>

namespace KWin
{

static const QString s_configName = QStringLiteral("kwinneuralupscalerrc");

QString modeName(PresentMode mode)
{
    switch (mode) {
    case PresentMode::Auto:
        return QStringLiteral("auto");
    case PresentMode::Surface:
        return QStringLiteral("surface");
    case PresentMode::Fullscreen:
        return QStringLiteral("fullscreen");
    case PresentMode::Windowed:
        return QStringLiteral("windowed");
    case PresentMode::Framed:
        return QStringLiteral("framed");
    }
    return QString();
}

bool parseMode(const QString &s, PresentMode *mode)
{
    const QString l = s.trimmed().toLower();
    if (l == QLatin1String("auto")) {
        *mode = PresentMode::Auto;
    } else if (l == QLatin1String("surface") || l == QLatin1String("inplace")) {
        *mode = PresentMode::Surface;
    } else if (l == QLatin1String("fullscreen") || l == QLatin1String("fit")) {
        *mode = PresentMode::Fullscreen;
    } else if (l == QLatin1String("windowed") || l == QLatin1String("window")) {
        *mode = PresentMode::Windowed;
    } else if (l == QLatin1String("framed") || l == QLatin1String("frame")) {
        *mode = PresentMode::Framed;
    } else {
        return false;
    }
    return true;
}

static bool parseFilter(const QString &s, kup::Filter *filter)
{
    const QString l = s.trimmed().toLower();
    if (l == QLatin1String("lanczos")) {
        *filter = kup::Filter::Lanczos;
    } else if (l == QLatin1String("bilinear")) {
        *filter = kup::Filter::Bilinear;
    } else if (l == QLatin1String("nearest")) {
        *filter = kup::Filter::Nearest;
    } else if (l == QLatin1String("catmullrom") || l == QLatin1String("catmull-rom") || l == QLatin1String("bicubic")) {
        *filter = kup::Filter::CatmullRom;
    } else {
        return false;
    }
    return true;
}

static bool parseCrt(const QString &s, kup::Crt *crt)
{
    static const QHash<QString, kup::Crt> names{{QStringLiteral("off"), kup::Crt::Off},
                                                 {QStringLiteral("subtle"), kup::Crt::Subtle},
                                                 {QStringLiteral("monitor"), kup::Crt::Monitor},
                                                 {QStringLiteral("tv"), kup::Crt::Tv}};
    const auto it = names.constFind(s.toLower());
    if (it == names.constEnd()) {
        return false;
    }
    *crt = *it;
    return true;
}

static const QStringList &debandNames()
{
    static const QStringList names{QStringLiteral("off"), QStringLiteral("low"), QStringLiteral("medium"), QStringLiteral("high")};
    return names;
}

static QString crtName(kup::Crt c)
{
    switch (c) {
    case kup::Crt::Subtle:
        return QStringLiteral("subtle");
    case kup::Crt::Monitor:
        return QStringLiteral("monitor");
    case kup::Crt::Tv:
        return QStringLiteral("tv");
    case kup::Crt::Off:
        break;
    }
    return QStringLiteral("off");
}

static bool parseCurve(const QString &s, kup::CrtCurve *c)
{
    const QString v = s.toLower();
    if (v == QLatin1String("off") || v == QLatin1String("false") || v == QLatin1String("0")) {
        *c = kup::CrtCurve::Off;
    } else if (v == QLatin1String("light") || v == QLatin1String("true") || v == QLatin1String("1")) {
        *c = kup::CrtCurve::Light;
    } else if (v == QLatin1String("crt") || v == QLatin1String("strong")) {
        *c = kup::CrtCurve::Strong;
    } else {
        return false;
    }
    return true;
}

static QString curveName(kup::CrtCurve c)
{
    return c == kup::CrtCurve::Strong ? QStringLiteral("crt") : c == kup::CrtCurve::Light ? QStringLiteral("light") : QStringLiteral("off");
}

static QString filterName(kup::Filter f)
{
    switch (f) {
    case kup::Filter::Lanczos:
        return QStringLiteral("lanczos");
    case kup::Filter::Bilinear:
        return QStringLiteral("bilinear");
    case kup::Filter::Nearest:
        return QStringLiteral("nearest");
    case kup::Filter::CatmullRom:
        return QStringLiteral("catmullrom");
    }
    return QString();
}

static QString processCommandLine(pid_t pid)
{
    QFile f(QStringLiteral("/proc/%1/cmdline").arg(pid));
    if (!f.open(QIODevice::ReadOnly)) {
        return QString();
    }
    QByteArray data = f.read(8192);
    data.replace('\0', ' ');
    return QString::fromLocal8Bit(data).trimmed();
}

static pid_t parentPid(pid_t pid)
{
    QFile f(QStringLiteral("/proc/%1/stat").arg(pid));
    if (!f.open(QIODevice::ReadOnly)) {
        return 0;
    }
    const QByteArray data = f.read(1024);
    // "pid (comm) state ppid ...": comm may contain spaces/parentheses
    const int close = data.lastIndexOf(')');
    if (close < 0) {
        return 0;
    }
    const QList<QByteArray> fields = data.mid(close + 2).split(' ');
    return fields.size() > 1 ? fields[1].toInt() : 0;
}

static bool isDescendant(pid_t pid, pid_t ancestor)
{
    for (int depth = 0; pid > 1 && depth < 64; ++depth) {
        if (pid == ancestor) {
            return true;
        }
        pid = parentPid(pid);
    }
    return false;
}

bool NeuralUpscalerEffect::supported()
{
    if (!effects->isOpenGLCompositing()) {
        return false;
    }
    EglContext *context = effects->openglContext();
    // compute shaders + image load/store: GLES 3.1 (or desktop GL 4.3)
    if (!context) {
        return false;
    }
    const bool gles = context->openglVersionString().startsWith("OpenGL ES");
    return gles ? context->hasVersion(Version(3, 1)) : context->hasVersion(Version(4, 3));
}

NeuralUpscalerEffect::NeuralUpscalerEffect()
    : m_router(std::make_unique<InputRouter>(this))
{
    loadConfig();
    syncVrrRules(); // rules left over from a crash

    m_presentationTimer.setSingleShot(true);
    m_osdTimer.setSingleShot(true);
    m_osdTimer.setInterval(1500);
    connect(&m_osdTimer, &QTimer::timeout, this, []() {
        effects->hideOnScreenMessage();
    });
    m_measureTimer.setSingleShot(true);
    m_measureTimer.setInterval(4000);
    connect(&m_measureTimer, &QTimer::timeout, this, &NeuralUpscalerEffect::updateUsageTimer);
    m_usageTimer.setInterval(1000);
    connect(&m_usageTimer, &QTimer::timeout, this, &NeuralUpscalerEffect::sampleUsage);
    m_presentationTimer.setInterval(0);
    connect(&m_presentationTimer, &QTimer::timeout, this, &NeuralUpscalerEffect::updatePresentation);

    connect(effects, &EffectsHandler::windowAdded, this, &NeuralUpscalerEffect::windowAdded);
    connect(effects, &EffectsHandler::windowClosed, this, &NeuralUpscalerEffect::windowClosed);
    connect(effects, &EffectsHandler::windowActivated, this, [this](EffectWindow *w) {
        for (const auto &t : m_targets) {
            t->activeWindowChanged(w);
        }
        schedulePresentationUpdate();
    });
    connect(effects, &EffectsHandler::desktopChanged, this, &NeuralUpscalerEffect::schedulePresentationUpdate);
    connect(effects, &EffectsHandler::stackingOrderChanged, this, [this]() {
        for (const auto &t : m_targets) {
            t->debugStacking();
            if (t->mode() != PresentMode::Surface) {
                t->invalidate("stacking order");
            }
        }
    });

    addShortcut(QStringLiteral("NeuralUpscaler Toggle"), QStringLiteral("KWin Neural Upscaler: Toggle on Active Window"),
                QKeySequence(Qt::META | Qt::SHIFT | Qt::Key_U), [this]() {
                    Toggle();
                });
    addShortcut(QStringLiteral("NeuralUpscaler Cycle Model"), QStringLiteral("KWin Neural Upscaler: Next Model"),
                QKeySequence(Qt::META | Qt::SHIFT | Qt::Key_M), [this]() {
                    osd(QStringLiteral("Upscaler model: %1").arg(CycleModel()));
                });
    addShortcut(QStringLiteral("NeuralUpscaler Cycle Mode"), QStringLiteral("KWin Neural Upscaler: Next Presentation Mode"),
                QKeySequence(Qt::META | Qt::SHIFT | Qt::Key_I), [this]() {
                    osd(QStringLiteral("Upscaler mode: %1").arg(CycleMode()));
                });
    addShortcut(QStringLiteral("NeuralUpscaler Cycle Profile"), QStringLiteral("KWin Neural Upscaler: Next Profile"),
                QKeySequence(Qt::META | Qt::SHIFT | Qt::Key_K), [this]() {
                    const QString p = CycleProfile();
                    osd(p.isEmpty() ? QStringLiteral("Upscaler: nothing is upscaled") : QStringLiteral("Upscaler profile: %1").arg(p));
                });
    addShortcut(QStringLiteral("NeuralUpscaler Stats"), QStringLiteral("KWin Neural Upscaler: Show or Hide On-Screen Stats"),
                QKeySequence(Qt::META | Qt::SHIFT | Qt::Key_O), [this]() {
                    setStatsShown(!m_extras.stats);
                    saveDefaults();
                });
    addShortcut(QStringLiteral("NeuralUpscaler Screenshot"), QStringLiteral("KWin Neural Upscaler: Screenshot of the Upscaled Image"),
                QKeySequence(Qt::META | Qt::SHIFT | Qt::Key_P), [this]() {
                    const QString r = Screenshot(QString());
                    if (r.startsWith(QLatin1String("error: "))) {
                        osd(QStringLiteral("Screenshot: %1").arg(r.mid(7)));
                    }
                });

    QDBusConnection::sessionBus().registerObject(QStringLiteral("/NeuralUpscaler"), QStringLiteral("org.kde.kwin.NeuralUpscaler"), this,
                                                 QDBusConnection::ExportScriptableSlots | QDBusConnection::ExportScriptableSignals);

    input()->installInputEventFilter(m_router.get());

    const auto windows = effects->stackingOrder();
    for (EffectWindow *w : windows) {
        windowAdded(w);
    }
}

void NeuralUpscalerEffect::addShortcut(const QString &id, const QString &text, const QKeySequence &seq, std::function<void()> slot)
{
    QAction *a = new QAction(this);
    a->setAutoRepeat(false);
    a->setObjectName(id);
    a->setText(text);
    KGlobalAccel::self()->setDefaultShortcut(a, {seq});
    KGlobalAccel::self()->setShortcut(a, {seq}); // a stored (user) shortcut wins
    connect(a, &QAction::triggered, this, std::move(slot));
    m_shortcuts.insert(id, Shortcut{a, text, seq});
}

NeuralUpscalerEffect::~NeuralUpscalerEffect()
{
    QDBusConnection::sessionBus().unregisterObject(QStringLiteral("/NeuralUpscaler"));
    for (const auto &t : m_targets) {
        m_router->targetRemoved(t.get());
    }
    input()->uninstallInputEventFilter(m_router.get());
    if (effects->makeOpenGLContextCurrent()) {
        for (const auto &t : m_targets) {
            t->releaseGL();
        }
        m_models.releaseGL();
    }
    // emptied before the targets are destroyed, as in detach()
    std::exchange(m_targets, {}).clear();
    // no game is upscaled any more: remove our rules from the file (KWin
    // may be shutting down: its rule book is left alone)
    syncVrrRules(false);
}

int NeuralUpscalerEffect::requestedEffectChainPosition() const
{
    return 95;
}

bool NeuralUpscalerEffect::isActive() const
{
    return !m_targets.empty();
}

// ---------------------------------------------------------------- config

void NeuralUpscalerEffect::loadConfig()
{
    m_models.rescan();
    KSharedConfig::Ptr config = KSharedConfig::openConfig(s_configName);
    config->reparseConfiguration();

    TargetSettings d;
    QString defaultModel;
    for (const char *candidate : {"cunny-4x16", "cunny-fast", "artcnn-c4f16", "nene2x-medium", "artcnn-c4f32", "cunny-8x32"}) {
        if (m_models.contains(QLatin1String(candidate))) {
            defaultModel = QLatin1String(candidate);
            break;
        }
    }
    if (defaultModel.isEmpty()) {
        const QStringList names = m_models.names();
        defaultModel = names.size() > 1 ? names[1] : names[0];
    }
    d.model = defaultModel;
    QHash<QString, QString> general;
    const KConfigGroup g = config->group(QStringLiteral("General"));
    const auto keys = g.keyList();
    for (const QString &key : keys) {
        general.insert(key, g.readEntry(key, QString()));
    }
    applyOverrides(d, general);
    if (!m_models.contains(d.model)) {
        kuplog::warning("model %s not found, using %s", qPrintable(d.model), qPrintable(defaultModel));
        d.model = defaultModel;
    }
    m_defaults = d;

    m_extras = Extras();
    m_extras.screenshotDir = g.readEntry("ScreenshotDir", QString());
    m_extras.screenshotName = g.readEntry("ScreenshotName", QString::fromLatin1(kupshot::defaultName()));
    const QString format = g.readEntry("ScreenshotFormat", QStringLiteral("png"));
    if (kupshot::formats().contains(format)) {
        m_extras.screenshotFormat = format;
    }
    m_extras.screenshotQuality = std::clamp(g.readEntry("ScreenshotQuality", 95), 1, 100);
    m_extras.screenshotOriginal = g.readEntry("ScreenshotOriginal", false);
    m_extras.screenshotClipboard = g.readEntry("ScreenshotClipboard", false);
    m_extras.stats = g.readEntry("Stats", false);
    updateUsageTimer();
    m_extras.debugLogFile = g.readEntry("DebugLogFile", QString());
    m_extras.debug = g.readEntry("Debug", false);
    m_extras.cycleModels = g.hasKey("CycleModels") ? parseCycleModels(g.readEntry("CycleModels", QStringList())) : defaultCycleModels();
    m_extras.cycleModes = g.readEntry("CycleModes", m_extras.cycleModes);
    kuplog::setFile(m_extras.debugLogFile);
    g_kupDebug = m_extras.debug;

    m_rules.clear();
    // saved in the settings window first, so that rules written by hand win
    QStringList groups;
    const QStringList allGroups = config->groupList();
    for (const QString &name : allGroups) {
        if (name.startsWith(QLatin1String("Saved-"))) {
            groups << name;
        }
    }
    for (const QString &name : allGroups) {
        if (name.startsWith(QLatin1String("Rule"))) {
            groups << name;
        }
    }
    for (const QString &name : std::as_const(groups)) {
        const KConfigGroup rg = config->group(name);
        Rule rule;
        rule.name = name;
        rule.saved = name.startsWith(QLatin1String("Saved-"));
        rule.label = rg.readEntry("Name", name.mid(name.indexOf(QLatin1Char('-')) + 1));
        rule.profile = rg.readEntry("Profile", QString());
        if (rule.profile == QLatin1String("Default")) {
            rule.profile.clear();
        }
        const auto regex = [](const QString &pattern) {
            return pattern.isEmpty() ? QRegularExpression() : QRegularExpression(pattern, QRegularExpression::CaseInsensitiveOption);
        };
        rule.windowClass = regex(rg.readEntry("Class", QString()));
        rule.caption = regex(rg.readEntry("Caption", QString()));
        rule.executable = regex(rg.readEntry("Executable", QString()));
        rule.autoEnable = rg.readEntry("AutoEnable", false);
        const auto rkeys = rg.keyList();
        for (const QString &key : rkeys) {
            if (key != QLatin1String("Class") && key != QLatin1String("Caption") && key != QLatin1String("Executable")
                && key != QLatin1String("AutoEnable") && key != QLatin1String("Name") && key != QLatin1String("Profile")) {
                rule.overrides.insert(key, rg.readEntry(key, QString()));
            }
        }
        m_rules.append(rule);
    }
    loadProfiles(config);
}

// Profiles that come with the effect, written once so that they can be
// changed and deleted like the user's own.
static QList<std::pair<QString, QHash<QString, QString>>> builtinProfiles()
{
    const auto look = [](std::initializer_list<std::pair<const char *, const char *>> values) {
        QHash<QString, QString> h;
        for (const auto &[k, v] : values) {
            h.insert(QLatin1String(k), QLatin1String(v));
        }
        return h;
    };
    return {
        {QStringLiteral("Sharp VN"), look({{"Model", "cunny-8x32"}})},
        {QStringLiteral("Light"), look({{"Model", "cunny-fast"}})},
        {QStringLiteral("Pixel art"), look({{"Model", "none"}, {"SharpPixels", "true"}, {"Filter", "nearest"}})},
        {QStringLiteral("Bilinear CRT"), look({{"Model", "none"}, {"Filter", "bilinear"}, {"Crt", "monitor"}})},
    };
}

void NeuralUpscalerEffect::loadProfiles(KSharedConfig::Ptr config)
{
    KConfigGroup g = config->group(QStringLiteral("General"));
    if (!g.readEntry("ProfilesCreated", false)) {
        for (const auto &[name, values] : builtinProfiles()) {
            KConfigGroup pg = config->group(QStringLiteral("Profile-") + name);
            if (!pg.exists()) {
                for (auto it = values.cbegin(); it != values.cend(); ++it) {
                    pg.writeEntry(it.key(), it.value());
                }
            }
        }
        g.writeEntry("ProfilesCreated", true);
        config->sync();
    }
    m_profiles.clear();
    const QStringList groups = config->groupList();
    for (const QString &name : groups) {
        if (!name.startsWith(QLatin1String("Profile-")) || name.size() <= 8) {
            continue;
        }
        const KConfigGroup pg = config->group(name);
        QHash<QString, QString> values;
        const auto keys = pg.keyList();
        for (const QString &key : keys) {
            if (lookKeys().contains(key)) {
                values.insert(key, pg.readEntry(key, QString()));
            }
        }
        m_profiles.insert(name.mid(8), values);
    }
}

bool NeuralUpscalerEffect::applyOverrides(TargetSettings &s, const QHash<QString, QString> &values) const
{
    bool allOk = true;
    for (auto it = values.cbegin(); it != values.cend(); ++it) {
        const QString &k = it.key();
        const QString &v = it.value();
        bool ok = true;
        if (k == QLatin1String("Model")) {
            s.model = v;
        } else if (k == QLatin1String("Source")) {
            ok = v == QLatin1String("auto") || v == QLatin1String("full") || QRegularExpression(QStringLiteral("^\\d+x\\d+$")).match(v).hasMatch();
            if (ok) {
                s.source = v;
            }
        } else if (k == QLatin1String("PreviewModel")) {
            s.previewModel = v;
        } else if (k == QLatin1String("Mode")) {
            ok = parseMode(v, &s.mode);
        } else if (k == QLatin1String("AutoFallback")) {
            ok = parseMode(v, &s.autoFallback) && s.autoFallback != PresentMode::Auto;
        } else if (k == QLatin1String("Filter")) {
            ok = parseFilter(v, &s.upscaler.filter);
        } else if (k == QLatin1String("PerChannel")) {
            s.upscaler.perChannel = v == QLatin1String("true") || v == QLatin1String("1");
        } else if (k == QLatin1String("AntiRing")) {
            s.upscaler.antiRing = v == QLatin1String("true") || v == QLatin1String("1");
        } else if (k == QLatin1String("LinearLight")) {
            s.upscaler.linearLight = v == QLatin1String("true") || v == QLatin1String("1");
        } else if (k == QLatin1String("MaxStages")) {
            s.upscaler.maxStages = std::clamp(v.toInt(&ok), 0, 3);
        } else if (k == QLatin1String("WindowedScale")) {
            s.windowedScale = v.toDouble(&ok);
        } else if (k == QLatin1String("FillScreen")) {
            s.fillScreen = v == QLatin1String("true") || v == QLatin1String("1");
        } else if (k == QLatin1String("Crt")) {
            ok = parseCrt(v, &s.upscaler.crt);
        } else if (k == QLatin1String("CrtCurvature")) {
            ok = parseCurve(v, &s.upscaler.crtCurve);
        } else if (k == QLatin1String("CrtBrightness")) {
            s.upscaler.crtBrightness = v.toInt(&ok);
            ok = ok && s.upscaler.crtBrightness >= 50 && s.upscaler.crtBrightness <= 200;
        } else if (k == QLatin1String("Crop")) {
            static const QRegularExpression margins(QStringLiteral("^\\d{1,4}(,\\d{1,4}){0,3}$"));
            const int n = v.count(QLatin1Char(',')) + 1;
            ok = v == QLatin1String("auto") || v == QLatin1String("off") || (margins.match(v).hasMatch() && (n == 1 || n == 4));
            if (ok) {
                s.crop = v;
            }
        } else if (k == QLatin1String("AdaptiveSync")) {
            s.adaptiveSync = v == QLatin1String("true") || v == QLatin1String("1");
        } else if (k == QLatin1String("Deband")) {
            const int i = debandNames().indexOf(v.toLower());
            ok = i >= 0;
            if (ok) {
                s.upscaler.deband = i;
            }
        } else if (k == QLatin1String("SharpPixels")) {
            s.upscaler.sharpPixels = v == QLatin1String("true") || v == QLatin1String("1");
        } else if (k == QLatin1String("RefineBudgetMs")) {
            s.refineBudgetMs = std::max(0.5, v.toDouble(&ok));
        } else if (k == QLatin1String("SettleMs")) {
            s.settleMs = std::max(0, v.toInt(&ok));
        } else if (k == QLatin1String("MaxFps")) {
            s.maxFps = v.toInt(&ok);
            ok = ok && s.maxFps >= 0 && s.maxFps <= 1000;
        } else if (k == QLatin1String("GpuMacPerMs")) {
            s.gpuMacPerMs = std::max(1e8, v.toDouble(&ok));
        }
        if (!ok) {
            kuplog::warning("bad value %s=%s", qPrintable(k), qPrintable(v));
            allOk = false;
        }
    }
    return allOk;
}

void NeuralUpscalerEffect::saveDefaults()
{
    // after the change is complete: listeners call Options() right away
    QMetaObject::invokeMethod(this, &NeuralUpscalerEffect::OptionsChanged, Qt::QueuedConnection);
    KSharedConfig::Ptr config = KSharedConfig::openConfig(s_configName);
    KConfigGroup g = config->group(QStringLiteral("General"));
    g.writeEntry("Model", m_defaults.model);
    g.writeEntry("PreviewModel", m_defaults.previewModel);
    g.writeEntry("Mode", modeName(m_defaults.mode));
    g.writeEntry("Filter", filterName(m_defaults.upscaler.filter));
    g.writeEntry("Source", m_defaults.source);
    g.writeEntry("PerChannel", m_defaults.upscaler.perChannel);
    g.writeEntry("AntiRing", m_defaults.upscaler.antiRing);
    g.writeEntry("LinearLight", m_defaults.upscaler.linearLight);
    g.writeEntry("WindowedScale", m_defaults.windowedScale);
    g.writeEntry("AutoFallback", modeName(m_defaults.autoFallback));
    g.writeEntry("MaxStages", m_defaults.upscaler.maxStages);
    g.writeEntry("FillScreen", m_defaults.fillScreen);
    g.writeEntry("SharpPixels", m_defaults.upscaler.sharpPixels);
    g.writeEntry("Crt", crtName(m_defaults.upscaler.crt));
    g.writeEntry("CrtCurvature", curveName(m_defaults.upscaler.crtCurve));
    g.writeEntry("CrtBrightness", m_defaults.upscaler.crtBrightness);
    g.writeEntry("Deband", debandNames().value(m_defaults.upscaler.deband));
    g.writeEntry("Crop", m_defaults.crop);
    g.writeEntry("AdaptiveSync", m_defaults.adaptiveSync);
    g.deleteEntry("IntegerScale"); // replaced by FillScreen
    g.writeEntry("RefineBudgetMs", m_defaults.refineBudgetMs);
    g.writeEntry("SettleMs", m_defaults.settleMs);
    g.writeEntry("MaxFps", m_defaults.maxFps);
    g.writeEntry("ScreenshotDir", m_extras.screenshotDir);
    g.writeEntry("ScreenshotName", m_extras.screenshotName);
    g.writeEntry("ScreenshotFormat", m_extras.screenshotFormat);
    g.writeEntry("ScreenshotQuality", m_extras.screenshotQuality);
    g.writeEntry("ScreenshotOriginal", m_extras.screenshotOriginal);
    g.writeEntry("ScreenshotClipboard", m_extras.screenshotClipboard);
    g.writeEntry("Stats", m_extras.stats);
    g.writeEntry("Debug", m_extras.debug);
    g.writeEntry("CycleModels", m_extras.cycleModels.isEmpty() ? QStringList{QStringLiteral("all")} : m_extras.cycleModels);
    g.writeEntry("CycleModes", m_extras.cycleModes);
    g.writeEntry("DebugLogFile", m_extras.debugLogFile);
#if KCONFIG_VERSION >= QT_VERSION_CHECK(6, 33, 0)
    config->syncLater();
#else
    config->syncNow();
#endif
}

TargetSettings NeuralUpscalerEffect::settingsFor(EffectWindow *w, bool *autoEnable) const
{
    return resolve(w, {}, nullptr, autoEnable);
}

QList<const Rule *> NeuralUpscalerEffect::matchRules(EffectWindow *w) const
{
    QString cmdline;
    QList<const Rule *> matching;
    for (const Rule &rule : m_rules) {
        if (rule.windowClass.isValid() && !rule.windowClass.pattern().isEmpty() && !rule.windowClass.match(w->windowClass()).hasMatch()) {
            continue;
        }
        if (rule.caption.isValid() && !rule.caption.pattern().isEmpty() && !rule.caption.match(w->caption()).hasMatch()) {
            continue;
        }
        if (rule.executable.isValid() && !rule.executable.pattern().isEmpty()) {
            if (cmdline.isNull()) {
                cmdline = processCommandLine(w->pid());
            }
            if (!rule.executable.match(cmdline).hasMatch()) {
                continue;
            }
        }
        matching << &rule;
    }
    return matching;
}

TargetSettings NeuralUpscalerEffect::resolve(EffectWindow *w, const QHash<QString, QString> &session, QString *profileOut,
                                             bool *autoEnable) const
{
    const QList<const Rule *> matching = matchRules(w);
    if (autoEnable) {
        *autoEnable = std::any_of(matching.cbegin(), matching.cend(), [](const Rule *r) {
            return r->autoEnable;
        });
    }
    QString profile;
    for (const Rule *rule : std::as_const(matching)) {
        if (!rule->profile.isEmpty()) {
            profile = rule->profile;
        }
    }
    if (session.contains(QStringLiteral("Profile"))) {
        profile = session.value(QStringLiteral("Profile"));
    }
    if (profile == QLatin1String("Default") || !m_profiles.contains(profile)) {
        profile.clear();
    }
    TargetSettings s = m_defaults;
    if (!profile.isEmpty()) {
        applyOverrides(s, m_profiles.value(profile));
    }
    for (const Rule *rule : std::as_const(matching)) {
        applyOverrides(s, rule->overrides);
    }
    QHash<QString, QString> changes = session;
    changes.remove(QStringLiteral("Profile"));
    applyOverrides(s, changes);
    if (!m_models.contains(s.model)) {
        s.model = m_defaults.model;
    }
    if (profileOut) {
        *profileOut = profile;
    }
    return s;
}

void NeuralUpscalerEffect::refreshTarget(Target *t)
{
    QString profile;
    const TargetSettings s = resolve(t->window(), t->session(), &profile, nullptr);
    t->setProfile(profile);
    t->setSettings(s);
}

void NeuralUpscalerEffect::refreshTargets()
{
    for (const auto &t : m_targets) {
        refreshTarget(t.get());
    }
    syncVrrRules();
}

void NeuralUpscalerEffect::reconfigure(ReconfigureFlags)
{
    loadConfig();
    refreshTargets();
}

void NeuralUpscalerEffect::Reload()
{
    loadConfig();
    refreshTargets();
    Q_EMIT OptionsChanged();
}

// ---------------------------------------------------------------- targets

Target *NeuralUpscalerEffect::targetFor(EffectWindow *w) const
{
    for (const auto &t : m_targets) {
        if (t->window() == w || t->isFrame(w)) {
            return t.get();
        }
    }
    for (const auto &t : m_targets) {
        if (t->isMember(w)) {
            return t.get();
        }
    }
    return nullptr;
}

Target *NeuralUpscalerEffect::activeTarget() const
{
    if (Target *t = targetFor(effects->activeWindow())) {
        return t;
    }
    return m_targets.empty() ? nullptr : m_targets.front().get();
}

bool NeuralUpscalerEffect::attach(EffectWindow *w)
{
    return attach(w, {});
}

bool NeuralUpscalerEffect::attach(EffectWindow *w, const QHash<QString, QString> &overrides)
{
    if (!w || w->isDeleted() || !w->window() || !w->window()->surface() || w->isDesktop() || w->isDock()) {
        return false;
    }
    for (const auto &t : m_targets) {
        if (t->window() == w) {
            return true;
        }
    }
    QString profile;
    const TargetSettings settings = resolve(w, overrides, &profile, nullptr);
    auto target = std::make_unique<Target>(this, w, settings);
    target->setSession(overrides);
    target->setProfile(profile);
    m_targets.push_back(std::move(target));
    updateUsageTimer();
    syncVrrRules();
    kuplog::info("upscaling \"%s\" (%s, pid %d): mode %s, model %s", qPrintable(w->caption()), qPrintable(w->windowClass()), int(w->pid()),
                  qPrintable(modeName(settings.mode)), qPrintable(settings.model));
    schedulePresentationUpdate();
    effects->addRepaintFull();
    return true;
}

void NeuralUpscalerEffect::detach(EffectWindow *w)
{
    for (auto it = m_targets.begin(); it != m_targets.end(); ++it) {
        if ((*it)->window() == w) {
            kuplog::info("stopped upscaling \"%s\"", qPrintable(w->caption()));
            m_router->targetRemoved(it->get());
            if (effects->makeOpenGLContextCurrent()) {
                (*it)->releaseGL();
            }
            // Out of the list first, destroyed after: destroying it restores
            // the game window and removes its frame, KWin reports the new
            // stacking order at once, and our handler walks the list (which
            // has an empty slot in the middle of an erase).
            std::unique_ptr<Target> removed = std::move(*it);
            m_targets.erase(it);
            removed.reset();
            updateUsageTimer();
            syncVrrRules();
            effects->addRepaintFull();
            return;
        }
    }
}

void NeuralUpscalerEffect::windowAdded(EffectWindow *w)
{
    for (const auto &t : m_targets) {
        if (t->claimFrame(w)) {
            return;
        }
    }
    if (Target *t = targetFor(w)) {
        t->invalidate("window added");
        schedulePresentationUpdate();
        return;
    }
    // KWin's internal windows include our overlay, which is created while
    // the list of targets is walked: nothing may be attached then
    if (w->internalWindow() || (!w->isNormalWindow() && !w->isDialog())) {
        return;
    }
    bool autoEnable = false;
    settingsFor(w, &autoEnable);
    if (autoEnable) {
        attach(w);
        return;
    }
    attachPending();
}

void NeuralUpscalerEffect::windowClosed(EffectWindow *w)
{
    for (const auto &t : m_targets) {
        if (t->window() == w) {
            detach(w);
            return;
        }
    }
    if (Target *t = targetFor(w)) {
        t->invalidate("window closed");
    }
}

static QString processTag(pid_t pid)
{
    QFile f(QStringLiteral("/proc/%1/environ").arg(pid));
    if (!f.open(QIODevice::ReadOnly)) {
        return QString();
    }
    const QList<QByteArray> vars = f.readAll().split('\0');
    for (const QByteArray &v : vars) {
        static const QByteArray prefix = QByteArrayLiteral("KUP_TAG=");
        if (v.startsWith(prefix)) {
            return QString::fromLocal8Bit(v.mid(prefix.size()));
        }
    }
    return QString();
}

void NeuralUpscalerEffect::attachPending()
{
    if (m_pending.isEmpty()) {
        return;
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    m_pending.removeIf([now](const PendingAttach &p) {
        return p.deadline < now;
    });
    // Pending entries stay until they expire: a game often shows a launcher
    // or splash window first, and the real window must still be picked up.
    for (const PendingAttach &p : std::as_const(m_pending)) {
        EffectWindow *best = nullptr;
        double bestArea = 0;
        const auto windows = effects->stackingOrder();
        for (EffectWindow *w : windows) {
            if (w->isDeleted() || !w->isNormalWindow() || w->pid() <= 0 || targetFor(w)) {
                continue;
            }
            const RectF g = w->frameGeometry();
            if (g.width() < 160 || g.height() < 120) {
                continue;
            }
            const bool match = (p.pid > 0 && isDescendant(w->pid(), p.pid)) || (!p.tag.isEmpty() && processTag(w->pid()) == p.tag);
            if (match && g.width() * g.height() > bestArea) {
                best = w;
                bestArea = g.width() * g.height();
            }
        }
        if (best) {
            attach(best, p.overrides);
        }
    }
}

void NeuralUpscalerEffect::schedulePresentationUpdate()
{
    m_presentationTimer.start();
}

void NeuralUpscalerEffect::updatePresentation()
{
    for (const auto &t : m_targets) {
        t->updatePresentation();
    }
}

Target *NeuralUpscalerEffect::targetForInput(const QPointF &pos, Qt::KeyboardModifiers modifiers) const
{
    Window *focus = input()->pointer()->focus();
    for (const auto &t : m_targets) {
        if (t->mode() == PresentMode::Fullscreen) {
            EffectWindow *overlay = t->overlayWindow();
            if (overlay && focus == overlay->window()) {
                return t.get();
            }
        }
    }
    if (modifiers & Qt::MetaModifier) {
        return nullptr; // window management gestures
    }
    for (const auto &t : m_targets) {
        if (t->ownsImagePoint(pos)) {
            return t.get();
        }
    }
    return nullptr;
}

Target *NeuralUpscalerEffect::windowedTargetAt(const QPointF &pos) const
{
    for (const auto &t : m_targets) {
        if (t->mode() == PresentMode::Windowed && t->ownsImagePoint(pos)) {
            return t.get();
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------- painting

void NeuralUpscalerEffect::prePaintScreen(ScreenPrePaintData &data)
{
    for (const auto &t : m_targets) {
        t->updateLayout();
    }
    effects->prePaintScreen(data);
}

bool NeuralUpscalerEffect::paintScreen(const RenderTarget &renderTarget, const RenderViewport &viewport, int mask, const Region &deviceRegion,
                                   LogicalOutput *screen)
{
    for (const auto &t : m_targets) {
        t->update();
        t->beginFrameCheck(renderTarget, viewport, deviceRegion);
    }
    const bool ret = effects->paintScreen(renderTarget, viewport, mask, deviceRegion, screen);
    for (const auto &t : m_targets) {
        t->endFrameCheck(screen);
    }
    return ret;
}

void NeuralUpscalerEffect::prePaintWindow(RenderView *view, EffectWindow *w, WindowPrePaintData &data)
{
    for (const auto &t : m_targets) {
        t->prePaintWindow(w, data.mask);
    }
    effects->prePaintWindow(view, w, data);
}

bool NeuralUpscalerEffect::paintWindow(const RenderTarget &renderTarget, const RenderViewport &viewport, EffectWindow *w, int mask,
                                   const Region &deviceRegion, WindowPaintData &data)
{
    for (const auto &t : m_targets) {
        if (t->paintWindow(renderTarget, viewport, w, mask, deviceRegion, data)) {
            return true;
        }
    }
    return effects->paintWindow(renderTarget, viewport, w, mask, deviceRegion, data);
}

// ---------------------------------------------------------------- D-Bus

void NeuralUpscalerEffect::setStatsShown(bool shown)
{
    m_extras.stats = shown;
    updateUsageTimer();
    for (const auto &t : m_targets) {
        t->updateStats();
    }
    effects->addRepaintFull();
}

void NeuralUpscalerEffect::osd(const QString &text)
{
    // Plasma's OSD service (the volume/brightness popup) sizes itself to every
    // message. KWin's own message box is only the fallback: once it has shown
    // a short message it never grows again, cutting longer ones.
    const QString service = QStringLiteral("org.kde.plasmashell");
    QDBusConnectionInterface *bus = QDBusConnection::sessionBus().interface();
    if (bus && bus->isServiceRegistered(service)) {
        QDBusMessage msg = QDBusMessage::createMethodCall(service, QStringLiteral("/org/kde/osdService"), QStringLiteral("org.kde.osdService"),
                                                          QStringLiteral("showText"));
        msg << QStringLiteral("zoom-in") << text;
        QDBusConnection::sessionBus().asyncCall(msg);
        return;
    }
    effects->showOnScreenMessage(text, QStringLiteral("zoom-in"));
    m_osdTimer.start(); // one timer, so an old message cannot hide a newer one
}

void NeuralUpscalerEffect::notifySaved(const QString &title, const QString &path)
{
    const QVariantMap hints{
        // Plasma's history keeps only notifications of programs it knows
        {QStringLiteral("desktop-entry"), QStringLiteral("kwin-neural-upscaler-settings")},
        // shown as a preview, with a menu to open the file or its folder
        {QStringLiteral("x-kde-urls"), QStringList{QUrl::fromLocalFile(path).toString(QUrl::FullyEncoded)}},
    };
    QDBusMessage msg = QDBusMessage::createMethodCall(QStringLiteral("org.freedesktop.Notifications"), QStringLiteral("/org/freedesktop/Notifications"),
                                                      QStringLiteral("org.freedesktop.Notifications"), QStringLiteral("Notify"));
    // the text may contain markup, and file names come from window titles
    msg << QStringLiteral("KWin Neural Upscaler") << 0u << QStringLiteral("zoom-in") << title << QFileInfo(path).fileName().toHtmlEscaped()
        << QStringList() << hints << -1;
    // never wait for the answer: the notification server may be waiting for KWin
    QDBusConnection::sessionBus().asyncCall(msg);
}

bool NeuralUpscalerEffect::Toggle()
{
    EffectWindow *w = effects->activeWindow();
    if (!w) {
        return false;
    }
    if (Target *t = targetFor(w)) {
        detach(t->window());
        osd(QStringLiteral("Upscaler off"));
        return false;
    }
    if (!attach(w)) {
        osd(QStringLiteral("Upscaler: window not supported"));
        return false;
    }
    osd(QStringLiteral("Upscaler on: %1 (%2)").arg(m_targets.back()->settings().model, modeName(m_targets.back()->settings().mode)));
    return true;
}

bool NeuralUpscalerEffect::AttachPid(int pid)
{
    if (pid <= 1) {
        return false;
    }
    PendingAttach p;
    p.pid = pid;
    p.tag = processTag(pid);
    p.deadline = QDateTime::currentMSecsSinceEpoch() + 10 * 60 * 1000;
    m_pending.append(p);
    attachPending();
    return true;
}

void NeuralUpscalerEffect::SetDebug(bool enabled)
{
    applyExtra(QStringLiteral("Debug"), enabled ? QStringLiteral("true") : QStringLiteral("false"));
    saveDefaults();
}

QString NeuralUpscalerEffect::SetDebugLog(const QString &path)
{
    QString error;
    if (!kuplog::setFile(path, &error)) {
        return error;
    }
    m_extras.debugLogFile = path;
    saveDefaults();
    kuplog::info("log file: %s", path.isEmpty() ? "none (journal only)" : qPrintable(path));
    return QString();
}

// ---------------------------------------------------------------- options

static bool isBool(const QString &v)
{
    return v == QLatin1String("true") || v == QLatin1String("false") || v == QLatin1String("1") || v == QLatin1String("0");
}

static bool toBool(const QString &v)
{
    return v == QLatin1String("true") || v == QLatin1String("1");
}

static bool isExtraKey(const QString &k)
{
    static const QStringList keys{QStringLiteral("ScreenshotDir"), QStringLiteral("ScreenshotName"), QStringLiteral("ScreenshotFormat"),
                                  QStringLiteral("ScreenshotQuality"), QStringLiteral("ScreenshotOriginal"), QStringLiteral("ScreenshotClipboard"), QStringLiteral("Debug"),
                                  QStringLiteral("DebugLogFile"), QStringLiteral("CycleModels"), QStringLiteral("CycleModes"),
                                  QStringLiteral("Stats")};
    return keys.contains(k);
}

QString NeuralUpscalerEffect::Options()
{
    const auto b = [](bool v) {
        return v ? QStringLiteral("true") : QStringLiteral("false");
    };
    QJsonObject o;
    o[QStringLiteral("Model")] = m_defaults.model;
    o[QStringLiteral("PreviewModel")] = m_defaults.previewModel;
    o[QStringLiteral("Mode")] = modeName(m_defaults.mode);
    o[QStringLiteral("AutoFallback")] = modeName(m_defaults.autoFallback);
    o[QStringLiteral("Source")] = m_defaults.source;
    o[QStringLiteral("Filter")] = filterName(m_defaults.upscaler.filter);
    o[QStringLiteral("AntiRing")] = b(m_defaults.upscaler.antiRing);
    o[QStringLiteral("LinearLight")] = b(m_defaults.upscaler.linearLight);
    o[QStringLiteral("PerChannel")] = b(m_defaults.upscaler.perChannel);
    o[QStringLiteral("MaxStages")] = QString::number(m_defaults.upscaler.maxStages);
    o[QStringLiteral("WindowedScale")] = QString::number(m_defaults.windowedScale);
    o[QStringLiteral("FillScreen")] = b(m_defaults.fillScreen);
    o[QStringLiteral("SharpPixels")] = b(m_defaults.upscaler.sharpPixels);
    o[QStringLiteral("Crt")] = crtName(m_defaults.upscaler.crt);
    o[QStringLiteral("CrtCurvature")] = curveName(m_defaults.upscaler.crtCurve);
    o[QStringLiteral("CrtBrightness")] = QString::number(m_defaults.upscaler.crtBrightness);
    o[QStringLiteral("Deband")] = debandNames().value(m_defaults.upscaler.deband);
    o[QStringLiteral("Crop")] = m_defaults.crop;
    o[QStringLiteral("AdaptiveSync")] = b(m_defaults.adaptiveSync);
    o[QStringLiteral("Stats")] = b(m_extras.stats);
    o[QStringLiteral("RefineBudgetMs")] = QString::number(m_defaults.refineBudgetMs);
    o[QStringLiteral("SettleMs")] = QString::number(m_defaults.settleMs);
    o[QStringLiteral("MaxFps")] = QString::number(m_defaults.maxFps);
    o[QStringLiteral("ScreenshotDir")] = m_extras.screenshotDir;
    o[QStringLiteral("ScreenshotDefaultDir")] = kupshot::defaultDirectory(); // read-only
    o[QStringLiteral("ScreenshotName")] = m_extras.screenshotName;
    o[QStringLiteral("ScreenshotFormat")] = m_extras.screenshotFormat;
    o[QStringLiteral("ScreenshotFormats")] = kupshot::formats().join(QLatin1Char(',')); // read-only
    o[QStringLiteral("ScreenshotQuality")] = QString::number(m_extras.screenshotQuality);
    o[QStringLiteral("ScreenshotOriginal")] = b(m_extras.screenshotOriginal);
    o[QStringLiteral("ScreenshotClipboard")] = b(m_extras.screenshotClipboard);
    o[QStringLiteral("Debug")] = b(m_extras.debug);
    o[QStringLiteral("DebugLogFile")] = m_extras.debugLogFile;
    o[QStringLiteral("CycleModels")] = m_extras.cycleModels.isEmpty() ? QStringLiteral("all") : m_extras.cycleModels.join(QLatin1Char(','));
    o[QStringLiteral("CycleModes")] = m_extras.cycleModes.join(QLatin1Char(','));
    return QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact));
}

QString NeuralUpscalerEffect::checkOption(const QString &k, const QString &v) const
{
    const QString bad = QStringLiteral("bad value for %1: %2").arg(k, v);
    if (k == QLatin1String("ScreenshotFormat")) {
        return kupshot::formats().contains(v) ? QString() : bad;
    }
    if (k == QLatin1String("ScreenshotQuality")) {
        bool ok = false;
        const int q = v.toInt(&ok);
        return ok && q >= 1 && q <= 100 ? QString() : bad;
    }
    if (k == QLatin1String("ScreenshotOriginal") || k == QLatin1String("ScreenshotClipboard") || k == QLatin1String("Debug") || k == QLatin1String("Stats")) {
        return isBool(v) ? QString() : bad;
    }
    if (k == QLatin1String("CycleModes")) {
        const QStringList list = v.split(QLatin1Char(','), Qt::SkipEmptyParts);
        if (list.isEmpty()) {
            return QStringLiteral("at least one mode must be in the cycle");
        }
        for (const QString &m : list) {
            PresentMode mode;
            if (!parseMode(m.trimmed(), &mode)) {
                return bad;
            }
        }
        return QString();
    }
    if (isExtraKey(k)) {
        return QString(); // paths, the name template, model names (may come later)
    }
    if (k == QLatin1String("Model")) {
        return m_models.contains(v) ? QString() : QStringLiteral("no model named %1").arg(v);
    }
    if (k == QLatin1String("Profile")) {
        return v == QLatin1String("Default") || m_profiles.contains(v) ? QString() : QStringLiteral("no profile named %1").arg(v);
    }
    if (k == QLatin1String("PreviewModel")) {
        return v == QLatin1String("auto") || m_models.contains(v) ? QString() : QStringLiteral("no model named %1").arg(v);
    }
    static const QStringList windowKeys{QStringLiteral("Mode"),        QStringLiteral("AutoFallback"),  QStringLiteral("Source"),
                                        QStringLiteral("Filter"),      QStringLiteral("MaxStages"),     QStringLiteral("WindowedScale"),
                                        QStringLiteral("RefineBudgetMs"), QStringLiteral("SettleMs"), QStringLiteral("MaxFps"),
                                        QStringLiteral("Crt"), QStringLiteral("CrtCurvature"), QStringLiteral("CrtBrightness"),
                                        QStringLiteral("Deband"), QStringLiteral("Crop")};
    static const QStringList boolKeys{QStringLiteral("AntiRing"), QStringLiteral("LinearLight"), QStringLiteral("PerChannel"),
                                      QStringLiteral("FillScreen"), QStringLiteral("SharpPixels"), QStringLiteral("AdaptiveSync")};
    if (boolKeys.contains(k)) {
        return isBool(v) ? QString() : bad;
    }
    if (!windowKeys.contains(k)) {
        return QStringLiteral("unknown setting %1").arg(k);
    }
    TargetSettings probe = m_defaults;
    return applyOverrides(probe, {{k, v}}) ? QString() : bad;
}

void NeuralUpscalerEffect::applyExtra(const QString &k, const QString &v)
{
    if (k == QLatin1String("ScreenshotDir")) {
        m_extras.screenshotDir = v;
    } else if (k == QLatin1String("ScreenshotName")) {
        m_extras.screenshotName = v;
    } else if (k == QLatin1String("ScreenshotFormat")) {
        m_extras.screenshotFormat = v;
    } else if (k == QLatin1String("ScreenshotQuality")) {
        m_extras.screenshotQuality = v.toInt();
    } else if (k == QLatin1String("ScreenshotOriginal")) {
        m_extras.screenshotOriginal = toBool(v);
    } else if (k == QLatin1String("ScreenshotClipboard")) {
        m_extras.screenshotClipboard = toBool(v);
    } else if (k == QLatin1String("Debug")) {
        m_extras.debug = toBool(v);
        g_kupDebug = m_extras.debug;
        kuplog::info("debug logging %s", m_extras.debug ? "on" : "off");
        for (const auto &t : m_targets) {
            t->invalidate("debug");
        }
    } else if (k == QLatin1String("CycleModels")) {
        m_extras.cycleModels = parseCycleModels(v.split(QLatin1Char(','), Qt::SkipEmptyParts));
    } else if (k == QLatin1String("CycleModes")) {
        m_extras.cycleModes.clear();
        const QStringList list = v.split(QLatin1Char(','), Qt::SkipEmptyParts);
        for (const QString &m : list) {
            PresentMode mode;
            parseMode(m.trimmed(), &mode);
            m_extras.cycleModes << modeName(mode);
        }
    } else if (k == QLatin1String("Stats")) {
        setStatsShown(toBool(v));
    } else if (k == QLatin1String("DebugLogFile")) {
        m_extras.debugLogFile = v;
        kuplog::setFile(v);
    }
}

QString NeuralUpscalerEffect::SetOption(const QString &key, const QString &value)
{
    QJsonObject o;
    o[key] = value;
    return SetOptions(QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact)));
}

QString NeuralUpscalerEffect::SetOptions(const QString &json)
{
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8(), &parseError);
    if (!doc.isObject()) {
        return QStringLiteral("not a JSON object: %1").arg(parseError.errorString());
    }
    const QJsonObject o = doc.object();
    m_models.rescan();
    QHash<QString, QString> windowValues;
    for (auto it = o.constBegin(); it != o.constEnd(); ++it) {
        const QString value = it.value().isString() ? it.value().toString() : it.value().toVariant().toString();
        const QString error = checkOption(it.key(), value);
        if (!error.isEmpty()) {
            return error;
        }
        if (!isExtraKey(it.key())) {
            windowValues.insert(it.key(), value);
        }
    }
    for (auto it = o.constBegin(); it != o.constEnd(); ++it) {
        if (isExtraKey(it.key())) {
            applyExtra(it.key(), it.value().isString() ? it.value().toString() : it.value().toVariant().toString());
        }
    }
    if (!windowValues.isEmpty()) {
        applyToTargets([&](TargetSettings &s) {
            applyOverrides(s, windowValues);
        });
        QStringList changed;
        for (auto it = windowValues.cbegin(); it != windowValues.cend(); ++it) {
            changed << it.key() + QLatin1Char('=') + it.value();
        }
        kuplog::info("settings changed: %s", qPrintable(changed.join(QStringLiteral(", "))));
    } else {
        saveDefaults();
    }
    return QString();
}

// ---------------------------------------------------------------- shortcuts

QString NeuralUpscalerEffect::Shortcuts()
{
    QJsonArray out;
    for (auto it = m_shortcuts.cbegin(); it != m_shortcuts.cend(); ++it) {
        QJsonArray keys;
        const QList<QKeySequence> current = KGlobalAccel::self()->shortcut(it->action);
        for (const QKeySequence &k : current) {
            if (!k.isEmpty()) {
                keys.append(k.toString(QKeySequence::PortableText));
            }
        }
        QJsonObject o;
        o[QStringLiteral("id")] = it.key();
        o[QStringLiteral("text")] = it->text;
        o[QStringLiteral("keys")] = keys;
        o[QStringLiteral("defaults")] = QJsonArray{it->defaultKeys.toString(QKeySequence::PortableText)};
        out.append(o);
    }
    return QString::fromUtf8(QJsonDocument(out).toJson(QJsonDocument::Compact));
}

bool NeuralUpscalerEffect::SetShortcut(const QString &id, const QString &keys)
{
    const auto it = m_shortcuts.constFind(id);
    if (it == m_shortcuts.constEnd()) {
        return false;
    }
    QList<QKeySequence> list;
    const QStringList parts = keys.split(QStringLiteral("; "), Qt::SkipEmptyParts);
    for (const QString &p : parts) {
        const QKeySequence k = QKeySequence::fromString(p.trimmed(), QKeySequence::PortableText);
        if (k.isEmpty()) {
            return false;
        }
        list << k;
    }
    KGlobalAccel::self()->setShortcut(it->action, list, KGlobalAccel::NoAutoloading);
    kuplog::info("shortcut %s: %s", qPrintable(id), keys.isEmpty() ? "none" : qPrintable(keys));
    return true;
}

// ---------------------------------------------------------------- screenshots

Target *NeuralUpscalerEffect::targetById(const QString &id) const
{
    for (const auto &t : m_targets) {
        if (t->windowId() == id) {
            return t.get();
        }
    }
    return nullptr;
}

bool NeuralUpscalerEffect::canUpscale(EffectWindow *w) const
{
    if (!w || w->isDeleted() || !w->window() || !w->window()->surface() || w->internalWindow()) {
        return false;
    }
    if (!w->isNormalWindow() && !w->isDialog()) {
        return false;
    }
    // our own windows: the settings and the frames around games
    if (w->windowClass().contains(QLatin1String("kwin-neural-upscaler"))) {
        return false;
    }
    for (const auto &t : m_targets) {
        if (t->isFrame(w)) {
            return false;
        }
    }
    return true;
}

QString NeuralUpscalerEffect::Windows()
{
    QJsonArray out;
    const QList<EffectWindow *> stack = effects->stackingOrder();
    for (auto it = stack.crbegin(); it != stack.crend(); ++it) {
        EffectWindow *w = *it;
        Target *t = targetFor(w);
        if (t && t->window() != w) {
            continue; // a dialog or popup drawn into an upscaled game's image
        }
        if (!t && !canUpscale(w)) {
            continue;
        }
        QJsonObject o;
        o[QStringLiteral("id")] = w->internalId().toString(QUuid::WithoutBraces);
        o[QStringLiteral("caption")] = w->caption();
        o[QStringLiteral("class")] = w->windowClass();
        o[QStringLiteral("desktopFile")] = w->window()->desktopFileName();
        o[QStringLiteral("pid")] = int(w->pid());
        o[QStringLiteral("active")] = w == effects->activeWindow();
        o[QStringLiteral("minimized")] = w->isMinimized();
        o[QStringLiteral("upscaled")] = t != nullptr;
        if (t) {
            o[QStringLiteral("status")] = t->status();
        }
        // the saved settings it gets (the last matching group)
        const QList<const Rule *> rules = matchRules(w);
        if (!rules.isEmpty()) {
            o[QStringLiteral("saved")] = rules.last()->name;
            o[QStringLiteral("savedName")] = rules.last()->label;
        }
        if (!t) {
            // what upscaling it would use
            QString profile;
            const TargetSettings would = resolve(w, {}, &profile, nullptr);
            o[QStringLiteral("profile")] = profile.isEmpty() ? QStringLiteral("Default") : profile;
            o[QStringLiteral("mode")] = modeName(would.mode);
        }
        out.append(o);
    }
    return QString::fromUtf8(QJsonDocument(out).toJson(QJsonDocument::Compact));
}

QByteArray NeuralUpscalerEffect::WindowIcon(const QString &window, int size)
{
    const QList<EffectWindow *> stack = effects->stackingOrder();
    for (EffectWindow *w : stack) {
        if (w->internalId().toString(QUuid::WithoutBraces) != window) {
            continue;
        }
        const QPixmap pixmap = w->icon().pixmap(std::clamp(size, 16, 256));
        if (pixmap.isNull()) {
            return QByteArray();
        }
        QByteArray png;
        QBuffer buffer(&png);
        buffer.open(QIODevice::WriteOnly);
        pixmap.toImage().save(&buffer, "PNG");
        return png;
    }
    return QByteArray();
}

bool NeuralUpscalerEffect::Attach(const QString &window, const QString &options)
{
    QHash<QString, QString> overrides;
    const QStringList pairs = options.split(QLatin1Char(';'), Qt::SkipEmptyParts);
    for (const QString &pair : pairs) {
        const int eq = pair.indexOf(QLatin1Char('='));
        if (eq <= 0 || !checkOption(pair.left(eq).trimmed(), pair.mid(eq + 1).trimmed()).isEmpty()) {
            return false;
        }
        overrides.insert(pair.left(eq).trimmed(), pair.mid(eq + 1).trimmed());
    }
    const QList<EffectWindow *> stack = effects->stackingOrder();
    for (EffectWindow *w : stack) {
        if (w->internalId().toString(QUuid::WithoutBraces) != window) {
            continue;
        }
        if (targetFor(w)) {
            return true;
        }
        if (!canUpscale(w) || !attach(w, overrides)) {
            return false;
        }
        osd(QStringLiteral("Upscaler on: %1 (%2)").arg(m_targets.back()->settings().model, modeName(m_targets.back()->settings().mode)));
        return true;
    }
    return false;
}

bool NeuralUpscalerEffect::Detach(const QString &window)
{
    Target *t = targetById(window);
    if (!t) {
        return false;
    }
    detach(t->window());
    return true;
}

QString NeuralUpscalerEffect::Screenshot(const QString &window)
{
    Target *t = window.isEmpty() ? activeTarget() : targetById(window);
    if (!t) {
        return QStringLiteral("error: no upscaled window");
    }
    QImage upscaled, original;
    QString error;
    if (!t->grabImages(&upscaled, m_extras.screenshotOriginal ? &original : nullptr, &error)) {
        return QStringLiteral("error: ") + error;
    }
    kupshot::Info info;
    info.title = t->caption();
    info.windowClass = t->windowClass();
    info.model = t->currentSettings().model;
    info.mode = modeName(t->mode());
    info.image = upscaled.size();
    info.game = t->inputSize();
    info.time = QDateTime::currentDateTime();
    const QString path = kupshot::newPath(m_extras.screenshotDir, m_extras.screenshotName, m_extras.screenshotFormat, info);
    // Reserve the name now, so a second screenshot taken before this one is
    // written gets another.
    if (!QDir().mkpath(QFileInfo(path).absolutePath()) || !QFile(path).open(QIODevice::WriteOnly)) {
        return QStringLiteral("error: cannot write to %1").arg(QFileInfo(path).absolutePath());
    }
    const QString format = m_extras.screenshotFormat;
    const int quality = m_extras.screenshotQuality;
    const bool copy = m_extras.screenshotClipboard;
    QPointer<NeuralUpscalerEffect> self(this);
    // Encoding a 4K PNG takes a while: not on KWin's thread.
    QThreadPool::globalInstance()->start([self, path, format, quality, copy, upscaled = std::move(upscaled), original = std::move(original)]() {
        QString err;
        bool ok = kupshot::save(upscaled, path, format, quality, &err);
        if (!ok) {
            QFile::remove(path);
        } else if (!original.isNull()) {
            ok = kupshot::save(original, kupshot::originalPath(path), format, quality, &err);
        }
        // Always PNG: what every program can paste.
        QByteArray png;
        if (ok && copy) {
            QFile file(path);
            if (format == QLatin1String("png") && file.open(QIODevice::ReadOnly)) {
                png = file.readAll();
            } else {
                QBuffer buffer(&png);
                buffer.open(QIODevice::WriteOnly);
                upscaled.save(&buffer, "PNG");
            }
        }
        QMetaObject::invokeMethod(
            qApp,
            [self, path, ok, err, png]() {
                if (!self) {
                    return;
                }
                if (!png.isEmpty()) {
                    auto *data = new QMimeData;
                    data->setData(QStringLiteral("image/png"), png);
                    QGuiApplication::clipboard()->setMimeData(data);
                    self->notifySaved(QStringLiteral("Screenshot saved and copied"), path);
                }
                if (ok) {
                    kuplog::info("screenshot saved: %s", qPrintable(path));
                    self->osd((png.isEmpty() ? QStringLiteral("Screenshot saved: %1") : QStringLiteral("Screenshot saved and copied: %1")).arg(QFileInfo(path).fileName()));
                } else {
                    kuplog::warning("screenshot %s: %s", qPrintable(path), qPrintable(err));
                    self->osd(QStringLiteral("Screenshot failed: %1").arg(err));
                }
            },
            Qt::QueuedConnection);
    });
    return path;
}

bool NeuralUpscalerEffect::AttachTag(const QString &tag, const QString &options)
{
    if (tag.isEmpty()) {
        return false;
    }
    PendingAttach p;
    p.tag = tag;
    p.deadline = QDateTime::currentMSecsSinceEpoch() + 10 * 60 * 1000;
    const QStringList pairs = options.split(QLatin1Char(';'), Qt::SkipEmptyParts);
    for (const QString &pair : pairs) {
        const int eq = pair.indexOf(QLatin1Char('='));
        if (eq <= 0) {
            return false;
        }
        p.overrides.insert(pair.left(eq).trimmed(), pair.mid(eq + 1).trimmed());
    }
    m_pending.append(p);
    attachPending();
    return true;
}

void NeuralUpscalerEffect::DetachAll()
{
    m_pending.clear();
    while (!m_targets.empty()) {
        detach(m_targets.back()->window());
    }
}

void NeuralUpscalerEffect::applyToTargets(const std::function<void(TargetSettings &)> &change)
{
    // the defaults (General); each window then gets them through its
    // profile, saved settings and session changes
    change(m_defaults);
    saveDefaults();
    refreshTargets();
}

// ---------------------------------------------------------------- adaptive sync

// Our rules are groups named kwin-neural-upscaler-vrr-<class> in kwinrulesrc,
// listed at the end of [General] Order, matching the game's window class
// exactly and forcing "Adaptive sync" on. After a change KWin's rule book is
// reloaded and every window's rules evaluated again, as KWin itself does when
// its settings change (Workspace::slotReconfigure()).
void NeuralUpscalerEffect::syncVrrRules(bool reload)
{
    static const QString prefix = QStringLiteral("kwin-neural-upscaler-vrr-");
    QStringList wanted;
    for (const auto &t : m_targets) {
        Window *w = t->window()->window();
        if (t->settings().adaptiveSync && w && !w->resourceClass().isEmpty()) {
            const QString group = prefix + w->resourceClass();
            if (!wanted.contains(group)) {
                wanted << group;
            }
        }
    }
    KSharedConfig::Ptr config = KSharedConfig::openConfig(QStringLiteral("kwinrulesrc"), KConfig::NoGlobals);
    config->reparseConfiguration();
    KConfigGroup general(config, QStringLiteral("General"));
    QStringList order = general.readEntry("Order", QStringList());
    QStringList ours;
    for (const QString &g : config->groupList()) {
        if (g.startsWith(prefix)) {
            ours << g;
        }
    }
    ours.sort();
    QStringList sortedWanted = wanted;
    sortedWanted.sort();
    bool listed = true;
    for (const QString &g : std::as_const(wanted)) {
        listed &= order.contains(g);
    }
    if (ours == sortedWanted && listed) {
        return;
    }
    for (const QString &g : std::as_const(ours)) {
        if (!wanted.contains(g)) {
            config->deleteGroup(g);
            order.removeAll(g);
        }
    }
    for (const QString &g : std::as_const(wanted)) {
        const QString windowClass = g.mid(prefix.size());
        KConfigGroup rule(config, g);
        rule.writeEntry("Description", QStringLiteral("KWin Neural Upscaler: adaptive sync for %1 while it is upscaled").arg(windowClass));
        rule.writeEntry("wmclass", windowClass);
        rule.writeEntry("wmclassmatch", int(Rules::ExactMatch));
        rule.writeEntry("adaptivesync", true);
        rule.writeEntry("adaptivesyncrule", int(Rules::Force));
        if (!order.contains(g)) {
            order << g;
        }
    }
    general.writeEntry("Order", order);
    config->syncNow();
    kuplog::info("adaptive sync rules: %s", wanted.isEmpty() ? "none" : qPrintable(wanted.join(QStringLiteral(", "))));

    Workspace *ws = workspace();
    if (reload && ws) {
        ws->rulebook()->load();
        for (Window *w : ws->windows()) {
            if (w->supportsWindowRules()) {
                w->evaluateWindowRules();
                ws->rulebook()->discardUsed(w, false);
            }
        }
    }
}

bool NeuralUpscalerEffect::SetModel(const QString &name)
{
    m_models.rescan();
    if (!m_models.contains(name)) {
        return false;
    }
    return changeActive(QStringLiteral("Model"), name);
}

bool NeuralUpscalerEffect::SetPreviewModel(const QString &name)
{
    if (name != QLatin1String("auto") && !m_models.contains(name)) {
        return false;
    }
    applyToTargets([&](TargetSettings &s) {
        s.previewModel = name;
    });
    return true;
}

bool NeuralUpscalerEffect::SetMode(const QString &mode)
{
    PresentMode m;
    if (!parseMode(mode, &m)) {
        return false;
    }
    return changeActive(QStringLiteral("Mode"), modeName(m));
}

bool NeuralUpscalerEffect::changeActive(const QString &key, const QString &value)
{
    Target *t = activeTarget();
    if (!t) {
        QHash<QString, QString> h{{key, value}};
        applyToTargets([&](TargetSettings &s) {
            applyOverrides(s, h);
        });
        return true;
    }
    QHash<QString, QString> session = t->session();
    session.insert(key, value);
    t->setSession(session);
    refreshTarget(t);
    syncVrrRules();
    Q_EMIT OptionsChanged(); // the settings window shows the window's state
    return true;
}

bool NeuralUpscalerEffect::SetFilter(const QString &filter)
{
    kup::Filter f;
    if (!parseFilter(filter, &f)) {
        return false;
    }
    applyToTargets([&](TargetSettings &s) {
        s.upscaler.filter = f;
    });
    return true;
}

bool NeuralUpscalerEffect::SetSource(const QString &source)
{
    TargetSettings probe;
    applyOverrides(probe, {{QStringLiteral("Source"), source}});
    if (probe.source != source) {
        return false;
    }
    applyToTargets([&](TargetSettings &s) {
        s.source = source;
    });
    return true;
}

void NeuralUpscalerEffect::SetPerChannel(bool enabled)
{
    applyToTargets([&](TargetSettings &s) {
        s.upscaler.perChannel = enabled;
    });
}

void NeuralUpscalerEffect::SetAntiRing(bool enabled)
{
    applyToTargets([&](TargetSettings &s) {
        s.upscaler.antiRing = enabled;
    });
}

void NeuralUpscalerEffect::SetLinearLight(bool enabled)
{
    applyToTargets([&](TargetSettings &s) {
        s.upscaler.linearLight = enabled;
    });
}

void NeuralUpscalerEffect::SetWindowedScale(double scale)
{
    applyToTargets([&](TargetSettings &s) {
        s.windowedScale = scale;
    });
}

QString NeuralUpscalerEffect::CycleModel()
{
    m_models.rescan();
    // in the order chosen in the settings (best first); all models: by name
    QStringList names;
    const QStringList order = m_extras.cycleModels.isEmpty() ? m_models.names() : m_extras.cycleModels;
    for (const QString &n : order) {
        if (m_models.contains(n) && !names.contains(n)) {
            names << n;
        }
    }
    if (names.isEmpty()) { // none of the chosen models is installed
        names = m_models.names();
    }
    Target *t = activeTarget();
    const QString current = t ? t->settings().model : m_defaults.model;
    const QString next = names[(names.indexOf(current) + 1) % names.size()]; // not in the list: the first
    SetModel(next);
    return next;
}

QString NeuralUpscalerEffect::CycleMode()
{
    QList<PresentMode> order;
    for (PresentMode m : {PresentMode::Auto, PresentMode::Surface, PresentMode::Fullscreen, PresentMode::Windowed, PresentMode::Framed}) {
        if (m_extras.cycleModes.isEmpty() || m_extras.cycleModes.contains(modeName(m))) {
            order << m;
        }
    }
    Target *t = activeTarget();
    const PresentMode current = t ? t->settings().mode : m_defaults.mode;
    const PresentMode next = order[(order.indexOf(current) + 1) % order.size()]; // not in the list: the first
    changeActive(QStringLiteral("Mode"), modeName(next));
    return modeName(next);
}

QStringList NeuralUpscalerEffect::ListModels()
{
    m_models.rescan();
    return m_models.names();
}

// The file this code was loaded from: each build is installed under its own
// path, so it tells whether a newer one is installed (kupscale restart).
static QString loadedFrom()
{
    static const char here = 0;
    Dl_info info;
    return dladdr(&here, &info) && info.dli_fname ? QFile::decodeName(info.dli_fname) : QString();
}

void NeuralUpscalerEffect::updateUsageTimer()
{
    const bool wanted = measuringUsage() && !m_targets.empty();
    if (wanted == m_usageTimer.isActive()) {
        return;
    }
    m_usage.restart();
    m_usagePeriod.invalidate();
    for (const auto &t : m_targets) {
        t->restartUsage();
    }
    if (wanted) {
        m_usageTimer.start();
        sampleUsage();
    } else {
        m_usageTimer.stop();
    }
}

void NeuralUpscalerEffect::sampleUsage()
{
    const EglContext *context = effects->openglContext();
    m_usage.sample(context && context->displayObject() ? context->displayObject()->renderNode() : QString());
    if (m_usagePeriod.isValid()) {
        const double seconds = m_usagePeriod.nsecsElapsed() / 1e9;
        for (const auto &t : m_targets) {
            t->endUsagePeriod(seconds);
        }
    }
    m_usagePeriod.start();
}

static QString memoryText(qint64 bytes)
{
    const double mib = bytes / 1048576.0;
    return mib >= 1024 ? QStringLiteral("%1 GiB").arg(mib / 1024, 0, 'f', 1) : QStringLiteral("%1 MiB").arg(qRound(mib));
}

QStringList NeuralUpscalerEffect::usageLines(const Target *target) const
{
    QStringList gpu, vram{QStringLiteral("upscaler ") + memoryText(target->vramBytes())}, lines;
    if (target->gpuPercent() >= 0) {
        gpu << QStringLiteral("upscaler %1%").arg(qRound(target->gpuPercent()));
    }
    if (m_usage.gpuPercent() >= 0) {
        gpu << QStringLiteral("KWin %1%").arg(qRound(m_usage.gpuPercent()));
    }
    if (m_usage.vramBytes() >= 0) {
        vram << QStringLiteral("KWin ") + memoryText(m_usage.vramBytes());
    }
    if (!gpu.isEmpty()) {
        lines << QStringLiteral("GPU  ") + gpu.join(QStringLiteral(" · "));
    }
    lines << QStringLiteral("VRAM ") + vram.join(QStringLiteral(" · "));
    if (m_usage.ramBytes() >= 0) {
        lines << QStringLiteral("RAM  KWin ") + memoryText(m_usage.ramBytes());
    }
    return lines;
}

void NeuralUpscalerEffect::MeasureUsage()
{
    m_measureTimer.start();
    updateUsageTimer();
}

QString NeuralUpscalerEffect::Status()
{
    QJsonObject root;
    root[QStringLiteral("plugin")] = loadedFrom();
    QJsonObject defaults;
    defaults[QStringLiteral("model")] = m_defaults.model;
    defaults[QStringLiteral("previewModel")] = m_defaults.previewModel;
    defaults[QStringLiteral("mode")] = modeName(m_defaults.mode);
    defaults[QStringLiteral("filter")] = filterName(m_defaults.upscaler.filter);
    defaults[QStringLiteral("source")] = m_defaults.source;
    defaults[QStringLiteral("perChannel")] = m_defaults.upscaler.perChannel;
    defaults[QStringLiteral("antiRing")] = m_defaults.upscaler.antiRing;
    defaults[QStringLiteral("linearLight")] = m_defaults.upscaler.linearLight;
    defaults[QStringLiteral("windowedScale")] = m_defaults.windowedScale;
    defaults[QStringLiteral("maxFps")] = m_defaults.maxFps;
    defaults[QStringLiteral("crt")] = crtName(m_defaults.upscaler.crt);
    root[QStringLiteral("defaults")] = defaults;
    QJsonArray targets;
    for (const auto &t : m_targets) {
        targets.append(t->status());
    }
    root[QStringLiteral("targets")] = targets;
    if (!m_targets.empty()) {
        // all windows together, and KWin as a whole (which includes them); -1 = unknown
        double gpu = -1;
        qint64 vram = 0;
        bool ready = true;
        QHash<const void *, qint64> nets;
        for (const auto &t : m_targets) {
            vram += t->vramBytes(&nets);
            if (t->gpuPercent() >= 0) {
                gpu = std::max(gpu, 0.0) + t->gpuPercent();
            } else if (t->gpuTimersWork()) {
                ready = false;
            }
        }
        for (const qint64 bytes : std::as_const(nets)) {
            vram += bytes;
        }
        const auto mib = [](qint64 bytes) {
            return bytes < 0 ? -1.0 : std::round(bytes / 1048576.0);
        };
        QJsonObject usage;
        usage[QStringLiteral("ready")] = ready && m_usageTimer.isActive();
        usage[QStringLiteral("upscalerGpuPercent")] = std::round(std::min(gpu, 100.0) * 10) / 10;
        usage[QStringLiteral("upscalerVramMiB")] = mib(vram);
        usage[QStringLiteral("kwinGpuPercent")] = std::round(m_usage.gpuPercent() * 10) / 10;
        usage[QStringLiteral("kwinVramMiB")] = mib(m_usage.vramBytes());
        usage[QStringLiteral("kwinRamMiB")] = mib(m_usage.ramBytes());
        root[QStringLiteral("usage")] = usage;
    }
    QJsonArray pending;
    for (const PendingAttach &p : std::as_const(m_pending)) {
        QJsonObject o;
        if (p.pid > 0) {
            o[QStringLiteral("pid")] = int(p.pid);
        }
        if (!p.tag.isEmpty()) {
            o[QStringLiteral("tag")] = p.tag;
        }
        pending.append(o);
    }
    root[QStringLiteral("pending")] = pending;
    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented));
}

QString NeuralUpscalerEffect::DumpFrame(const QString &path)
{
    Target *t = activeTarget();
    if (!t) {
        return QStringLiteral("no target");
    }
    QString error;
    if (!t->dumpFrame(path, &error)) {
        return error;
    }
    return QString();
}

// ---------------------------------------------------------------- profiles and saved windows

static bool jsonValues(const QString &json, QHash<QString, QString> *out, QString *error)
{
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8(), &parseError);
    if (!doc.isObject()) {
        *error = QStringLiteral("not a JSON object: %1").arg(parseError.errorString());
        return false;
    }
    const QJsonObject o = doc.object();
    for (auto it = o.constBegin(); it != o.constEnd(); ++it) {
        out->insert(it.key(), it.value().isString() ? it.value().toString() : it.value().toVariant().toString());
    }
    return true;
}

static bool validProfileName(const QString &name)
{
    return !name.trimmed().isEmpty() && name == name.trimmed() && name != QLatin1String("Default") && !name.contains(QLatin1Char('['))
        && !name.contains(QLatin1Char(']')) && !name.contains(QLatin1Char('\n'));
}

QString NeuralUpscalerEffect::Profiles()
{
    QJsonObject out;
    QJsonObject def;
    const QJsonObject options = QJsonDocument::fromJson(Options().toUtf8()).object();
    for (const QString &k : lookKeys()) {
        def[k] = options.value(k);
    }
    out[QStringLiteral("Default")] = def;
    for (auto it = m_profiles.cbegin(); it != m_profiles.cend(); ++it) {
        QJsonObject p = def; // unset keys: as in Default
        for (auto v = it.value().cbegin(); v != it.value().cend(); ++v) {
            p[v.key()] = v.value();
        }
        out[it.key()] = p;
    }
    return QString::fromUtf8(QJsonDocument(out).toJson(QJsonDocument::Compact));
}

QString NeuralUpscalerEffect::SaveProfile(const QString &name, const QString &json)
{
    QHash<QString, QString> values;
    QString error;
    if (!jsonValues(json, &values, &error)) {
        return error;
    }
    m_models.rescan();
    for (auto it = values.cbegin(); it != values.cend(); ++it) {
        if (!lookKeys().contains(it.key())) {
            return QStringLiteral("%1 is not part of a profile").arg(it.key());
        }
        error = checkOption(it.key(), it.value());
        if (!error.isEmpty()) {
            return error;
        }
    }
    if (name == QLatin1String("Default")) {
        QJsonObject o;
        for (auto it = values.cbegin(); it != values.cend(); ++it) {
            o[it.key()] = it.value();
        }
        return SetOptions(QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact)));
    }
    if (!validProfileName(name)) {
        return QStringLiteral("not a usable profile name: %1").arg(name);
    }
    KSharedConfig::Ptr config = KSharedConfig::openConfig(s_configName);
    config->deleteGroup(QStringLiteral("Profile-") + name);
    KConfigGroup g = config->group(QStringLiteral("Profile-") + name);
    for (auto it = values.cbegin(); it != values.cend(); ++it) {
        g.writeEntry(it.key(), it.value());
    }
    config->sync();
    m_profiles.insert(name, values);
    refreshTargets();
    kuplog::info("profile saved: %s", qPrintable(name));
    Q_EMIT OptionsChanged();
    return QString();
}

QString NeuralUpscalerEffect::RenameProfile(const QString &from, const QString &to)
{
    if (!m_profiles.contains(from)) {
        return QStringLiteral("no profile named %1").arg(from);
    }
    if (!validProfileName(to) || m_profiles.contains(to)) {
        return QStringLiteral("not a usable profile name: %1").arg(to);
    }
    KSharedConfig::Ptr config = KSharedConfig::openConfig(s_configName);
    KConfigGroup old = config->group(QStringLiteral("Profile-") + from);
    KConfigGroup g = config->group(QStringLiteral("Profile-") + to);
    old.copyTo(&g);
    config->deleteGroup(QStringLiteral("Profile-") + from);
    // saved windows follow; rules written by hand too
    const QStringList groups = config->groupList();
    for (const QString &name : groups) {
        KConfigGroup rg = config->group(name);
        if ((name.startsWith(QLatin1String("Saved-")) || name.startsWith(QLatin1String("Rule"))) && rg.readEntry("Profile", QString()) == from) {
            rg.writeEntry("Profile", to);
        }
    }
    config->sync();
    for (const auto &t : m_targets) {
        if (t->session().value(QStringLiteral("Profile")) == from) {
            QHash<QString, QString> s = t->session();
            s.insert(QStringLiteral("Profile"), to);
            t->setSession(s);
        }
    }
    loadConfig();
    refreshTargets();
    Q_EMIT OptionsChanged();
    return QString();
}

QString NeuralUpscalerEffect::DeleteProfile(const QString &name)
{
    if (!m_profiles.contains(name)) {
        return QStringLiteral("no profile named %1").arg(name);
    }
    KSharedConfig::Ptr config = KSharedConfig::openConfig(s_configName);
    config->deleteGroup(QStringLiteral("Profile-") + name);
    config->sync();
    m_profiles.remove(name); // windows using it fall back to Default
    refreshTargets();
    Q_EMIT OptionsChanged();
    return QString();
}

Target *NeuralUpscalerEffect::targetOrActive(const QString &window) const
{
    return window.isEmpty() ? (m_targets.empty() ? nullptr : activeTarget()) : targetById(window);
}

QString NeuralUpscalerEffect::SetWindowOptions(const QString &window, const QString &json)
{
    Target *t = targetOrActive(window);
    if (!t) {
        return window.isEmpty() ? QStringLiteral("nothing is upscaled") : QStringLiteral("no such upscaled window");
    }
    QHash<QString, QString> values;
    QString error;
    if (!jsonValues(json, &values, &error)) {
        return error;
    }
    m_models.rescan();
    for (auto it = values.cbegin(); it != values.cend(); ++it) {
        if (isExtraKey(it.key())) {
            return QStringLiteral("%1 is not a window setting").arg(it.key());
        }
        error = it.value().isEmpty() ? QString() : checkOption(it.key(), it.value());
        if (!error.isEmpty()) {
            return error;
        }
    }
    QHash<QString, QString> session = t->session();
    if (values.contains(QStringLiteral("Profile"))) {
        // another profile: its look, not the changes made to the last one
        for (const QString &k : lookKeys()) {
            session.remove(k);
        }
    }
    for (auto it = values.cbegin(); it != values.cend(); ++it) {
        if (it.value().isEmpty()) {
            session.remove(it.key());
        } else {
            session.insert(it.key(), it.value());
        }
    }
    t->setSession(session);
    refreshTarget(t);
    syncVrrRules();
    Q_EMIT OptionsChanged();
    return QString();
}

bool NeuralUpscalerEffect::ResetWindow(const QString &window)
{
    Target *t = targetOrActive(window);
    if (!t) {
        return false;
    }
    t->setSession({});
    refreshTarget(t);
    syncVrrRules();
    Q_EMIT OptionsChanged();
    return true;
}

QString NeuralUpscalerEffect::SaveWindowToProfile(const QString &window)
{
    Target *t = targetOrActive(window);
    if (!t) {
        return QStringLiteral("no such upscaled window");
    }
    QHash<QString, QString> look;
    QHash<QString, QString> session = t->session();
    for (const QString &k : lookKeys()) {
        if (session.contains(k)) {
            look.insert(k, session.take(k));
        }
    }
    if (look.isEmpty()) {
        return QString();
    }
    const QString profile = t->profile();
    QString error;
    if (profile.isEmpty()) {
        QJsonObject o;
        for (auto it = look.cbegin(); it != look.cend(); ++it) {
            o[it.key()] = it.value();
        }
        t->setSession(session);
        error = SetOptions(QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact)));
    } else {
        QHash<QString, QString> values = m_profiles.value(profile);
        for (auto it = look.cbegin(); it != look.cend(); ++it) {
            values.insert(it.key(), it.value());
        }
        QJsonObject o;
        for (auto it = values.cbegin(); it != values.cend(); ++it) {
            o[it.key()] = it.value();
        }
        t->setSession(session);
        error = SaveProfile(profile, QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact)));
    }
    refreshTarget(t);
    return error;
}

QString NeuralUpscalerEffect::CycleProfile()
{
    Target *t = m_targets.empty() ? nullptr : activeTarget();
    if (!t) {
        return QString();
    }
    QStringList names{QStringLiteral("Default")};
    names += m_profiles.keys();
    const QString current = t->profile().isEmpty() ? QStringLiteral("Default") : t->profile();
    const QString next = names[(names.indexOf(current) + 1) % names.size()];
    QJsonObject o;
    o[QStringLiteral("Profile")] = next;
    SetWindowOptions(t->windowId(), QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact)));
    return next;
}

static const QStringList &savedKeys()
{
    // JSON key -> config key
    static const QStringList keys{QStringLiteral("Name"),    QStringLiteral("Class"), QStringLiteral("Caption"),
                                  QStringLiteral("Executable"), QStringLiteral("AutoEnable"), QStringLiteral("Profile"),
                                  QStringLiteral("Mode"),    QStringLiteral("Crop"),  QStringLiteral("Source"),
                                  QStringLiteral("AutoFallback"), QStringLiteral("WindowedScale"), QStringLiteral("FillScreen")};
    return keys;
}

static QString lowerFirst(QString s)
{
    s[0] = s[0].toLower();
    return s;
}

QString NeuralUpscalerEffect::SavedWindows()
{
    KSharedConfig::Ptr config = KSharedConfig::openConfig(s_configName);
    // which saved entries an open window matches
    QSet<QString> running;
    const QList<EffectWindow *> stack = effects->stackingOrder();
    for (EffectWindow *w : stack) {
        if (!canUpscale(w) && !targetFor(w)) {
            continue;
        }
        const QList<const Rule *> rules = matchRules(w);
        for (const Rule *r : rules) {
            running.insert(r->name);
        }
    }
    QJsonArray out;
    for (const Rule &rule : std::as_const(m_rules)) {
        const KConfigGroup g = config->group(rule.name);
        QJsonObject o;
        o[QStringLiteral("group")] = rule.name;
        o[QStringLiteral("locked")] = !rule.saved;
        o[QStringLiteral("running")] = running.contains(rule.name);
        for (const QString &k : savedKeys()) {
            o[lowerFirst(k)] = g.readEntry(k, QString());
        }
        o[QStringLiteral("name")] = rule.label;
        o[QStringLiteral("autoEnable")] = rule.autoEnable;
        if (!rule.saved) {
            QJsonObject other;
            for (auto it = rule.overrides.cbegin(); it != rule.overrides.cend(); ++it) {
                other[it.key()] = it.value();
            }
            o[QStringLiteral("other")] = other;
        }
        out.append(o);
    }
    return QString::fromUtf8(QJsonDocument(out).toJson(QJsonDocument::Compact));
}

QString NeuralUpscalerEffect::SaveWindow(const QString &group, const QString &json)
{
    QHash<QString, QString> values;
    QString error;
    if (!jsonValues(json, &values, &error)) {
        return QStringLiteral("error: ") + error;
    }
    QHash<QString, QString> entries;
    for (auto it = values.cbegin(); it != values.cend(); ++it) {
        QString key = it.key();
        key[0] = key[0].toUpper();
        if (!savedKeys().contains(key)) {
            return QStringLiteral("error: unknown key %1").arg(it.key());
        }
        const QString &v = it.value();
        if (v.isEmpty()) {
            continue;
        }
        if (key == QLatin1String("Class") || key == QLatin1String("Caption") || key == QLatin1String("Executable")) {
            if (!QRegularExpression(v).isValid()) {
                return QStringLiteral("error: not a valid pattern: %1").arg(v);
            }
        } else if (key == QLatin1String("Profile")) {
            if (v != QLatin1String("Default") && !m_profiles.contains(v)) {
                return QStringLiteral("error: no profile named %1").arg(v);
            }
        } else if (key == QLatin1String("Mode") || key == QLatin1String("Crop") || key == QLatin1String("Source")
                   || key == QLatin1String("AutoFallback") || key == QLatin1String("WindowedScale") || key == QLatin1String("FillScreen")) {
            error = checkOption(key, v);
            if (!error.isEmpty()) {
                return QStringLiteral("error: ") + error;
            }
        }
        entries.insert(key, v);
    }
    if (entries.value(QStringLiteral("Class")).isEmpty() && entries.value(QStringLiteral("Caption")).isEmpty()
        && entries.value(QStringLiteral("Executable")).isEmpty()) {
        return QStringLiteral("error: needs an executable, window class or title to match");
    }
    KSharedConfig::Ptr config = KSharedConfig::openConfig(s_configName);
    QString name = group;
    if (name.isEmpty()) {
        QString base = entries.value(QStringLiteral("Name"));
        base.replace(QRegularExpression(QStringLiteral("[\\[\\]\\n]")), QStringLiteral(" "));
        base = base.simplified().left(60);
        if (base.isEmpty()) {
            base = QStringLiteral("Window");
        }
        name = QStringLiteral("Saved-") + base;
        for (int i = 2; config->hasGroup(name); ++i) {
            name = QStringLiteral("Saved-%1 %2").arg(base).arg(i);
        }
    } else if (!name.startsWith(QLatin1String("Saved-"))) {
        return QStringLiteral("error: %1 is written by hand, change it in the config file").arg(name);
    }
    config->deleteGroup(name);
    KConfigGroup g = config->group(name);
    for (auto it = entries.cbegin(); it != entries.cend(); ++it) {
        g.writeEntry(it.key(), it.value());
    }
    config->sync();
    loadConfig();
    refreshTargets();
    kuplog::info("saved window settings: %s", qPrintable(name));
    Q_EMIT OptionsChanged();
    return name;
}

bool NeuralUpscalerEffect::ForgetWindow(const QString &group)
{
    if (!group.startsWith(QLatin1String("Saved-"))) {
        return false;
    }
    KSharedConfig::Ptr config = KSharedConfig::openConfig(s_configName);
    if (!config->hasGroup(group)) {
        return false;
    }
    config->deleteGroup(group);
    config->sync();
    loadConfig();
    refreshTargets();
    Q_EMIT OptionsChanged();
    return true;
}

QString NeuralUpscalerEffect::SavePatterns(const QString &window)
{
    const QList<EffectWindow *> stack = effects->stackingOrder();
    for (EffectWindow *w : stack) {
        if (w->internalId().toString(QUuid::WithoutBraces) != window) {
            continue;
        }
        QJsonObject o;
        o[QStringLiteral("name")] = w->caption();
        o[QStringLiteral("class")] = w->windowClass().isEmpty() ? QString()
                                                                 : QStringLiteral("^%1$").arg(QRegularExpression::escape(w->windowClass()));
        o[QStringLiteral("caption")] = QRegularExpression::escape(w->caption());
        // the program: for Wine the .exe on the command line, else the first word
        const QString cmdline = processCommandLine(w->pid());
        QString exe;
        static const QRegularExpression exeRe(QStringLiteral("([^\\\\/ ]+\\.exe)\\b"), QRegularExpression::CaseInsensitiveOption);
        const QRegularExpressionMatch m = exeRe.match(cmdline);
        if (m.hasMatch()) {
            exe = QRegularExpression::escape(m.captured(1));
        } else if (!cmdline.isEmpty()) {
            const QString first = cmdline.section(QLatin1Char(' '), 0, 0);
            exe = QStringLiteral("(^|/)%1( |$)").arg(QRegularExpression::escape(first.section(QLatin1Char('/'), -1)));
        }
        o[QStringLiteral("executable")] = exe;
        o[QStringLiteral("commandLine")] = cmdline;
        return QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact));
    }
    return QString();
}

} // namespace KWin

#include "moc_neuralupscaler.cpp"
