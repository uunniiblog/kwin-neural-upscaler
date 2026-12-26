// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "settingsdialog.h"

#include "profilekeys.h"
#include "screenshot.h"

#include <cctype>
#include <cstring>

#include <KConfigGroup>
#include <KKeySequenceWidget>
#include <KMessageWidget>
#include <KSharedConfig>
#include <KUrlRequester>

#include <QAbstractItemView>
#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusInterface>
#include <QDBusReply>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QInputDialog>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QListWidget>
#include <QGridLayout>
#include <QScrollArea>
#include <QMenu>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QSet>
#include <QSpinBox>
#include <QStandardPaths>
#include <QToolButton>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>

namespace
{

const QString kService = QStringLiteral("org.kde.KWin");
const QString kPath = QStringLiteral("/NeuralUpscaler");
const QString kInterface = QStringLiteral("org.kde.kwin.NeuralUpscaler");
const QString kConfig = QStringLiteral("kwinneuralupscalerrc");

// KWin loads an effect only if it was built against the very same KWin
// version, and the plugin file names that version: find out why the effect
// is missing, or whether a KWin update will make it go missing.
QString pluginFile()
{
    for (const QString &dir : QCoreApplication::libraryPaths()) {
        const QString file = dir + QStringLiteral("/kwin/effects/plugins/kwin_neural_upscaler.so");
        if (QFileInfo::exists(file)) {
            return file;
        }
    }
    return {};
}

QString builtFor(const QString &file)
{
    QFile f(file);
    if (!f.open(QIODevice::ReadOnly)) {
        return {};
    }
    static const QByteArray tag("org.kde.kwin.EffectPluginFactory");
    const QByteArray data = f.readAll();
    const qsizetype at = data.indexOf(tag);
    if (at < 0) {
        return {};
    }
    qsizetype end = at + tag.size();
    while (end < data.size() && (std::isdigit(static_cast<unsigned char>(data[end])) || data[end] == '.')) {
        ++end;
    }
    return QString::fromLatin1(data.mid(at + tag.size(), end - at - tag.size()));
}

QString runningKWin()
{
    QDBusInterface kwin(kService, QStringLiteral("/KWin"), QStringLiteral("org.kde.KWin"));
    const QDBusReply<QString> info = kwin.call(QStringLiteral("supportInformation"));
    if (!info.isValid()) {
        return {};
    }
    static const QRegularExpression version(QStringLiteral("^KWin version: *(\\S+)"), QRegularExpression::MultilineOption);
    return version.match(info.value()).captured(1);
}

// the KWin that the next login starts
QString installedKWin()
{
    QProcess process;
    process.start(QStringLiteral("kwin_wayland"), {QStringLiteral("--version")});
    if (!process.waitForFinished(3000)) {
        process.kill();
        return {};
    }
    const QStringList words = QString::fromLocal8Bit(process.readAllStandardOutput()).split(QLatin1Char(' '), Qt::SkipEmptyParts);
    return words.size() >= 2 ? words.at(1).trimmed() : QString();
}

const QString kRebuild = QStringLiteral(
    "Rebuild and reinstall it in the folder you built it in (<tt>cmake --build build &amp;&amp; sudo cmake --install build</tt>; if that fails, "
    "remove the build folder and follow \"Build and install\" in the README), then log out and back in.");

// Why the effect cannot be reached; *canEnable: turning it on may be enough.
QString whyMissing(bool *canEnable)
{
    *canEnable = false;
    if (!QDBusConnection::sessionBus().interface()->isServiceRegistered(kService)) {
        return QStringLiteral("KWin is not running here: the KWin Neural Upscaler effect needs a Plasma session.");
    }
    const QString file = pluginFile();
    if (file.isEmpty()) {
        return QStringLiteral("The KWin Neural Upscaler effect is not installed: build and install it, see \"Build and install\" in the README.");
    }
    const QString built = builtFor(file);
    const QString running = runningKWin();
    if (!built.isEmpty() && !running.isEmpty() && built != running) {
        if (built == installedKWin()) {
            return QStringLiteral("The KWin Neural Upscaler effect is not loaded: it was built for KWin %1, which is installed, but KWin %2 is still "
                                  "running. Log out and back in.")
                .arg(built, running);
        }
        return QStringLiteral("The KWin Neural Upscaler effect is not loaded: KWin is %1 but the effect was built for KWin %2. %3")
            .arg(running, built, kRebuild);
    }
    *canEnable = true;
    if (!KConfigGroup(KSharedConfig::openConfig(QStringLiteral("kwinrc")), QStringLiteral("Plugins")).readEntry("kwin_neural_upscalerEnabled", false)) {
        return QStringLiteral("The KWin Neural Upscaler effect is turned off. Settings are saved and used once it is on: enable \"KWin Neural "
                              "Upscaler\" in System Settings > Window Management > Desktop Effects, or here.");
    }
    QDBusInterface effects(kService, QStringLiteral("/Effects"), QStringLiteral("org.kde.kwin.Effects"));
    const QDBusReply<bool> supported = effects.call(QStringLiteral("isEffectSupported"), QStringLiteral("kwin_neural_upscaler"));
    if (supported.isValid() && !supported.value()) {
        *canEnable = false;
        return QStringLiteral("KWin cannot run the KWin Neural Upscaler effect here: it needs OpenGL compositing with compute shaders "
                              "(OpenGL 4.3 or OpenGL ES 3.1). Check System Settings > Display and Monitor > Compositor, and the graphics driver.");
    }
    return QStringLiteral("The KWin Neural Upscaler effect is turned on but not loaded. If you installed it after logging in, log out and back in; "
                          "otherwise KWin's log says why: <tt>journalctl --user -b | grep -i neural</tt>");
}

// The effect runs, but the KWin of the next login is another version.
QString pendingUpdate()
{
    const QString file = pluginFile();
    const QString built = file.isEmpty() ? QString() : builtFor(file);
    const QString installed = installedKWin();
    if (built.isEmpty() || installed.isEmpty() || built == installed) {
        return {};
    }
    return QStringLiteral("KWin was updated to %1, but the effect was built for KWin %2: rebuild and reinstall it before you log out, or it will not "
                          "load in the next session (<tt>cmake --build build &amp;&amp; sudo cmake --install build</tt> in the folder you built it in).")
        .arg(installed, built);
}

struct Choice {
    QString value, label, help;
};

const QList<Choice> &modes()
{
    static const QList<Choice> list{
        {QStringLiteral("auto"), QStringLiteral("Automatic"),
         QStringLiteral("Picks for you: fullscreen for windowed games, surface for fullscreened games.")},
        {QStringLiteral("surface"), QStringLiteral("Surface"),
         QStringLiteral("Upscales games based on their original resolution, for fullscreen games.")},
        {QStringLiteral("fullscreen"), QStringLiteral("Fullscreen"), QStringLiteral("Scales games to fullscreen, preserving the aspect ratio.")},
        {QStringLiteral("windowed"), QStringLiteral("Windowed"),
         QStringLiteral("Draws the game bigger (by the windowed scale) over where it is. Hold Meta and drag to move it.")},
        {QStringLiteral("framed"), QStringLiteral("Framed"),
         QStringLiteral("Same as windowed, in its own window with a title bar that you can move, resize, maximize and close like any "
                        "other window.")},
    };
    return list;
}

const QList<Choice> &filters()
{
    static const QList<Choice> list{
        {QStringLiteral("lanczos"), QStringLiteral("Lanczos (sharpest)"), QString()},
        {QStringLiteral("catmullrom"), QStringLiteral("Catmull-Rom (sharp, fewer halos)"), QString()},
        {QStringLiteral("bilinear"), QStringLiteral("Bilinear (soft)"), QString()},
        {QStringLiteral("nearest"), QStringLiteral("Nearest (blocky pixels)"), QString()},
    };
    return list;
}

const QList<Choice> &crtLooks()
{
    static const QList<Choice> list{
        {QStringLiteral("off"), QStringLiteral("Off"), QString()},
        {QStringLiteral("subtle"), QStringLiteral("Subtle"), QStringLiteral("Soft scanlines only.")},
        {QStringLiteral("monitor"), QStringLiteral("PC monitor"), QStringLiteral("Thin scanlines and a fine aperture grille, like a 2000s PC monitor.")},
        {QStringLiteral("tv"), QStringLiteral("TV"), QStringLiteral("Strong scanlines, a slot mask and a little glow, like a TV.")},
    };
    return list;
}

// Known models, best quality first, with what they are good for.
const QList<QPair<QString, QString>> &modelInfo()
{
    static const QList<QPair<QString, QString>> list{
        {QStringLiteral("artcnn-r16f96"), QStringLiteral("The biggest model: the finest detail. Very slow: refines still scenes after a fast preview.")},
        {QStringLiteral("artcnn-r8f64"), QStringLiteral("Excellent detail and smooth gradients. Slow: refines still scenes after a fast preview.")},
        {QStringLiteral("cunny-8x32"), QStringLiteral("The sharpest lines and text, made for visual novels.")},
        {QStringLiteral("nene2x-silly"), QStringLiteral("The largest nene2x: very detailed anime art.")},
        {QStringLiteral("artcnn-c4f32"), QStringLiteral("Clean line art and smooth gradients for anime illustrations.")},
        {QStringLiteral("artcnn-c4f32-ds"), QStringLiteral("Like artcnn-c4f32, plus light denoising and sharpening for soft or compressed images.")},
        {QStringLiteral("nene2x-mega"), QStringLiteral("Large nene2x: detailed anime art.")},
        {QStringLiteral("cunny-4x32"), QStringLiteral("Sharp lines and text, a little lighter than cunny-8x32.")},
        {QStringLiteral("cunny-4x24"), QStringLiteral("Sharp lines and text at a moderate cost.")},
        {QStringLiteral("nene2x-big2"), QStringLiteral("Good detail at a moderate cost.")},
        {QStringLiteral("nene2x-big"), QStringLiteral("Good detail at a moderate cost.")},
        {QStringLiteral("cunny-4x16"), QStringLiteral("Sharp lines and text at a fraction of cunny-8x32's cost.")},
        {QStringLiteral("artcnn-c4f16"), QStringLiteral("Light ArtCNN: smooth, clean results.")},
        {QStringLiteral("cunny-4x12"), QStringLiteral("Clean lines, light.")},
        {QStringLiteral("cunny-3x12"), QStringLiteral("Clean lines, light.")},
        {QStringLiteral("nene2x-medium"), QStringLiteral("Balanced quality for weaker GPUs.")},
        {QStringLiteral("cunny-fast"), QStringLiteral("Light and clean: for weak GPUs, or as the preview model.")},
        {QStringLiteral("nene2x-small"), QStringLiteral("Light: for weak GPUs.")},
        {QStringLiteral("cunny-faster"), QStringLiteral("Very light: a clear step above plain resizing.")},
        {QStringLiteral("nene2x-mini"), QStringLiteral("Very light: a clear step above plain resizing.")},
        {QStringLiteral("cunny-veryfast"), QStringLiteral("Very light: a clear step above plain resizing.")},
        {QStringLiteral("nene2x-micro"), QStringLiteral("Tiny: a little better than plain resizing.")},
        {QStringLiteral("nene2x-nano"), QStringLiteral("Tiny: a little better than plain resizing.")},
        {QStringLiteral("nene2x-pico"), QStringLiteral("Tiny: a little better than plain resizing, almost free.")},
        // Compact (tools/fetch-models.sh --only compact): heavy, refined after a preview
        {QStringLiteral("ani4kv2-compact"), QStringLiteral("Anime art: keeps fine detail and soft, blurred backgrounds. Heavy: "
                                                           "refines still scenes after a fast preview.")},
        {QStringLiteral("aniscale2-compact"), QStringLiteral("Anime art: clean, firm lines with light denoising. Heavy.")},
        {QStringLiteral("anisd-compact"), QStringLiteral("Old, soft or compressed anime art: cleans up blur and artefacts. Heavy.")},
        {QStringLiteral("openproteus-compact"), QStringLiteral("Photos and live-action video: restores detail, removes "
                                                               "compression. Heavy.")},
        {QStringLiteral("ani4kv2-ultracompact"), QStringLiteral("Lighter Ani4K v2: about half the cost, nearly the same look.")},
        // Mirai (tools/convert_mirai.py, from the author's Magpie files)
        {QStringLiteral("mirai-silly-kasane"), QStringLiteral("Anime art, trained to add crisp detail (adversarial finetune). "
                                                              "Moderate cost.")},
        {QStringLiteral("mirai-silly"), QStringLiteral("Anime art with fine detail. Moderate cost.")},
        {QStringLiteral("mirai-tiny"), QStringLiteral("Light Mirai: clean anime lines at a small cost.")},
    };
    return list;
}

int modelRank(const QString &name)
{
    if (name == QLatin1String("none")) {
        return 10000;
    }
    const auto &list = modelInfo();
    for (int i = 0; i < list.size(); ++i) {
        if (list[i].first == name) {
            return i;
        }
    }
    return 5000; // unknown: after the known ones
}

// ArtCNN, CuNNy, nene2x, Compact, Mirai, other models, then "none"
int familyIndex(const QString &name)
{
    if (name == QLatin1String("none")) {
        return 6;
    }
    if (name.endsWith(QLatin1String("compact"))) {
        return 3;
    }
    static const QStringList families{QStringLiteral("artcnn"), QStringLiteral("cunny"), QStringLiteral("nene2x"), QString(),
                                      QStringLiteral("mirai")};
    const int i = families.indexOf(name.section(QLatin1Char('-'), 0, 0));
    return i < 0 ? 5 : i;
}

QString familyTitle(int index)
{
    static const QStringList titles{QStringLiteral("ArtCNN"), QStringLiteral("CuNNy"), QStringLiteral("nene2x"),
                                    QStringLiteral("Compact (Ani4K, AniScale, AniSD)"), QStringLiteral("Mirai"), QStringLiteral("Other"),
                                    QStringLiteral("No model")};
    return titles.value(index);
}

// The colour mode written in a model file's header ("rgb", "ycbcr709", ...),
// looked up where the effect finds models. Empty if unknown.
QString modelColour(const QString &name)
{
    static QHash<QString, QString> cache;
    if (const auto it = cache.constFind(name); it != cache.constEnd()) {
        return it.value();
    }
    QStringList dirs;
    const QString env = qEnvironmentVariable("KUP_MODEL_DIR");
    if (!env.isEmpty()) {
        dirs += env.split(QLatin1Char(':'), Qt::SkipEmptyParts);
    }
    dirs += QStandardPaths::locateAll(QStandardPaths::GenericDataLocation, QStringLiteral("kwin-neural-upscaler/models"),
                                      QStandardPaths::LocateDirectory);
    QString colour;
    for (const QString &dir : std::as_const(dirs)) {
        QFile f(dir + QLatin1Char('/') + name + QStringLiteral(".vnm"));
        if (!f.open(QIODevice::ReadOnly)) {
            continue;
        }
        const QByteArray head = f.read(8);
        if (head.size() != 8 || !head.startsWith("VNM1")) {
            continue;
        }
        quint32 len;
        std::memcpy(&len, head.constData() + 4, 4);
        if (len > (1u << 20)) {
            continue;
        }
        colour = QJsonDocument::fromJson(f.read(len)).object().value(QLatin1String("color")).toString();
        break;
    }
    cache.insert(name, colour);
    return colour;
}

QString modelDescription(const QString &name)
{
    if (name == QLatin1String("none")) {
        return QStringLiteral("No network: plain resizing with the final filter only.");
    }
    for (const auto &entry : modelInfo()) {
        if (entry.first == name) {
            return entry.second;
        }
    }
    return QStringLiteral("A model added by you.");
}

// A page that scrolls when the window is too small for it.
QWidget *scrollable(QWidget *content, QWidget *parent)
{
    auto *area = new QScrollArea(parent);
    area->setWidget(content);
    area->setWidgetResizable(true);
    area->setFrameShape(QFrame::NoFrame);
    area->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    content->setAutoFillBackground(false);
    area->viewport()->setAutoFillBackground(false);
    return area;
}

void fillCombo(QComboBox *combo, const QList<Choice> &choices)
{
    for (const Choice &c : choices) {
        combo->addItem(c.label, c.value);
    }
}

void selectData(QComboBox *combo, const QString &value)
{
    const int i = combo->findData(value);
    combo->setCurrentIndex(i >= 0 ? i : 0);
}

// two looks are the same: numbers compare by value ("2" == "2.0")
bool sameLook(const QHash<QString, QString> &a, const QHash<QString, QString> &b)
{
    for (const QString &k : lookKeys()) {
        const QString x = a.value(k), y = b.value(k);
        bool okX = false, okY = false;
        const double dx = x.toDouble(&okX), dy = y.toDouble(&okY);
        if (okX && okY ? dx != dy : x != y) {
            return false;
        }
    }
    return true;
}

QString boolText(bool v)
{
    return v ? QStringLiteral("true") : QStringLiteral("false");
}

bool isTrue(const QString &v)
{
    return v == QLatin1String("true") || v == QLatin1String("1");
}

QLabel *hintLabel(const QString &text, QWidget *parent)
{
    auto *label = new QLabel(text, parent);
    label->setWordWrap(true);
    // The style keeps form fields at their size hint, which is very narrow
    // for wrapped text: hints would be squeezed into a column and cut off.
    label->setMinimumWidth(label->fontMetrics().averageCharWidth() * 62);
    label->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    label->setEnabled(false); // the dimmed text color of hints
    label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    return label;
}

// The settings the dialog shows when the effect does not tell it: the
// effect's own defaults.
QHash<QString, QString> builtinDefaults()
{
    return {
        {QStringLiteral("Model"), QStringLiteral("cunny-4x16")},
        {QStringLiteral("PreviewModel"), QStringLiteral("auto")},
        {QStringLiteral("Mode"), QStringLiteral("auto")},
        {QStringLiteral("AutoFallback"), QStringLiteral("fullscreen")},
        {QStringLiteral("Source"), QStringLiteral("auto")},
        {QStringLiteral("Filter"), QStringLiteral("lanczos")},
        {QStringLiteral("AntiRing"), QStringLiteral("false")},
        {QStringLiteral("LinearLight"), QStringLiteral("false")},
        {QStringLiteral("PerChannel"), QStringLiteral("false")},
        {QStringLiteral("MaxStages"), QStringLiteral("2")},
        {QStringLiteral("WindowedScale"), QStringLiteral("2")},
        {QStringLiteral("FillScreen"), QStringLiteral("true")},
        {QStringLiteral("SharpPixels"), QStringLiteral("false")},
        {QStringLiteral("Crt"), QStringLiteral("off")},
        {QStringLiteral("CrtCurvature"), QStringLiteral("crt")},
        {QStringLiteral("CrtBrightness"), QStringLiteral("130")},
        {QStringLiteral("Deband"), QStringLiteral("off")},
        {QStringLiteral("Crop"), QStringLiteral("off")},
        {QStringLiteral("AdaptiveSync"), QStringLiteral("false")},
        {QStringLiteral("Stats"), QStringLiteral("false")},
        {QStringLiteral("RefineBudgetMs"), QStringLiteral("8")},
        {QStringLiteral("SettleMs"), QStringLiteral("150")},
        {QStringLiteral("MaxFps"), QStringLiteral("0")},
        {QStringLiteral("ScreenshotDir"), QString()},
        {QStringLiteral("ScreenshotName"), QString::fromLatin1(kupshot::defaultName())},
        {QStringLiteral("ScreenshotFormat"), QStringLiteral("png")},
        {QStringLiteral("ScreenshotQuality"), QStringLiteral("95")},
        {QStringLiteral("ScreenshotOriginal"), QStringLiteral("false")},
        {QStringLiteral("ScreenshotClipboard"), QStringLiteral("false")},
        {QStringLiteral("Debug"), QStringLiteral("false")},
        {QStringLiteral("DebugLogFile"), QString()},
        {QStringLiteral("CycleModels"), QStringLiteral("cunny-8x32,cunny-4x16,cunny-fast,nene2x-silly,none")},
        {QStringLiteral("CycleModes"), QStringLiteral("auto,framed")},
    };
}

QString defaultLogFile()
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericStateLocation) + QStringLiteral("/kwin-neural-upscaler/kwin-neural-upscaler.log");
}

} // namespace

SettingsDialog::SettingsDialog(QWidget *parent)
    : KPageDialog(parent)
{
    setWindowTitle(QStringLiteral("KWin Neural Upscaler Settings"));
    setFaceType(KPageDialog::List);
    setStandardButtons(QDialogButtonBox::RestoreDefaults | QDialogButtonBox::Ok | QDialogButtonBox::Apply | QDialogButtonBox::Cancel);

    m_connected = connectToEffect();

    const auto page = [this](const QString &key, QWidget *widget, const QString &title, const QString &icon) {
        KPageWidgetItem *item = addPage(widget, title);
        item->setIcon(QIcon::fromTheme(icon));
        m_pages.insert(key, item);
    };
    page(QStringLiteral("general"), scrollable(createGeneralPage(), this), QStringLiteral("General"), QStringLiteral("configure"));
    page(QStringLiteral("profiles"), scrollable(createQualityPage(), this), QStringLiteral("Profiles"), QStringLiteral("zoom-in"));
    page(QStringLiteral("models"), scrollable(createModelsPage(), this), QStringLiteral("Models"), QStringLiteral("view-list-details"));
    page(QStringLiteral("saved"), createSavedPage(), QStringLiteral("Saved"), QStringLiteral("bookmarks"));
    page(QStringLiteral("windows"), createWindowsPage(), QStringLiteral("Windows"), QStringLiteral("window"));
    page(QStringLiteral("screenshots"), createScreenshotPage(), QStringLiteral("Screenshots"), QStringLiteral("camera-photo"));
    page(QStringLiteral("shortcuts"), createShortcutsPage(), QStringLiteral("Shortcuts"), QStringLiteral("configure-shortcuts"));
    page(QStringLiteral("debugging"), createDebugPage(), QStringLiteral("Debugging"), QStringLiteral("tools-report-bug"));
    updateModelsHint();

    // A banner above the pages when the effect cannot be reached.
    m_status = new KMessageWidget(this);
    m_status->setCloseButtonVisible(false);
    m_status->setWordWrap(true);
    m_status->setVisible(false);
    if (auto *box = qobject_cast<QVBoxLayout *>(layout())) {
        box->insertWidget(0, m_status);
    }
    if (!m_connected) {
        bool canEnable = false;
        m_status->setMessageType(KMessageWidget::Warning);
        m_status->setText(whyMissing(&canEnable));
        if (canEnable) {
            auto *enable = new QAction(QIcon::fromTheme(QStringLiteral("system-run")), QStringLiteral("Enable Now"), m_status);
            connect(enable, &QAction::triggered, this, [this]() {
                KConfigGroup(KSharedConfig::openConfig(QStringLiteral("kwinrc")), QStringLiteral("Plugins")).writeEntry("kwin_neural_upscalerEnabled", true);
                KSharedConfig::openConfig(QStringLiteral("kwinrc"))->syncNow();
                QDBusInterface effects(kService, QStringLiteral("/Effects"), QStringLiteral("org.kde.kwin.Effects"));
                effects.call(QStringLiteral("loadEffect"), QStringLiteral("kwin_neural_upscaler"));
                m_connected = connectToEffect();
                if (m_connected) {
                    m_status->setVisible(false);
                    load();
                } else {
                    bool again = false;
                    m_status->setText(whyMissing(&again));
                }
            });
            m_status->addAction(enable);
        }
        m_status->setVisible(true);
    } else if (const QString update = pendingUpdate(); !update.isEmpty()) {
        m_status->setMessageType(KMessageWidget::Warning);
        m_status->setText(update);
        m_status->setVisible(true);
    }

    QDBusConnection::sessionBus().connect(kService, kPath, kInterface, QStringLiteral("OptionsChanged"), this, SLOT(optionsChanged()));
    // Apply and Defaults act on the page shown; OK applies every page and closes
    connect(button(QDialogButtonBox::Apply), &QPushButton::clicked, this, [this]() {
        apply(currentPageKey());
    });
    connect(button(QDialogButtonBox::RestoreDefaults), &QPushButton::clicked, this, &SettingsDialog::restoreDefaults);
    connect(button(QDialogButtonBox::Ok), &QPushButton::clicked, this, [this]() {
        if (apply()) {
            accept();
        }
    });
    // KPageDialog connects the button box to accept(), which would close
    // the dialog before apply() could report an error.
    disconnect(buttonBox(), &QDialogButtonBox::accepted, this, nullptr);

    // leaving a page with changes not applied: apply, discard or stay
    connect(this, &KPageDialog::currentPageChanged, this, [this](KPageWidgetItem *current, KPageWidgetItem *before) {
        const QString page = m_pages.key(before);
        if (m_leavingPage || current == before || page.isEmpty() || !pageHasChanges(page)) {
            updateState();
            return;
        }
        const auto answer = QMessageBox::warning(this, windowTitle(),
                                                 QStringLiteral("The %1 page has changes that are not applied yet.").arg(before->name()),
                                                 QMessageBox::Apply | QMessageBox::Discard | QMessageBox::Cancel, QMessageBox::Apply);
        if (answer == QMessageBox::Apply) {
            m_leavingPage = true; // apply() can show a page itself to report a problem
            const bool ok = apply(page);
            m_leavingPage = false;
            if (ok) {
                setCurrentPage(current);
                updateState();
                return;
            }
        } else if (answer == QMessageBox::Discard) {
            discardPage(page);
            updateState();
            return;
        }
        // stay on that page
        m_leavingPage = true;
        setCurrentPage(before);
        m_leavingPage = false;
        updateState();
    });

    m_refresh.setInterval(1000);
    connect(&m_refresh, &QTimer::timeout, this, &SettingsDialog::refreshWindows);
    m_refresh.start();

    load();
    // the size it had when last closed
    const KConfigGroup state(KSharedConfig::openStateConfig(), QStringLiteral("SettingsWindow"));
    resize(state.readEntry("Width", 880), state.readEntry("Height", 640));
}

void SettingsDialog::done(int result)
{
    KConfigGroup state(KSharedConfig::openStateConfig(), QStringLiteral("SettingsWindow"));
    state.writeEntry("Width", width());
    state.writeEntry("Height", height());
    state.sync();
    KPageDialog::done(result);
}

QString SettingsDialog::currentPageKey() const
{
    return m_pages.key(currentPage());
}

QString SettingsDialog::pageOf(const QString &key)
{
    if (lookKeys().contains(key)) {
        return QStringLiteral("profiles");
    }
    if (key == QLatin1String("CycleModels")) {
        return QStringLiteral("models");
    }
    if (key.startsWith(QLatin1String("Screenshot"))) {
        return QStringLiteral("screenshots");
    }
    if (key == QLatin1String("Debug") || key == QLatin1String("DebugLogFile") || key == QLatin1String("Stats")) {
        return QStringLiteral("debugging");
    }
    return QStringLiteral("general");
}

bool SettingsDialog::pageHasChanges(const QString &page) const
{
    if (page == QLatin1String("saved")) {
        return savedChanged();
    }
    if (page == QLatin1String("shortcuts")) {
        for (const ShortcutRow &row : m_shortcuts) {
            if (row.widget->keySequence() != row.loaded) {
                return true;
            }
        }
        return false;
    }
    if (page == QLatin1String("profiles") && !profileChanges().isEmpty()) {
        return true;
    }
    const QHash<QString, QString> changed = changedValues();
    return std::any_of(changed.keyBegin(), changed.keyEnd(), [&page](const QString &k) {
        return pageOf(k) == page;
    });
}

void SettingsDialog::discardPage(const QString &page)
{
    if (page == QLatin1String("saved")) {
        m_saved = m_savedLoaded;
        m_savedForgotten.clear();
        loadSaved();
        return;
    }
    if (page == QLatin1String("shortcuts")) {
        for (ShortcutRow &row : m_shortcuts) {
            row.widget->setKeySequence(row.loaded, KKeySequenceWidget::NoValidate);
        }
        return;
    }
    QHash<QString, QString> v = shownValues();
    if (page == QLatin1String("profiles")) {
        m_profileEdits.clear();
        const QHash<QString, QString> look = m_currentProfile == QLatin1String("Default") ? m_loaded : m_profiles.value(m_currentProfile);
        for (const QString &k : lookKeys()) {
            if (look.contains(k)) {
                v[k] = look.value(k);
            }
        }
    } else {
        for (auto it = m_loaded.cbegin(); it != m_loaded.cend(); ++it) {
            if (pageOf(it.key()) == page) {
                v[it.key()] = it.value();
            }
        }
    }
    loadValues(v);
}

bool SettingsDialog::showPage(const QString &name)
{
    // "quality": the profiles page's first name
    KPageWidgetItem *item = m_pages.value(name.toLower() == QLatin1String("quality") ? QStringLiteral("profiles") : name.toLower());
    if (!item) {
        return false;
    }
    setCurrentPage(item);
    return true;
}

QString SettingsDialog::call(const QString &method, const QVariantList &args, bool *ok) const
{
    QDBusMessage msg = QDBusMessage::createMethodCall(kService, kPath, kInterface, method);
    msg.setArguments(args);
    const QDBusMessage reply = QDBusConnection::sessionBus().call(msg, QDBus::Block, 3000);
    const bool good = reply.type() == QDBusMessage::ReplyMessage;
    if (ok) {
        *ok = good;
    }
    if (!good) {
        return reply.errorMessage();
    }
    return reply.arguments().isEmpty() ? QString() : reply.arguments().constFirst().toString();
}

bool SettingsDialog::connectToEffect()
{
    bool ok = false;
    call(QStringLiteral("Options"), {}, &ok);
    return ok;
}

// ---------------------------------------------------------------- pages

QWidget *SettingsDialog::createGeneralPage()
{
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);

    auto *presentation = new QGroupBox(QStringLiteral("Presentation"), page);
    auto *form = new QFormLayout(presentation);
    m_mode = new QComboBox(presentation);
    m_mode->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    fillCombo(m_mode, modes());
    m_mode->setToolTip(QStringLiteral("How the upscaled game is shown. Change it while playing with the \"Next Presentation Mode\" shortcut, "
                                      "which switches between the enabled modes below."));
    form->addRow(QStringLiteral("Mode:"), m_mode);
    m_modeHelp = hintLabel(QString(), presentation);
    form->addRow(QString(), m_modeHelp);

    m_autoFallback = new QComboBox(presentation);
    for (const Choice &c : modes()) {
        if (c.value != QLatin1String("auto") && c.value != QLatin1String("surface")) {
            m_autoFallback->addItem(c.label, c.value);
        }
    }
    m_autoFallback->setToolTip(QStringLiteral("What the automatic mode uses for a game that runs in a window."));
    form->addRow(QStringLiteral("Automatic mode, games in a window:"), m_autoFallback);

    m_windowedScale = new QDoubleSpinBox(presentation);
    m_windowedScale->setRange(0.0, 8.0);
    m_windowedScale->setSingleStep(0.25);
    m_windowedScale->setDecimals(2);
    m_windowedScale->setSuffix(QStringLiteral("×"));
    m_windowedScale->setSpecialValueText(QStringLiteral("Largest whole number that fits"));
    m_windowedScale->setToolTip(QStringLiteral("How many times bigger windowed mode draws the game. In framed mode, only the window's first size."));
    form->addRow(QStringLiteral("Windowed scale:"), m_windowedScale);

    m_fillScreen = new QCheckBox(QStringLiteral("Fullscreen: always fill the screen"), presentation);
    m_fillScreen->setToolTip(QStringLiteral("On: the game is shown as big as the screen allows.\n"
                                            "Off: only the model's own 2× upscale is shown, in one pass with no further resizing, "
                                            "at exactly twice the game's resolution; the rest of the screen stays black."));
    form->addRow(QString(), m_fillScreen);
    layout->addWidget(presentation);

    auto *source = new QGroupBox(QStringLiteral("Game Resolution"), page);
    auto *sourceForm = new QFormLayout(source);
    m_source = new QComboBox(source);
    m_source->addItem(QStringLiteral("Detect automatically"), QStringLiteral("auto"));
    m_source->addItem(QStringLiteral("Use the whole window"), QStringLiteral("full"));
    m_source->addItem(QStringLiteral("Custom"), QStringLiteral("custom"));
    sourceForm->addRow(QStringLiteral("Real resolution:"), m_source);
    auto *size = new QWidget(source);
    auto *sizeLayout = new QHBoxLayout(size);
    sizeLayout->setContentsMargins(0, 0, 0, 0);
    m_sourceWidth = new QSpinBox(size);
    m_sourceWidth->setRange(16, 7680);
    m_sourceHeight = new QSpinBox(size);
    m_sourceHeight->setRange(16, 4320);
    sizeLayout->addWidget(m_sourceWidth);
    sizeLayout->addWidget(new QLabel(QStringLiteral("×"), size));
    sizeLayout->addWidget(m_sourceHeight);
    sizeLayout->addStretch();
    sourceForm->addRow(QStringLiteral("Width × height:"), size);
    sourceForm->addRow(QString(),
                       hintLabel(QStringLiteral("The resolution the game really draws at is what gets upscaled. Automatic detection finds "
                                                "it when Wine stretches an old game to fill the screen. Set it yourself for a game that "
                                                "stretches its own picture, for example 1280 × 720."),
                                 source));
    auto *crop = new QWidget(source);
    auto *cropLayout = new QHBoxLayout(crop);
    cropLayout->setContentsMargins(0, 0, 0, 0);
    m_crop = new QComboBox(crop);
    fillCombo(m_crop, {{QStringLiteral("off"), QStringLiteral("Keep the whole window"), QString()},
                       {QStringLiteral("auto"), QStringLiteral("Remove menu and title bars (automatic)"), QString()},
                       {QStringLiteral("custom"), QStringLiteral("Remove at the top:"), QString()}});
    m_crop->setToolTip(QStringLiteral(
        "Some games draw a Windows menu bar (File, Display, Help…) above the picture, and can't hide it. Automatic "
        "removes it when it is found: a light bar with menu text, above a picture of a usual game size. With Wine's "
        "Wayland driver, Wine's own title bar and borders are removed too. The menu can't be clicked while it is "
        "removed: stop upscaling to use it."));
    m_cropTop = new QSpinBox(crop);
    m_cropTop->setRange(1, 500);
    m_cropTop->setSuffix(QStringLiteral(" px"));
    m_cropTop->setToolTip(QStringLiteral("Pixels of the game window to leave out at the top. For other edges: kupscale crop "
                                         "TOP,RIGHT,BOTTOM,LEFT"));
    cropLayout->addWidget(m_crop);
    cropLayout->addWidget(m_cropTop);
    cropLayout->addStretch();
    sourceForm->addRow(QStringLiteral("Window edges:"), crop);
    connect(m_crop, &QComboBox::currentIndexChanged, this, &SettingsDialog::updateState);
    connect(m_cropTop, &QSpinBox::valueChanged, this, &SettingsDialog::updateState);
    layout->addWidget(source);

    auto *cycle = new QGroupBox(QStringLiteral("Enabled Modes"), page);
    auto *cycleLayout = new QVBoxLayout(cycle);
    cycleLayout->addWidget(hintLabel(QStringLiteral("The modes offered in the Mode list above and switched between by the Next "
                                                    "Presentation Mode shortcut, in this order. The Windows page and "
                                                    "'kupscale mode NAME' can still use the others."),
                                     cycle));
    auto *cycleGrid = new QGridLayout;
    cycleGrid->setColumnStretch(1, 1);
    cycleGrid->setHorizontalSpacing(cycle->fontMetrics().averageCharWidth() * 3);
    int row = 0;
    for (const Choice &c : modes()) {
        auto *box = new QCheckBox(c.label, cycle);
        auto *help = new QLabel(c.help, cycle);
        help->setWordWrap(true);
        help->setEnabled(false);
        help->setBuddy(box);
        cycleGrid->addWidget(box, row, 0, Qt::AlignTop);
        cycleGrid->addWidget(help, row, 1, Qt::AlignTop);
        ++row;
        m_cycleModes.insert(c.value, box);
        connect(box, &QCheckBox::toggled, this, [this, box](bool on) {
            if (!on && enabledModes().isEmpty()) {
                box->setChecked(true); // at least one mode stays enabled
                return;
            }
            // unticking the selected mode selects the first enabled one
            const QString current = m_mode->currentData().toString();
            const QStringList enabled = enabledModes();
            rebuildModeCombo(enabled.contains(current) || on ? current : enabled.first());
            updateState();
        });
    }
    cycleLayout->addLayout(cycleGrid);
    layout->addWidget(cycle);
    layout->addStretch();

    connect(m_mode, &QComboBox::currentIndexChanged, this, &SettingsDialog::updateState);
    for (QComboBox *c : {m_autoFallback, m_source}) {
        connect(c, &QComboBox::currentIndexChanged, this, &SettingsDialog::updateState);
    }
    connect(m_windowedScale, &QDoubleSpinBox::valueChanged, this, &SettingsDialog::updateState);
    for (QSpinBox *s : {m_sourceWidth, m_sourceHeight}) {
        connect(s, &QSpinBox::valueChanged, this, &SettingsDialog::updateState);
    }
    connect(m_fillScreen, &QCheckBox::toggled, this, &SettingsDialog::updateState);
    return page;
}

void SettingsDialog::updateModelsHint()
{
    QKeySequence key = QKeySequence(QStringLiteral("Meta+Shift+M"));
    const auto it = m_shortcuts.constFind(QStringLiteral("NeuralUpscaler Cycle Model"));
    if (it != m_shortcuts.cend()) {
        key = it->widget->keySequence();
    }
    m_modelsHint->setText(key.isEmpty() ? QStringLiteral("Enabled models are shown in the profiles and cycled through by the Next Model shortcut.")
                                        : QStringLiteral("Enabled models are shown in the profiles and cycled through with %1.")
                                              .arg(key.toString(QKeySequence::NativeText)));
}

QWidget *SettingsDialog::createModelsPage()
{
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);
    auto *cycle = new QGroupBox(QStringLiteral("Enabled Models"), page);
    auto *cycleLayout = new QVBoxLayout(cycle);
    m_modelsHint = hintLabel(QString(), cycle);
    cycleLayout->addWidget(m_modelsHint);
    m_cycleModelsGrid = new QGridLayout;
    m_cycleModelsGrid->setColumnStretch(1, 1);
    m_cycleModelsGrid->setHorizontalSpacing(cycle->fontMetrics().averageCharWidth() * 3);
    cycleLayout->addLayout(m_cycleModelsGrid);
    layout->addWidget(cycle);
    layout->addStretch();
    return page;
}

QWidget *SettingsDialog::createQualityPage()
{
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);

    auto *profileBar = new QHBoxLayout;
    profileBar->addWidget(new QLabel(QStringLiteral("Profile:"), page));
    m_profile = new QComboBox(page);
    m_profile->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    m_profile->setToolTip(QStringLiteral("A profile is a named look: everything on this page except the enabled models. Windows use "
                                         "\"Default\" unless they are saved with another profile (page Saved), or switched with "
                                         "the Next Profile shortcut or 'kupscale profile NAME'."));
    profileBar->addWidget(m_profile);
    m_profileNew = new QPushButton(QIcon::fromTheme(QStringLiteral("list-add")), QStringLiteral("New…"), page);
    m_profileNew->setToolTip(QStringLiteral("A new profile with the settings shown below"));
    m_profileRename = new QPushButton(QIcon::fromTheme(QStringLiteral("edit-rename")), QStringLiteral("Rename…"), page);
    m_profileDelete = new QPushButton(QIcon::fromTheme(QStringLiteral("edit-delete")), QStringLiteral("Delete"), page);
    profileBar->addWidget(m_profileNew);
    profileBar->addWidget(m_profileRename);
    profileBar->addWidget(m_profileDelete);
    profileBar->addStretch();
    layout->addLayout(profileBar);
    m_profileHint = hintLabel(QString(), page);
    layout->addWidget(m_profileHint);
    connect(m_profile, &QComboBox::currentIndexChanged, this, [this]() {
        switchProfile(m_profile->currentData().toString());
    });
    connect(m_profileNew, &QPushButton::clicked, this, [this]() {
        bool ok = false;
        const QString name = QInputDialog::getText(this, QStringLiteral("New Profile"), QStringLiteral("Name of the new profile:"),
                                                   QLineEdit::Normal, QString(), &ok).trimmed();
        if (!ok || name.isEmpty()) {
            return;
        }
        if (m_profiles.contains(name)) {
            QMessageBox::warning(this, windowTitle(), QStringLiteral("There is already a profile named %1.").arg(name));
            return;
        }
        const QHash<QString, QString> look = lookValues();
        QJsonObject o;
        for (auto it = look.cbegin(); it != look.cend(); ++it) {
            o[it.key()] = it.value();
        }
        const QString error = call(QStringLiteral("SaveProfile"), {name, QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact))});
        if (!error.isEmpty()) {
            QMessageBox::warning(this, windowTitle(), error);
            return;
        }
        // the changes shown now belong to the new profile
        m_profileEdits.remove(m_currentProfile);
        loadProfiles();
        m_currentProfile = name;
        rebuildProfileCombo();
        showLook(look);
        updateState();
    });
    connect(m_profileRename, &QPushButton::clicked, this, [this]() {
        bool ok = false;
        const QString name = QInputDialog::getText(this, QStringLiteral("Rename Profile"), QStringLiteral("New name:"), QLineEdit::Normal,
                                                   m_currentProfile, &ok).trimmed();
        if (!ok || name.isEmpty() || name == m_currentProfile) {
            return;
        }
        const QString error = call(QStringLiteral("RenameProfile"), {m_currentProfile, name});
        if (!error.isEmpty()) {
            QMessageBox::warning(this, windowTitle(), error);
            return;
        }
        const QHash<QString, QString> look = lookValues();
        const QHash<QString, QString> saved = m_profiles.value(m_currentProfile);
        loadProfiles();
        m_profiles[name] = saved; // what was saved; the shown edits stay pending
        m_currentProfile = name;
        rebuildProfileCombo();
        showLook(look);
        updateState();
    });
    connect(m_profileDelete, &QPushButton::clicked, this, [this]() {
        if (QMessageBox::question(this, windowTitle(),
                                  QStringLiteral("Delete the profile \"%1\"? Windows saved with it use Default instead.").arg(m_currentProfile))
            != QMessageBox::Yes) {
            return;
        }
        const QString error = call(QStringLiteral("DeleteProfile"), {m_currentProfile});
        if (!error.isEmpty()) {
            QMessageBox::warning(this, windowTitle(), error);
            return;
        }
        m_profileEdits.remove(m_currentProfile);
        loadProfiles();
        m_currentProfile = QStringLiteral("Default");
        rebuildProfileCombo();
        showLook(m_profileEdits.contains(m_currentProfile) ? m_profileEdits.take(m_currentProfile) : m_profiles.value(m_currentProfile));
        updateState();
    });

    auto *model = new QGroupBox(QStringLiteral("Model"), page);
    auto *form = new QFormLayout(model);
    m_model = new QComboBox(model);
    m_model->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    m_model->setToolTip(QStringLiteral("The neural network that sharpens the image. Bigger models look better but need more GPU time."));
    form->addRow(QStringLiteral("Model:"), m_model);
    m_sharpPixels = new QCheckBox(QStringLiteral("Sharp pixels (for pixel art)"), model);
    m_sharpPixels->setToolTip(QStringLiteral(
        "Only with the model \"none\": game pixels stay even, crisp blocks at any scale.\n\n"
        "How it works: enlarge with nearest by the largest whole factor (3×, 800 → 2400), then bilinear for the small "
        "remainder (1.2×, 2400 → 2880). Because the bilinear step is so small, it only softens the borders between the big "
        "blocks."));
    form->addRow(QString(), m_sharpPixels);
    connect(m_sharpPixels, &QCheckBox::toggled, this, &SettingsDialog::updateState);
    m_preview = new QComboBox(model);
    m_preview->setToolTip(QStringLiteral("A fast model shown first while a slow model is still working on a new scene."));
    form->addRow(QStringLiteral("Preview model:"), m_preview);
    m_maxStages = new QSpinBox(model);
    m_maxStages->setRange(0, 3);
    m_maxStages->setSpecialValueText(QStringLiteral("None (resize only)"));
    m_maxStages->setToolTip(QStringLiteral("Each pass doubles the size. A second pass runs only when the image on screen is more than "
                                           "1.2 times larger than one pass gives. 2 passes = up to 4×."));
    form->addRow(QStringLiteral("Maximum passes:"), m_maxStages);
    m_maxFps = new QSpinBox(model);
    m_maxFps->setRange(0, 1000);
    m_maxFps->setSingleStep(5);
    m_maxFps->setSuffix(QStringLiteral(" fps"));
    m_maxFps->setSpecialValueText(QStringLiteral("Unlimited (up to the refresh rate)"));
    m_maxFps->setToolTip(QStringLiteral(
        "Upscales at most this many game frames per second; frames in between are skipped and the last one is always shown. "
        "Saves GPU time on high refresh rate screens with moving pictures and heavy models. It does not slow down the game "
        "itself: to limit a game's own frame rate, see 'kupscale -h'."));
    form->addRow(QStringLiteral("Frame rate limit:"), m_maxFps);
    m_adaptiveSync = new QCheckBox(QStringLiteral("Adaptive sync (VRR) while upscaling"), model);
    m_adaptiveSync->setToolTip(QStringLiteral(
        "Whether adaptive sync is used is decided by the screen's setting in KDE's Display Configuration:<ul>"
        "<li><b>Automatic</b>: only for fullscreen windows, which an upscaled game is not. This option adds a KWin "
        "window rule for the game while it is upscaled, so it gets adaptive sync anyway.</li>"
        "<li><b>Always</b>: always on; this option is not needed.</li>"
        "<li><b>Never</b>: always off; this option cannot change that.</li></ul>"
        "The stats (Meta+Shift+O) show whether it is on."));
    form->addRow(QString(), m_adaptiveSync);
    connect(m_adaptiveSync, &QCheckBox::toggled, this, &SettingsDialog::updateState);
    m_perChannel = new QCheckBox(QStringLiteral("Sharpen red, green and blue separately"), model);
    m_perChannel->setToolTip(QStringLiteral("Can remove colour fringes around thin text, but costs 3 times the GPU time. "
                                            "Only for models that sharpen brightness only (ArtCNN, cunny-fast and -veryfast, "
                                            "nene2x); models that work on full colour ignore it."));
    form->addRow(QString(), m_perChannel);
    m_deband = new QComboBox(model);
    fillCombo(m_deband, {{QStringLiteral("off"), QStringLiteral("Off"), QString()},
                         {QStringLiteral("low"), QStringLiteral("Low"), QString()},
                         {QStringLiteral("medium"), QStringLiteral("Medium"), QString()},
                         {QStringLiteral("high"), QStringLiteral("High (16-bit colour games)"), QString()}});
    m_deband->setItemData(1, QStringLiteral("Faint steps in smooth gradients, like skies and fades to black."), Qt::ToolTipRole);
    m_deband->setItemData(2, QStringLiteral("Clearer steps, as in compressed backgrounds and dark scenes."), Qt::ToolTipRole);
    m_deband->setItemData(3, QStringLiteral("Games in 16-bit colour (thousands of colours), whose gradients are drawn with "
                                            "few shades. Also softens faint textures."),
                          Qt::ToolTipRole);
    m_deband->setToolTip(QStringLiteral(
        "Smooths colour banding (visible steps in skies, gradients and fades) before the model, so the model does not "
        "sharpen the steps into lines. Edges and detail are kept; higher levels also soften faint textures. Costs almost "
        "no GPU time."));
    form->addRow(QStringLiteral("Deband:"), m_deband);
    layout->addWidget(model);

    auto *resize = new QGroupBox(QStringLiteral("Final Resize"), page);
    auto *resizeForm = new QFormLayout(resize);
    m_filter = new QComboBox(resize);
    fillCombo(m_filter, filters());
    m_filter->setToolTip(QStringLiteral("How the model's result is fitted to the exact size on screen."));
    resizeForm->addRow(QStringLiteral("Filter:"), m_filter);
    m_antiRing = new QCheckBox(QStringLiteral("Remove halos next to hard edges"), resize);
    m_antiRing->setToolTip(QStringLiteral("Lanczos and Catmull-Rom leave faint light or dark rims next to hard edges, like text on "
                                          "a text box. This removes them, at almost no cost."));
    resizeForm->addRow(QString(), m_antiRing);
    m_linearLight = new QCheckBox(QStringLiteral("Resize in linear light"), resize);
    m_linearLight->setToolTip(QStringLiteral("Keeps thin dark lines and text from looking lighter or thinner when the image is shrunk. "
                                             "Use it together with halo removal: alone it makes halos stronger."));
    resizeForm->addRow(QString(), m_linearLight);
    m_crt = new QComboBox(resize);
    fillCombo(m_crt, crtLooks());
    for (int i = 0; i < m_crt->count(); ++i) {
        m_crt->setItemData(i, crtLooks().at(i).help, Qt::ToolTipRole);
    }
    m_crt->setToolTip(QStringLiteral(
        "Draws the picture like a CRT screen instead of the filter above: one scanline per line of the game's real resolution, "
        "and a phosphor pattern for PC monitor and TV. Works with any model: with a model, its cleaner lines show along each "
        "scanline; with \"none\" you get the classic look. Best on 1440p and 4K screens."));
    resizeForm->addRow(QStringLiteral("CRT look:"), m_crt);
    m_crtCurvature = new QComboBox(resize);
    fillCombo(m_crtCurvature, {{QStringLiteral("off"), QStringLiteral("Flat"), QString()},
                               {QStringLiteral("light"), QStringLiteral("Light"), QString()},
                               {QStringLiteral("crt"), QStringLiteral("CRT tube"), QString()}});
    m_crtCurvature->setToolTip(QStringLiteral(
        "Bends the picture like the glass of a CRT tube, with rounded corners and slightly darker edges. Light: a slight "
        "bulge. CRT tube: a real tube's bulge. Clicks follow the curve."));
    resizeForm->addRow(QStringLiteral("Curvature:"), m_crtCurvature);
    m_crtBrightness = new QSpinBox(resize);
    m_crtBrightness->setRange(50, 200);
    m_crtBrightness->setSingleStep(5);
    m_crtBrightness->setSuffix(QStringLiteral(" %"));
    m_crtBrightness->setToolTip(QStringLiteral(
        "100 % keeps the game's brightness. Higher values (130 % by default) give the bright, glowing look of a tube; "
        "the brightest parts of the picture then lose detail."));
    resizeForm->addRow(QStringLiteral("Tube brightness:"), m_crtBrightness);
    connect(m_crtBrightness, &QSpinBox::valueChanged, this, &SettingsDialog::updateState);
    layout->addWidget(resize);

    auto *heavy = new QGroupBox(QStringLiteral("Slow Models"), page);
    auto *heavyForm = new QFormLayout(heavy);
    m_refineBudget = new QDoubleSpinBox(heavy);
    m_refineBudget->setRange(0.5, 50.0);
    m_refineBudget->setSingleStep(0.5);
    m_refineBudget->setSuffix(QStringLiteral(" ms"));
    m_refineBudget->setToolTip(QStringLiteral("GPU time per frame a slow model may use to refine the image. Higher finishes sooner, "
                                              "but can make the game stutter."));
    heavyForm->addRow(QStringLiteral("GPU time per frame:"), m_refineBudget);
    m_settle = new QSpinBox(heavy);
    m_settle->setRange(0, 5000);
    m_settle->setSingleStep(50);
    m_settle->setSuffix(QStringLiteral(" ms"));
    m_settle->setToolTip(QStringLiteral("How long the picture must stay still before a slow model starts refining it."));
    heavyForm->addRow(QStringLiteral("Wait before refining:"), m_settle);
    layout->addWidget(heavy);

    layout->addStretch();

    for (QComboBox *c : {m_model, m_preview, m_filter, m_crt, m_crtCurvature, m_deband}) {
        connect(c, &QComboBox::currentIndexChanged, this, &SettingsDialog::updateState);
    }
    for (QCheckBox *c : {m_perChannel, m_antiRing, m_linearLight}) {
        connect(c, &QCheckBox::toggled, this, &SettingsDialog::updateState);
    }
    connect(m_maxStages, &QSpinBox::valueChanged, this, &SettingsDialog::updateState);
    connect(m_maxFps, &QSpinBox::valueChanged, this, &SettingsDialog::updateState);
    connect(m_refineBudget, &QDoubleSpinBox::valueChanged, this, &SettingsDialog::updateState);
    connect(m_settle, &QSpinBox::valueChanged, this, &SettingsDialog::updateState);
    return page;
}

QWidget *SettingsDialog::createScreenshotPage()
{
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);

    auto *where = new QGroupBox(QStringLiteral("Save To"), page);
    auto *form = new QFormLayout(where);
    m_shotDir = new KUrlRequester(where);
    m_shotDir->setMode(KFile::Directory | KFile::LocalOnly);
    m_shotDir->setPlaceholderText(kupshot::defaultDirectory());
    form->addRow(QStringLiteral("Folder:"), m_shotDir);
    m_shotName = new QLineEdit(where);
    m_shotName->setPlaceholderText(QString::fromLatin1(kupshot::defaultName()));
    form->addRow(QStringLiteral("File name:"), m_shotName);
    m_shotExample = hintLabel(QString(), where);
    form->addRow(QString(), m_shotExample);
    auto *folder = new QPushButton(QIcon::fromTheme(QStringLiteral("folder-pictures")), QStringLiteral("Open Screenshot Folder"), where);
    connect(folder, &QPushButton::clicked, this, [this]() {
        const QString dir = kupshot::baseDirectory(m_shotDir->text());
        QDir().mkpath(dir);
        QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
    });
    auto *folderRow = new QHBoxLayout;
    folderRow->addWidget(folder);
    folderRow->addStretch();
    form->addRow(QString(), folderRow);
    form->addRow(QString(),
                 hintLabel(QStringLiteral("Wildcards: {title} window title, {class} window class, {model}, {mode}, {date}, {time}, "
                                          "{date:yyyyMMdd-HHmmss} your own date format, {width} {height} image size, "
                                          "{gamewidth} {gameheight} the game's resolution, {n} the next free number (001, 002, …). "
                                          "A \"/\" makes a folder: {title}/{date} {time}. The folder takes wildcards too, "
                                          "e.g. ~/Pictures/VNs/{title} for a folder per game."),
                           where));
    layout->addWidget(where);

    auto *file = new QGroupBox(QStringLiteral("File"), page);
    auto *fileForm = new QFormLayout(file);
    m_shotFormat = new QComboBox(file);
    const QStringList formats = kupshot::formats();
    for (const QString &f : formats) {
        static const QHash<QString, QString> names{{QStringLiteral("png"), QStringLiteral("PNG (lossless)")},
                                                   {QStringLiteral("jpg"), QStringLiteral("JPEG")},
                                                   {QStringLiteral("webp"), QStringLiteral("WebP")},
                                                   {QStringLiteral("avif"), QStringLiteral("AVIF")},
                                                   {QStringLiteral("jxl"), QStringLiteral("JPEG XL")}};
        m_shotFormat->addItem(names.value(f, f), f);
    }
    fileForm->addRow(QStringLiteral("Format:"), m_shotFormat);
    m_shotQuality = new QSpinBox(file);
    m_shotQuality->setRange(1, 100);
    m_shotQuality->setSuffix(QStringLiteral(" %"));
    fileForm->addRow(QStringLiteral("Quality:"), m_shotQuality);
    m_shotOriginal = new QCheckBox(QStringLiteral("Also save the game's original image"), file);
    m_shotOriginal->setToolTip(QStringLiteral("Saves the picture before upscaling, at the game's own resolution, next to the "
                                              "screenshot with \" (original)\" added to its name."));
    fileForm->addRow(QString(), m_shotOriginal);
    m_shotClipboard = new QCheckBox(QStringLiteral("Also copy the picture to the clipboard"), file);
    m_shotClipboard->setToolTip(QStringLiteral("Copies the upscaled picture, ready to paste into another program. "
                                               "It is copied as PNG, whatever the file format. A notification with the "
                                               "picture stays in the notification history."));
    fileForm->addRow(QString(), m_shotClipboard);
    fileForm->addRow(QString(),
                     hintLabel(QStringLiteral("Screenshots contain only the upscaled game, at the size it is shown on screen. Take one "
                                              "with the \"Screenshot of the Upscaled Image\" shortcut, from the Windows page, or "
                                              "with: kupscale screenshot"),
                               file));
    layout->addWidget(file);
    layout->addStretch();

    connect(m_shotDir, &KUrlRequester::textChanged, this, &SettingsDialog::updateState);
    connect(m_shotName, &QLineEdit::textChanged, this, &SettingsDialog::updateState);
    connect(m_shotFormat, &QComboBox::currentIndexChanged, this, &SettingsDialog::updateState);
    connect(m_shotQuality, &QSpinBox::valueChanged, this, &SettingsDialog::updateState);
    connect(m_shotOriginal, &QCheckBox::toggled, this, &SettingsDialog::updateState);
    connect(m_shotClipboard, &QCheckBox::toggled, this, &SettingsDialog::updateState);
    return page;
}

QWidget *SettingsDialog::createShortcutsPage()
{
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);
    auto *hint = new KMessageWidget(page);
    hint->setMessageType(KMessageWidget::Information);
    hint->setCloseButtonVisible(false);
    hint->setWordWrap(true);
    hint->setText(QStringLiteral("Global shortcuts work in any application. Configure them here or in System Settings > Keyboard > "
                                 "Shortcuts > KWin."));
    layout->addWidget(hint);

    auto *form = new QFormLayout;
    QJsonArray list;
    if (m_connected) {
        list = QJsonDocument::fromJson(call(QStringLiteral("Shortcuts")).toUtf8()).array();
    }
    QList<QJsonObject> entries;
    for (const QJsonValue &v : std::as_const(list)) {
        entries.append(v.toObject());
    }
    static const QStringList order{QStringLiteral("NeuralUpscaler Toggle"), QStringLiteral("NeuralUpscaler Cycle Model"),
                                   QStringLiteral("NeuralUpscaler Cycle Mode"), QStringLiteral("NeuralUpscaler Screenshot")};
    std::stable_sort(entries.begin(), entries.end(), [](const QJsonObject &a, const QJsonObject &b) {
        const auto rank = [](const QJsonObject &o) {
            const qsizetype i = order.indexOf(o.value(QStringLiteral("id")).toString());
            return i < 0 ? order.size() : i;
        };
        return rank(a) < rank(b);
    });
    for (const QJsonObject &o : std::as_const(entries)) {
        const QString id = o.value(QStringLiteral("id")).toString();
        QString label = o.value(QStringLiteral("text")).toString();
        label.remove(QStringLiteral("KWin Neural Upscaler: "));
        const QJsonArray keys = o.value(QStringLiteral("keys")).toArray();
        const QJsonArray defaults = o.value(QStringLiteral("defaults")).toArray();
        auto *w = new KKeySequenceWidget(page);
        w->setCheckForConflictsAgainst(KKeySequenceWidget::GlobalShortcuts | KKeySequenceWidget::StandardShortcuts);
        ShortcutRow row;
        row.widget = w;
        row.loaded = keys.isEmpty() ? QKeySequence() : QKeySequence::fromString(keys.first().toString(), QKeySequence::PortableText);
        row.defaults = defaults.isEmpty() ? QKeySequence() : QKeySequence::fromString(defaults.first().toString(), QKeySequence::PortableText);
        w->setKeySequence(row.loaded, KKeySequenceWidget::NoValidate);
        connect(w, &KKeySequenceWidget::keySequenceChanged, this, &SettingsDialog::updateState);
        connect(w, &KKeySequenceWidget::keySequenceChanged, this, &SettingsDialog::updateModelsHint);
        m_shortcuts.insert(id, row);
        form->addRow(label + QLatin1Char(':'), w);
    }
    layout->addLayout(form);
    if (list.isEmpty()) {
        layout->addWidget(hintLabel(QStringLiteral("Shortcuts can be changed here while the effect is running."), page));
    }
    layout->addStretch();
    return page;
}

QWidget *SettingsDialog::createWindowsPage()
{
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);
    m_windows = new QTreeWidget(page);
    m_windows->setRootIsDecorated(false);
    m_windows->setUniformRowHeights(true);
    m_windows->setAlternatingRowColors(true);
    m_windows->setHeaderLabels({QStringLiteral("Window"), QStringLiteral("Upscaling"), QStringLiteral("Profile"), QStringLiteral("Mode"),
                                QStringLiteral("Model"), QStringLiteral("Game"), QStringLiteral("On screen"), QStringLiteral("Passes"),
                                QStringLiteral("Full frame")});
    m_windows->headerItem()->setToolTip(0, QStringLiteral("★: saved on the Saved page"));
    m_windows->headerItem()->setToolTip(2, QStringLiteral("*: changed for this window by a shortcut or below, not saved"));
    m_windows->headerItem()->setToolTip(5, QStringLiteral("The resolution the game draws at, which is what gets upscaled"));
    m_windows->headerItem()->setToolTip(6, QStringLiteral("The size of the upscaled image on screen, in pixels"));
    m_windows->headerItem()->setToolTip(7, QStringLiteral("2× network passes"));
    m_windows->headerItem()->setToolTip(8, QStringLiteral("Estimated GPU time to upscale a whole new picture"));
    m_windows->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    for (int i = 1; i < 9; ++i) {
        m_windows->header()->setSectionResizeMode(i, QHeaderView::ResizeToContents);
    }
    layout->addWidget(m_windows);
    m_noWindows = hintLabel(QStringLiteral("Open windows are listed here while the effect is running."), page);
    layout->addWidget(m_noWindows);
    layout->addWidget(hintLabel(QStringLiteral("Double-click a window to upscale it or stop. Profile and Mode show what the selected window "
                                               "uses (its saved settings or the defaults); change them before or while it is upscaled. Such "
                                               "changes last until it stops being upscaled: save the window to keep them."),
                                page));

    auto *buttons = new QHBoxLayout;
    buttons->addWidget(new QLabel(QStringLiteral("Profile:"), page));
    m_windowProfile = new QComboBox(page);
    m_windowProfile->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    m_windowProfile->setToolTip(QStringLiteral("The profile of the selected window. While it is upscaled, a change lasts until it stops "
                                               "being upscaled; to keep it, save the window."));
    buttons->addWidget(m_windowProfile);
    buttons->addSpacing(page->fontMetrics().averageCharWidth());
    buttons->addWidget(new QLabel(QStringLiteral("Mode:"), page));
    m_windowMode = new QComboBox(page);
    m_windowMode->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    for (const Choice &c : modes()) {
        m_windowMode->addItem(c.label, c.value);
        m_windowMode->setItemData(m_windowMode->count() - 1, c.help, Qt::ToolTipRole);
    }
    m_windowMode->setToolTip(QStringLiteral("The mode of the selected window. While it is upscaled, a change lasts until it stops "
                                            "being upscaled; to keep it, save the window."));
    buttons->addWidget(m_windowMode);
    buttons->addSpacing(page->fontMetrics().averageCharWidth());
    m_upscaleButton = new QPushButton(QIcon::fromTheme(QStringLiteral("zoom-in")), QStringLiteral("Upscale"), page);
    m_stopButton = new QPushButton(QIcon::fromTheme(QStringLiteral("media-playback-stop")), QStringLiteral("Stop Upscaling"), page);
    m_windowSave = new QPushButton(QIcon::fromTheme(QStringLiteral("bookmark-new")), QStringLiteral("Save Window"), page);
    m_shotButton = new QPushButton(QIcon::fromTheme(QStringLiteral("camera-photo")), QStringLiteral("Take Screenshot"), page);
    m_stopAllButton = new QPushButton(QIcon::fromTheme(QStringLiteral("edit-clear-all")), QStringLiteral("Stop All"), page);
    buttons->addWidget(m_upscaleButton);
    buttons->addWidget(m_stopButton);
    buttons->addWidget(m_windowSave);
    buttons->addWidget(m_shotButton);
    buttons->addWidget(m_stopAllButton);
    buttons->addStretch();
    layout->addLayout(buttons);

    connect(m_windowProfile, &QComboBox::currentIndexChanged, this, [this]() {
        if (m_windowPanelLoading) {
            return;
        }
        const QString profile = m_windowProfile->currentData().toString();
        if (!selectedUpscaled()) {
            m_chosenProfile.insert(selectedWindow(), profile); // used when it gets upscaled
            return;
        }
        QJsonObject o;
        o[QStringLiteral("Profile")] = profile;
        const QString error = call(QStringLiteral("SetWindowOptions"), {selectedWindow(), QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact))});
        if (!error.isEmpty()) {
            QMessageBox::warning(this, windowTitle(), error);
        }
        refreshWindows();
    });
    connect(m_windowMode, &QComboBox::currentIndexChanged, this, [this]() {
        if (m_windowPanelLoading) {
            return;
        }
        const QString mode = m_windowMode->currentData().toString();
        if (!selectedUpscaled()) {
            m_chosenMode.insert(selectedWindow(), mode); // used when it gets upscaled
            return;
        }
        QJsonObject o;
        o[QStringLiteral("Mode")] = mode;
        call(QStringLiteral("SetWindowOptions"), {selectedWindow(), QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact))});
        refreshWindows();
    });
    connect(m_windowSave, &QPushButton::clicked, this, [this]() {
        const QJsonObject w = m_windowData.value(selectedWindow());
        if (w.contains(QStringLiteral("saved"))) {
            if (m_saved.isEmpty()) {
                selectSaved(w.value(QStringLiteral("saved")).toString());
            } else {
                for (int i = 0; i < m_saved.size(); ++i) {
                    if (m_saved[i].group == w.value(QStringLiteral("saved")).toString()) {
                        m_savedList->setCurrentRow(i);
                    }
                }
            }
            showPage(QStringLiteral("saved"));
        } else {
            addSavedFromWindow(selectedWindow(), true);
        }
    });

    connect(m_windows, &QTreeWidget::itemSelectionChanged, this, &SettingsDialog::updateWindowButtons);
    connect(m_windows, &QTreeWidget::itemDoubleClicked, this, [this]() {
        if (selectedUpscaled()) {
            call(QStringLiteral("Detach"), {selectedWindow()});
        } else if (!selectedWindow().isEmpty()) {
            call(QStringLiteral("Attach"), {selectedWindow(), attachOptions()});
        }
        refreshWindows();
    });
    connect(m_upscaleButton, &QPushButton::clicked, this, [this]() {
        call(QStringLiteral("Attach"), {selectedWindow(), attachOptions()});
        refreshWindows();
    });
    connect(m_shotButton, &QPushButton::clicked, this, [this]() {
        const QString r = call(QStringLiteral("Screenshot"), {selectedWindow()});
        if (r.startsWith(QLatin1String("error: "))) {
            QMessageBox::warning(this, QStringLiteral("Screenshot"), r.mid(7));
        }
    });
    connect(m_stopButton, &QPushButton::clicked, this, [this]() {
        call(QStringLiteral("Detach"), {selectedWindow()});
        refreshWindows();
    });
    connect(m_stopAllButton, &QPushButton::clicked, this, [this]() {
        call(QStringLiteral("DetachAll"));
        refreshWindows();
    });
    return page;
}

QWidget *SettingsDialog::createDebugPage()
{
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);
    auto *perf = new QGroupBox(QStringLiteral("Performance"), page);
    auto *perfForm = new QFormLayout(perf);
    m_stats = new QCheckBox(QStringLiteral("Show stats on the upscaled image"), perf);
    m_stats->setToolTip(QStringLiteral(
        "A small box in the corner of the image: the model and its passes, the game's resolution and the size on screen, "
        "the GPU time the upscaling takes per frame, and how many frames per second the game draws and how many are "
        "upscaled. The 'Show or Hide On-Screen Stats' shortcut (Meta+Shift+O) switches it too."));
    perfForm->addRow(QString(), m_stats);
    connect(m_stats, &QCheckBox::toggled, this, &SettingsDialog::updateState);
    layout->addWidget(perf);
    auto *log = new QGroupBox(QStringLiteral("Log"), page);
    auto *form = new QFormLayout(log);
    m_debug = new QCheckBox(QStringLiteral("Log layout and painting details"), log);
    m_debug->setToolTip(QStringLiteral("Adds detailed messages about sizes, positions and what is drawn each frame. Turn it on to "
                                       "report a problem; it is not needed otherwise."));
    form->addRow(QString(), m_debug);
    m_logToFile = new QCheckBox(QStringLiteral("Also write the log to a file"), log);
    m_logToFile->setToolTip(QStringLiteral("The file starts afresh each session (after logging in) and whenever another file is chosen."));
    form->addRow(QString(), m_logToFile);
    m_logFile = new KUrlRequester(log);
    m_logFile->setMode(KFile::File | KFile::LocalOnly);
    m_logFile->setAcceptMode(QFileDialog::AcceptSave);
    m_logFile->setPlaceholderText(defaultLogFile());
    form->addRow(QStringLiteral("Log file:"), m_logFile);
    auto *buttons = new QHBoxLayout;
    auto *open = new QPushButton(QIcon::fromTheme(QStringLiteral("document-open")), QStringLiteral("Open Log File"), log);
    auto *openDir = new QPushButton(QIcon::fromTheme(QStringLiteral("folder-open")), QStringLiteral("Open Folder"), log);
    buttons->addWidget(open);
    buttons->addWidget(openDir);
    buttons->addStretch();
    form->addRow(QString(), buttons);
    form->addRow(QString(),
                 hintLabel(QStringLiteral("Messages always go to the system log as well: journalctl --user -f | grep neural-upscaler. "
                                          "New lines are added to the end of the file; delete it to start over."),
                           log));
    layout->addWidget(log);
    layout->addStretch();

    const auto logPath = [this]() {
        return m_logFile->text().isEmpty() ? defaultLogFile() : m_logFile->text();
    };
    connect(open, &QPushButton::clicked, this, [logPath]() {
        QDesktopServices::openUrl(QUrl::fromLocalFile(logPath()));
    });
    connect(openDir, &QPushButton::clicked, this, [logPath]() {
        QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(logPath()).absolutePath()));
    });
    connect(m_debug, &QCheckBox::toggled, this, &SettingsDialog::updateState);
    connect(m_logToFile, &QCheckBox::toggled, this, &SettingsDialog::updateState);
    connect(m_logFile, &KUrlRequester::textChanged, this, &SettingsDialog::updateState);
    return page;
}

// ---------------------------------------------------------------- values

QHash<QString, QString> SettingsDialog::effectValues(QStringList *models) const
{
    QHash<QString, QString> v = builtinDefaults();
    if (!m_connected) {
        return v;
    }
    const QJsonObject o = QJsonDocument::fromJson(call(QStringLiteral("Options")).toUtf8()).object();
    for (auto it = o.constBegin(); it != o.constEnd(); ++it) {
        v.insert(it.key(), it.value().toString());
    }
    if (models) {
        QDBusInterface iface(kService, kPath, kInterface);
        const QDBusReply<QStringList> list = iface.call(QStringLiteral("ListModels"));
        if (list.isValid()) {
            *models = list.value();
        }
    }
    return v;
}

void SettingsDialog::optionsChanged()
{
    if (!m_connected) {
        return;
    }
    // what the user changed here and not applied yet stays
    const QHash<QString, QString> edited = changedValues();
    const QHash<QString, QString> now = values();
    const QHash<QString, QString> fresh = effectValues();
    QHash<QString, QString> shown = fresh;
    bool changed = false;
    for (auto it = fresh.cbegin(); it != fresh.cend(); ++it) {
        if (edited.contains(it.key())) {
            shown[it.key()] = now.value(it.key());
        } else if (now.value(it.key()) != it.value()) {
            changed = true;
        }
    }
    m_loaded = fresh;
    // profiles: the shown one follows changes made elsewhere unless edited here
    const QMap<QString, QHash<QString, QString>> old = m_profiles;
    loadProfiles();
    if (m_currentProfile != QLatin1String("Default")) {
        QHash<QString, QString> look = lookValues();
        if (!m_profiles.contains(m_currentProfile)) {
            m_currentProfile = QStringLiteral("Default");
            look = m_profiles.value(m_currentProfile);
            changed = true;
        } else if (!sameLook(look, old.value(m_currentProfile))) {
            // edited here: stays
        } else {
            look = m_profiles.value(m_currentProfile);
        }
        for (auto it = look.cbegin(); it != look.cend(); ++it) {
            if (shown.value(it.key()) != it.value()) {
                changed = true;
            }
            shown[it.key()] = it.value();
        }
        if (m_currentProfile != QLatin1String("Default")) {
            const QHash<QString, QString> now2 = lookValues();
            changed = changed || !sameLook(now2, look);
        }
    }
    rebuildProfileCombo();
    if (changed) {
        loadValues(shown);
    }
    if (!savedChanged()) {
        const int row = m_savedList->currentRow();
        const QString group = row >= 0 && row < m_saved.size() ? m_saved[row].group : QString();
        m_saved.clear();
        selectSaved(group);
    }
    updateState();
}

QHash<QString, QString> SettingsDialog::lookValues() const
{
    // values() puts the Default look in when another profile is shown, so
    // read the controls the same way values() does before that
    QHash<QString, QString> v;
    const QHash<QString, QString> all = shownValues();
    for (const QString &k : lookKeys()) {
        v.insert(k, all.value(k));
    }
    return v;
}

void SettingsDialog::loadProfiles()
{
    m_profiles.clear();
    if (!m_connected) {
        return;
    }
    const QJsonObject o = QJsonDocument::fromJson(call(QStringLiteral("Profiles")).toUtf8()).object();
    for (auto it = o.constBegin(); it != o.constEnd(); ++it) {
        QHash<QString, QString> look;
        const QJsonObject p = it.value().toObject();
        for (auto v = p.constBegin(); v != p.constEnd(); ++v) {
            look.insert(v.key(), v.value().isString() ? v.value().toString() : v.value().toVariant().toString());
        }
        m_profiles.insert(it.key(), look);
    }
}

void SettingsDialog::rebuildProfileCombo()
{
    const QSignalBlocker block(m_profile);
    m_profile->clear();
    m_profile->addItem(QStringLiteral("Default"), QStringLiteral("Default"));
    for (auto it = m_profiles.cbegin(); it != m_profiles.cend(); ++it) {
        if (it.key() != QLatin1String("Default")) {
            m_profile->addItem(it.key(), it.key());
        }
    }
    if (m_profile->findData(m_currentProfile) < 0) {
        m_currentProfile = QStringLiteral("Default");
    }
    m_profile->setCurrentIndex(m_profile->findData(m_currentProfile));
    const bool isDefault = m_currentProfile == QLatin1String("Default");
    m_profile->setEnabled(m_connected);
    m_profileNew->setEnabled(m_connected);
    m_profileRename->setEnabled(m_connected && !isDefault);
    m_profileDelete->setEnabled(m_connected && !isDefault);
    m_profileHint->setText(isDefault ? QStringLiteral("The settings below are the Default profile: for windows without another profile.")
                                     : QStringLiteral("The settings below are the profile \"%1\".").arg(m_currentProfile));
}

void SettingsDialog::showLook(const QHash<QString, QString> &look)
{
    QHash<QString, QString> v = shownValues();
    for (auto it = look.cbegin(); it != look.cend(); ++it) {
        v[it.key()] = it.value();
    }
    loadValues(v);
}

void SettingsDialog::switchProfile(const QString &name)
{
    if (name.isEmpty() || name == m_currentProfile) {
        return;
    }
    // keep the changes of the profile shown until now, if any
    const QHash<QString, QString> look = lookValues();
    if (!sameLook(look, m_profiles.value(m_currentProfile))) {
        m_profileEdits[m_currentProfile] = look;
    } else {
        m_profileEdits.remove(m_currentProfile);
    }
    m_currentProfile = name;
    rebuildProfileCombo();
    showLook(m_profileEdits.contains(name) ? m_profileEdits.value(name) : m_profiles.value(name));
    updateState();
}

QMap<QString, QHash<QString, QString>> SettingsDialog::profileChanges() const
{
    QMap<QString, QHash<QString, QString>> out;
    for (auto it = m_profileEdits.cbegin(); it != m_profileEdits.cend(); ++it) {
        if (it.key() != QLatin1String("Default") && it.key() != m_currentProfile && m_profiles.contains(it.key())
            && !sameLook(it.value(), m_profiles.value(it.key()))) {
            out.insert(it.key(), it.value());
        }
    }
    if (m_currentProfile != QLatin1String("Default") && m_profiles.contains(m_currentProfile)) {
        const QHash<QString, QString> look = lookValues();
        if (!sameLook(look, m_profiles.value(m_currentProfile))) {
            out.insert(m_currentProfile, look);
        }
    }
    return out;
}

QStringList SettingsDialog::enabledModes() const
{
    QStringList out;
    for (const Choice &c : modes()) {
        if (m_cycleModes.value(c.value) && m_cycleModes.value(c.value)->isChecked()) {
            out << c.value;
        }
    }
    return out;
}

// Like the Model list: the enabled modes, plus the current one if it is not
void SettingsDialog::rebuildModeCombo(const QString &select)
{
    const QSignalBlocker block(m_mode);
    const QStringList enabled = enabledModes();
    m_mode->clear();
    for (const Choice &c : modes()) {
        if (enabled.contains(c.value)) {
            m_mode->addItem(c.label, c.value);
        } else if (c.value == select) {
            m_mode->addItem(c.label + QStringLiteral(" (not enabled)"), c.value);
        }
    }
    const int i = m_mode->findData(select);
    m_mode->setCurrentIndex(i >= 0 ? i : 0);
}

QStringList SettingsDialog::enabledModels() const
{
    QStringList out;
    for (const auto &entry : m_cycleModels) {
        if (entry.second->isChecked()) {
            out << entry.first;
        }
    }
    return out;
}

// The Model list offers the enabled models, plus the current one if it is
// not enabled (chosen with kupscale), so that it is shown as it is.
void SettingsDialog::rebuildModelCombo(const QString &select)
{
    const QSignalBlocker block(m_model);
    const QStringList enabled = enabledModels();
    m_model->clear();
    for (const QString &name : std::as_const(m_models)) {
        if (!enabled.contains(name) && name != select && !m_cycleModels.isEmpty()) {
            continue;
        }
        if (m_model->count() > 0 && familyIndex(name) != familyIndex(m_model->itemData(m_model->count() - 1).toString())) {
            m_model->insertSeparator(m_model->count());
        }
        QString label = name == QLatin1String("none") ? QStringLiteral("None (resize only)") : name;
        if (!enabled.contains(name) && !m_cycleModels.isEmpty()) {
            label += QStringLiteral(" (not enabled)");
        }
        m_model->addItem(label, name);
        if (name != QLatin1String("none")) {
            m_model->setItemData(m_model->count() - 1, modelDescription(name), Qt::ToolTipRole);
        }
    }
    const int i = m_model->findData(select);
    if (i >= 0) {
        m_model->setCurrentIndex(i);
    } else if (!enabled.isEmpty()) {
        m_model->setCurrentIndex(m_model->findData(enabled.first()));
    }
}

void SettingsDialog::load()
{
    m_models.clear();
    QHash<QString, QString> v = effectValues(&m_models);
    if (!m_connected) {
        const KConfigGroup g(KSharedConfig::openConfig(kConfig), QStringLiteral("General"));
        for (auto it = v.begin(); it != v.end(); ++it) {
            it.value() = g.readEntry(it.key(), it.value());
        }
    }
    if (!m_models.contains(v.value(QStringLiteral("Model")))) {
        m_models.append(v.value(QStringLiteral("Model")));
    }
    // grouped by family, the best of each family first
    std::stable_sort(m_models.begin(), m_models.end(), [](const QString &a, const QString &b) {
        return std::pair(familyIndex(a), modelRank(a)) < std::pair(familyIndex(b), modelRank(b));
    });
    m_loaded = v;

    const QSignalBlocker b2(m_preview);
    m_preview->clear();
    m_preview->addItem(QStringLiteral("Automatic"), QStringLiteral("auto"));
    for (const QString &name : std::as_const(m_models)) {
        if (m_preview->count() > 1 && familyIndex(name) != familyIndex(m_preview->itemData(m_preview->count() - 1).toString())) {
            m_preview->insertSeparator(m_preview->count());
        }
        m_preview->addItem(name == QLatin1String("none") ? QStringLiteral("None") : name, name);
    }
    // rebuilt on every load: the installed models may have changed
    m_cycleModels.clear();
    while (QLayoutItem *item = m_cycleModelsGrid->takeAt(0)) {
        delete item->widget();
        delete item;
    }
    for (int r = 0; r < m_cycleModelsGrid->rowCount(); ++r) {
        m_cycleModelsGrid->setRowMinimumHeight(r, 0);
    }
    int row = 0;
    int family = -1;
    for (const QString &name : std::as_const(m_models)) {
        if (familyIndex(name) != family) {
            family = familyIndex(name);
            auto *title = new QLabel(familyTitle(family));
            QFont bold = title->font();
            bold.setBold(true);
            title->setFont(bold);
            if (row > 0) {
                m_cycleModelsGrid->setRowMinimumHeight(row++, title->fontMetrics().height() / 2);
            }
            m_cycleModelsGrid->addWidget(title, row++, 0, 1, 2);
        }
        auto *box = new QCheckBox(name == QLatin1String("none") ? QStringLiteral("none") : name);
        auto *help = new QLabel(modelDescription(name));
        help->setWordWrap(true);
        help->setEnabled(false);
        m_cycleModelsGrid->addWidget(box, row, 0, Qt::AlignTop);
        m_cycleModelsGrid->addWidget(help, row, 1, Qt::AlignTop);
        ++row;
        m_cycleModels.append({name, box});
        connect(box, &QCheckBox::toggled, this, [this, box](bool on) {
            if (!on && enabledModels().isEmpty()) {
                box->setChecked(true); // at least one model stays enabled
                return;
            }
            // unticking the selected model selects the first enabled one
            const QString current = m_model->currentData().toString();
            const QStringList enabled = enabledModels();
            rebuildModelCombo(enabled.contains(current) || on ? current : enabled.first());
            updateState();
        });
    }
    loadValues(v);
    loadProfiles();
    rebuildProfileCombo();
    if (m_currentProfile != QLatin1String("Default")) {
        showLook(m_profileEdits.contains(m_currentProfile) ? m_profileEdits.value(m_currentProfile) : m_profiles.value(m_currentProfile));
    }
    if (m_connected && !savedChanged()) {
        const int row = m_savedList->currentRow();
        const QString group = row >= 0 && row < m_saved.size() ? m_saved[row].group : QString();
        m_saved.clear();
        selectSaved(group);
    }
    for (auto it = m_shortcuts.begin(); it != m_shortcuts.end(); ++it) {
        it->widget->setKeySequence(it->loaded, KKeySequenceWidget::NoValidate);
    }
    refreshWindows();
    updateState();
}

void SettingsDialog::loadValues(const QHash<QString, QString> &v)
{
    const QList<QWidget *> widgets = findChildren<QWidget *>();
    std::vector<QSignalBlocker> blockers;
    blockers.reserve(widgets.size());
    for (QWidget *w : widgets) {
        blockers.emplace_back(w);
    }
    m_pendingMode = v.value(QStringLiteral("Mode")); // the combo is rebuilt once the enabled modes are known
    selectData(m_autoFallback, v.value(QStringLiteral("AutoFallback")));
    m_windowedScale->setValue(v.value(QStringLiteral("WindowedScale")).toDouble());
    m_fillScreen->setChecked(isTrue(v.value(QStringLiteral("FillScreen"))));
    m_sharpPixels->setChecked(isTrue(v.value(QStringLiteral("SharpPixels"))));
    const QString source = v.value(QStringLiteral("Source"));
    static const QRegularExpression size(QStringLiteral("^(\\d+)x(\\d+)$"));
    const auto m = size.match(source);
    if (m.hasMatch()) {
        selectData(m_source, QStringLiteral("custom"));
        m_sourceWidth->setValue(m.captured(1).toInt());
        m_sourceHeight->setValue(m.captured(2).toInt());
    } else {
        selectData(m_source, source);
        m_sourceWidth->setValue(1280);
        m_sourceHeight->setValue(720);
    }
    m_adaptiveSync->setChecked(isTrue(v.value(QStringLiteral("AdaptiveSync"))));
    m_cropLoaded = v.value(QStringLiteral("Crop"));
    if (m_cropLoaded == QLatin1String("auto") || m_cropLoaded == QLatin1String("off")) {
        selectData(m_crop, m_cropLoaded);
        m_cropTop->setValue(20);
    } else {
        selectData(m_crop, QStringLiteral("custom"));
        m_cropTop->setValue(std::max(1, m_cropLoaded.section(QLatin1Char(','), 0, 0).toInt()));
    }
    m_pendingModel = v.value(QStringLiteral("Model")); // the combo is rebuilt once the enabled models are known
    selectData(m_preview, v.value(QStringLiteral("PreviewModel")));
    m_maxStages->setValue(v.value(QStringLiteral("MaxStages")).toInt());
    m_maxFps->setValue(v.value(QStringLiteral("MaxFps")).toInt());
    m_perChannel->setChecked(isTrue(v.value(QStringLiteral("PerChannel"))));
    selectData(m_filter, v.value(QStringLiteral("Filter")));
    m_antiRing->setChecked(isTrue(v.value(QStringLiteral("AntiRing"))));
    m_linearLight->setChecked(isTrue(v.value(QStringLiteral("LinearLight"))));
    selectData(m_crt, v.value(QStringLiteral("Crt")));
    selectData(m_crtCurvature, v.value(QStringLiteral("CrtCurvature")));
    m_crtBrightness->setValue(v.value(QStringLiteral("CrtBrightness")).toInt());
    selectData(m_deband, v.value(QStringLiteral("Deband")));
    m_stats->setChecked(isTrue(v.value(QStringLiteral("Stats"))));
    m_refineBudget->setValue(v.value(QStringLiteral("RefineBudgetMs")).toDouble());
    m_settle->setValue(v.value(QStringLiteral("SettleMs")).toInt());
    m_shotDir->setText(v.value(QStringLiteral("ScreenshotDir")));
    m_shotName->setText(v.value(QStringLiteral("ScreenshotName")));
    selectData(m_shotFormat, v.value(QStringLiteral("ScreenshotFormat")));
    m_shotQuality->setValue(v.value(QStringLiteral("ScreenshotQuality")).toInt());
    m_shotOriginal->setChecked(isTrue(v.value(QStringLiteral("ScreenshotOriginal"))));
    m_shotClipboard->setChecked(isTrue(v.value(QStringLiteral("ScreenshotClipboard"))));
    m_debug->setChecked(isTrue(v.value(QStringLiteral("Debug"))));
    const QStringList cycleModes = v.value(QStringLiteral("CycleModes")).split(QLatin1Char(','), Qt::SkipEmptyParts);
    for (auto it = m_cycleModes.begin(); it != m_cycleModes.end(); ++it) {
        const QSignalBlocker block(it.value());
        it.value()->setChecked(cycleModes.isEmpty() || cycleModes.contains(it.key()));
    }
    rebuildModeCombo(m_pendingMode);
    const QStringList cycleModels = v.value(QStringLiteral("CycleModels")).split(QLatin1Char(','), Qt::SkipEmptyParts);
    for (const auto &entry : std::as_const(m_cycleModels)) {
        const bool all = cycleModels.isEmpty() || cycleModels == QStringList{QStringLiteral("all")};
        const QSignalBlocker block(entry.second);
        entry.second->setChecked(all || cycleModels.contains(entry.first));
    }
    rebuildModelCombo(m_pendingModel);
    const QString logFile = v.value(QStringLiteral("DebugLogFile"));
    m_logToFile->setChecked(!logFile.isEmpty());
    m_logFile->setText(logFile == defaultLogFile() ? QString() : logFile);
}

QHash<QString, QString> SettingsDialog::shownValues() const
{
    QHash<QString, QString> v;
    v[QStringLiteral("Mode")] = m_mode->currentData().toString();
    v[QStringLiteral("AutoFallback")] = m_autoFallback->currentData().toString();
    v[QStringLiteral("WindowedScale")] = QString::number(m_windowedScale->value());
    v[QStringLiteral("FillScreen")] = boolText(m_fillScreen->isChecked());
    v[QStringLiteral("SharpPixels")] = boolText(m_sharpPixels->isChecked());
    const QString source = m_source->currentData().toString();
    v[QStringLiteral("Source")] =
        source == QLatin1String("custom") ? QStringLiteral("%1x%2").arg(m_sourceWidth->value()).arg(m_sourceHeight->value()) : source;
    v[QStringLiteral("AdaptiveSync")] = boolText(m_adaptiveSync->isChecked());
    const QString crop = m_crop->currentData().toString();
    if (crop != QLatin1String("custom")) {
        v[QStringLiteral("Crop")] = crop;
    } else if (m_cropLoaded.count(QLatin1Char(',')) == 3 && m_cropLoaded.section(QLatin1Char(','), 0, 0).toInt() == m_cropTop->value()) {
        v[QStringLiteral("Crop")] = m_cropLoaded; // other edges set with kupscale
    } else {
        v[QStringLiteral("Crop")] = QString::number(m_cropTop->value());
    }
    v[QStringLiteral("Model")] = m_model->currentData().toString();
    v[QStringLiteral("PreviewModel")] = m_preview->currentData().toString();
    v[QStringLiteral("MaxStages")] = QString::number(m_maxStages->value());
    v[QStringLiteral("MaxFps")] = QString::number(m_maxFps->value());
    v[QStringLiteral("PerChannel")] = boolText(m_perChannel->isChecked());
    v[QStringLiteral("Filter")] = m_filter->currentData().toString();
    v[QStringLiteral("AntiRing")] = boolText(m_antiRing->isChecked());
    v[QStringLiteral("LinearLight")] = boolText(m_linearLight->isChecked());
    v[QStringLiteral("Crt")] = m_crt->currentData().toString();
    v[QStringLiteral("CrtCurvature")] = m_crtCurvature->currentData().toString();
    v[QStringLiteral("CrtBrightness")] = QString::number(m_crtBrightness->value());
    v[QStringLiteral("Deband")] = m_deband->currentData().toString();
    v[QStringLiteral("Stats")] = boolText(m_stats->isChecked());
    v[QStringLiteral("RefineBudgetMs")] = QString::number(m_refineBudget->value());
    v[QStringLiteral("SettleMs")] = QString::number(m_settle->value());
    v[QStringLiteral("ScreenshotDir")] = m_shotDir->text().trimmed();
    v[QStringLiteral("ScreenshotName")] = m_shotName->text().trimmed().isEmpty() ? QString::fromLatin1(kupshot::defaultName()) : m_shotName->text();
    v[QStringLiteral("ScreenshotFormat")] = m_shotFormat->currentData().toString();
    v[QStringLiteral("ScreenshotQuality")] = QString::number(m_shotQuality->value());
    v[QStringLiteral("ScreenshotOriginal")] = boolText(m_shotOriginal->isChecked());
    v[QStringLiteral("ScreenshotClipboard")] = boolText(m_shotClipboard->isChecked());
    v[QStringLiteral("Debug")] = boolText(m_debug->isChecked());
    QStringList cycleModes;
    for (const Choice &c : modes()) {
        if (m_cycleModes.value(c.value)->isChecked()) {
            cycleModes << c.value;
        }
    }
    v[QStringLiteral("CycleModes")] = cycleModes.join(QLatin1Char(','));
    QStringList cycleModels;
    for (const auto &entry : m_cycleModels) {
        if (entry.second->isChecked()) {
            cycleModels << entry.first;
        }
    }
    // all checked: stored as "all", so models installed later join the cycle
    v[QStringLiteral("CycleModels")] = cycleModels.size() == m_cycleModels.size() ? QStringLiteral("all") : cycleModels.join(QLatin1Char(','));
    v[QStringLiteral("DebugLogFile")] =
        m_logToFile->isChecked() ? (m_logFile->text().trimmed().isEmpty() ? defaultLogFile() : m_logFile->text().trimmed()) : QString();
    return v;
}

QHash<QString, QString> SettingsDialog::values() const
{
    QHash<QString, QString> v = shownValues();
    if (m_currentProfile != QLatin1String("Default")) {
        // the controls show another profile: the [General] look is the saved
        // one, or its changes not applied yet
        const QHash<QString, QString> def = m_profileEdits.contains(QStringLiteral("Default")) ? m_profileEdits.value(QStringLiteral("Default"))
                                                                                                : m_loaded;
        for (const QString &k : lookKeys()) {
            if (def.contains(k)) {
                v[k] = def.value(k);
            }
        }
    }
    return v;
}

QHash<QString, QString> SettingsDialog::changedValues() const
{
    QHash<QString, QString> changed;
    const QHash<QString, QString> now = values();
    for (auto it = now.cbegin(); it != now.cend(); ++it) {
        const QString before = m_loaded.value(it.key());
        if (it.key() == QLatin1String("CycleModels") || it.key() == QLatin1String("CycleModes")) {
            // the same models in another order (the effect keeps the order it was given)
            QStringList x = it.value().split(QLatin1Char(','), Qt::SkipEmptyParts), y = before.split(QLatin1Char(','), Qt::SkipEmptyParts);
            x.sort();
            y.sort();
            if (x != y) {
                changed.insert(it.key(), it.value());
            }
            continue;
        }
        // numbers compare by value ("2" == "2.0")
        bool a = false, b = false;
        const double x = it.value().toDouble(&a), y = before.toDouble(&b);
        if (a && b ? x != y : it.value() != before) {
            changed.insert(it.key(), it.value());
        }
    }
    return changed;
}

bool SettingsDialog::hasChanges() const
{
    if (!changedValues().isEmpty() || !profileChanges().isEmpty() || savedChanged()) {
        return true;
    }
    for (const ShortcutRow &row : m_shortcuts) {
        if (row.widget->keySequence() != row.loaded) {
            return true;
        }
    }
    return false;
}

bool SettingsDialog::apply(const QString &page)
{
    const auto applies = [&page](const QString &p) {
        return page.isEmpty() || page == p;
    };
    const QHash<QString, QString> now = values();
    if (applies(QStringLiteral("general")) && now.value(QStringLiteral("CycleModes")).isEmpty()) {
        QMessageBox::warning(this, windowTitle(), QStringLiteral("Choose at least one mode for the Next Presentation Mode shortcut."));
        showPage(QStringLiteral("general"));
        return false;
    }
    const bool anyModel = std::any_of(m_cycleModels.cbegin(), m_cycleModels.cend(), [](const auto &entry) {
        return entry.second->isChecked();
    });
    if (applies(QStringLiteral("models")) && !m_cycleModels.isEmpty() && !anyModel) {
        QMessageBox::warning(this, windowTitle(), QStringLiteral("Choose at least one model for the Next Model shortcut."));
        showPage(QStringLiteral("models"));
        return false;
    }
    QHash<QString, QString> changed = changedValues();
    for (auto it = changed.begin(); it != changed.end();) {
        it = applies(pageOf(it.key())) ? std::next(it) : changed.erase(it);
    }
    if (!changed.isEmpty()) {
        if (m_connected) {
            QJsonObject o;
            for (auto it = changed.cbegin(); it != changed.cend(); ++it) {
                o[it.key()] = it.value();
            }
            bool ok = false;
            const QString error = call(QStringLiteral("SetOptions"), {QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact))}, &ok);
            if (!ok || !error.isEmpty()) {
                QMessageBox::warning(this, windowTitle(), QStringLiteral("The settings could not be applied: %1").arg(error));
                return false;
            }
        } else {
            KConfigGroup g(KSharedConfig::openConfig(kConfig), QStringLiteral("General"));
            for (auto it = changed.cbegin(); it != changed.cend(); ++it) {
                g.writeEntry(it.key(), it.value());
            }
            g.syncNow();
        }
    }
    const QMap<QString, QHash<QString, QString>> profiles = applies(QStringLiteral("profiles")) ? profileChanges() : QMap<QString, QHash<QString, QString>>();
    for (auto it = profiles.cbegin(); it != profiles.cend(); ++it) {
        QJsonObject o;
        for (auto v = it.value().cbegin(); v != it.value().cend(); ++v) {
            o[v.key()] = v.value();
        }
        const QString error = call(QStringLiteral("SaveProfile"), {it.key(), QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact))});
        if (!error.isEmpty()) {
            QMessageBox::warning(this, windowTitle(), QStringLiteral("The profile %1 could not be saved: %2").arg(it.key(), error));
            return false;
        }
    }
    if (applies(QStringLiteral("profiles"))) {
        m_profileEdits.clear();
    }
    if (applies(QStringLiteral("saved")) && m_connected && savedChanged() && !applySaved()) {
        return false;
    }
    for (auto it = m_shortcuts.begin(); it != m_shortcuts.end() && applies(QStringLiteral("shortcuts")); ++it) {
        const QKeySequence keys = it->widget->keySequence();
        if (keys != it->loaded) {
            call(QStringLiteral("SetShortcut"), {it.key(), keys.toString(QKeySequence::PortableText)});
            it->loaded = keys;
        }
    }
    if (page.isEmpty()) {
        if (m_connected) {
            load();
        } else {
            m_loaded = values();
            updateState();
        }
        return true;
    }
    // one page: what is shown elsewhere stays as it is
    if (m_connected) {
        const QHash<QString, QString> fresh = effectValues();
        for (auto it = changed.cbegin(); it != changed.cend(); ++it) {
            m_loaded[it.key()] = fresh.value(it.key(), it.value());
        }
        if (!profiles.isEmpty()) {
            loadProfiles();
            rebuildProfileCombo();
        }
    } else {
        for (auto it = changed.cbegin(); it != changed.cend(); ++it) {
            m_loaded[it.key()] = it.value();
        }
    }
    updateState();
    return true;
}

void SettingsDialog::restoreDefaults()
{
    // the page shown only
    const QString page = currentPageKey();
    if (page == QLatin1String("shortcuts")) {
        for (auto it = m_shortcuts.begin(); it != m_shortcuts.end(); ++it) {
            it->widget->setKeySequence(it->defaults, KKeySequenceWidget::NoValidate);
        }
        updateState();
        return;
    }
    QHash<QString, QString> d = builtinDefaults();
    if (!m_models.contains(d.value(QStringLiteral("Model"))) && !m_models.isEmpty()) {
        d[QStringLiteral("Model")] = m_models.value(m_models.size() > 1 ? 1 : 0);
    }
    QHash<QString, QString> v = shownValues();
    for (auto it = d.cbegin(); it != d.cend(); ++it) {
        if (pageOf(it.key()) == page) {
            v[it.key()] = it.value();
        }
    }
    loadValues(v);
    updateState();
}

void SettingsDialog::updateState()
{
    updateModeHelp();
    const QString mode = m_mode->currentData().toString();
    m_autoFallback->setEnabled(mode == QLatin1String("auto"));
    const bool custom = m_source->currentData().toString() == QLatin1String("custom");
    m_sourceWidth->setEnabled(custom);
    m_sourceHeight->setEnabled(custom);
    m_cropTop->setEnabled(m_crop->currentData().toString() == QLatin1String("custom"));
    m_shotQuality->setEnabled(m_shotFormat->currentData().toString() != QLatin1String("png"));
    m_logFile->setEnabled(m_logToFile->isChecked());
    // the CRT look replaces the final resize
    const bool crt = m_crt->currentData().toString() != QLatin1String("off");
    m_sharpPixels->setEnabled(!crt && m_model->currentData().toString() == QLatin1String("none"));
    for (QWidget *w : {static_cast<QWidget *>(m_filter), static_cast<QWidget *>(m_antiRing), static_cast<QWidget *>(m_linearLight)}) {
        w->setEnabled(!crt);
    }
    m_crtCurvature->setEnabled(crt);
    m_crtBrightness->setEnabled(crt);
    // full-colour models have nothing to sharpen per channel
    const QString model = m_model->currentData().toString();
    m_perChannel->setEnabled(model != QLatin1String("none") && modelColour(model) != QLatin1String("rgb"));
    updateScreenshotExample();
    const QString page = currentPageKey();
    button(QDialogButtonBox::Apply)->setEnabled(pageHasChanges(page));
    button(QDialogButtonBox::RestoreDefaults)->setEnabled(page != QLatin1String("saved") && page != QLatin1String("windows"));
}

void SettingsDialog::updateModeHelp()
{
    const QString mode = m_mode->currentData().toString();
    for (const Choice &c : modes()) {
        if (c.value == mode) {
            m_modeHelp->setText(c.help);
        }
    }
}

void SettingsDialog::updateScreenshotExample()
{
    kupshot::Info info;
    info.title = QStringLiteral("Hello, world.");
    info.windowClass = QStringLiteral("hello.exe");
    info.model = m_model->currentData().toString();
    info.mode = QStringLiteral("fullscreen");
    info.image = QSize(2880, 2160);
    info.game = QSize(800, 600);
    info.time = QDateTime::currentDateTime();
    const QString dir = kupshot::expandDirectory(m_shotDir->text(), info);
    const QString name = m_shotName->text().trimmed().isEmpty() ? QString::fromLatin1(kupshot::defaultName()) : m_shotName->text();
    m_shotExample->setText(QStringLiteral("Example: %1/%2.%3").arg(dir, kupshot::expand(name, info, 1), m_shotFormat->currentData().toString()));
}

// ---------------------------------------------------------------- windows

QString SettingsDialog::selectedWindow() const
{
    const auto items = m_windows->selectedItems();
    return items.isEmpty() ? QString() : items.first()->data(0, Qt::UserRole).toString();
}

bool SettingsDialog::selectedUpscaled() const
{
    const auto items = m_windows->selectedItems();
    return !items.isEmpty() && items.first()->data(1, Qt::UserRole).toBool();
}

void SettingsDialog::updateWindowButtons()
{
    const bool selected = !selectedWindow().isEmpty();
    const bool upscaled = selectedUpscaled();
    m_upscaleButton->setEnabled(selected && !upscaled);
    m_stopButton->setEnabled(upscaled);
    m_shotButton->setEnabled(upscaled);
    updateWindowPanel();
}

void SettingsDialog::updateWindowPanel()
{
    const QString id = selectedWindow();
    const QJsonObject w = m_windowData.value(id);
    m_windowPanelLoading = true;
    const bool saved = w.contains(QStringLiteral("saved"));
    m_windowSave->setEnabled(!id.isEmpty());
    m_windowSave->setToolTip(saved ? QStringLiteral("Saved as \"%1\": show its saved settings").arg(w.value(QStringLiteral("savedName")).toString())
                                   : QStringLiteral("Remember its profile, mode and more, used every time it opens"));
    const bool upscaled = w.value(QStringLiteral("upscaled")).toBool();
    QString profile = upscaled ? w.value(QStringLiteral("status")).toObject().value(QStringLiteral("profile")).toString()
                               : m_chosenProfile.value(id, w.value(QStringLiteral("profile")).toString());
    // refreshed every second: left alone while its list is open or unchanged
    if (!m_windowProfile->view()->isVisible()) {
        QStringList names{QStringLiteral("Default")};
        for (auto it = m_profiles.cbegin(); it != m_profiles.cend(); ++it) {
            if (it.key() != QLatin1String("Default")) {
                names << it.key();
            }
        }
        QStringList shown;
        for (int i = 0; i < m_windowProfile->count(); ++i) {
            shown << m_windowProfile->itemData(i).toString();
        }
        if (shown != names) {
            m_windowProfile->clear();
            for (const QString &n : std::as_const(names)) {
                m_windowProfile->addItem(n, n);
            }
        }
        const int i = std::max(0, m_windowProfile->findData(profile));
        if (m_windowProfile->currentIndex() != i) {
            m_windowProfile->setCurrentIndex(i);
        }
    }
    m_windowProfile->setEnabled(!id.isEmpty());
    const QString mode = upscaled ? w.value(QStringLiteral("status")).toObject().value(QStringLiteral("mode")).toString()
                                  : m_chosenMode.value(id, w.value(QStringLiteral("mode")).toString());
    if (!m_windowMode->view()->isVisible()) {
        const int i = std::max(0, m_windowMode->findData(mode));
        if (m_windowMode->currentIndex() != i) {
            m_windowMode->setCurrentIndex(i);
        }
    }
    m_windowMode->setEnabled(!id.isEmpty());
    m_windowPanelLoading = false;
}

QString SettingsDialog::attachOptions() const
{
    QStringList options;
    const QString id = selectedWindow();
    // the profile only when chosen here: else its saved one
    const QString profile = m_windowProfile->currentData().toString();
    if (!profile.isEmpty() && profile != m_windowData.value(id).value(QStringLiteral("profile")).toString()) {
        options << QStringLiteral("Profile=") + profile;
    }
    const QString mode = m_windowMode->currentData().toString();
    if (!mode.isEmpty() && mode != m_windowData.value(id).value(QStringLiteral("mode")).toString()) {
        options << QStringLiteral("Mode=") + mode;
    }
    return options.join(QLatin1Char(';'));
}

void SettingsDialog::refreshWindows()
{
    QJsonArray windows;
    if (m_connected) {
        bool ok = false;
        const QString list = call(QStringLiteral("Windows"), {}, &ok);
        if (ok) {
            windows = QJsonDocument::fromJson(list.toUtf8()).array();
        }
    }
    m_windows->setUpdatesEnabled(false);
    // Moving rows makes Qt select a neighbour: remember the selected window
    // and select it again afterwards.
    const QString selectedId = selectedWindow();
    const QSignalBlocker blockSelection(m_windows->selectionModel());
    // Rows are updated in place, so the selection and scroll position stay.
    QHash<QString, QTreeWidgetItem *> rows;
    for (int i = 0; i < m_windows->topLevelItemCount(); ++i) {
        rows.insert(m_windows->topLevelItem(i)->data(0, Qt::UserRole).toString(), m_windows->topLevelItem(i));
    }
    // upscaled windows first, then the others in stacking order (top first)
    QList<QJsonObject> ordered;
    for (const QJsonValue &v : std::as_const(windows)) {
        if (v.toObject().value(QStringLiteral("upscaled")).toBool()) {
            ordered.append(v.toObject());
        }
    }
    for (const QJsonValue &v : std::as_const(windows)) {
        if (!v.toObject().value(QStringLiteral("upscaled")).toBool()) {
            ordered.append(v.toObject());
        }
    }
    QSet<QString> seen;
    int index = 0;
    bool anyUpscaled = false;
    for (const QJsonObject &w : std::as_const(ordered)) {
        const QString id = w.value(QStringLiteral("id")).toString();
        seen.insert(id);
        m_windowData.insert(id, w);
        QTreeWidgetItem *item = rows.value(id);
        if (!item) {
            item = new QTreeWidgetItem;
            item->setData(0, Qt::UserRole, id);
        }
        if (m_windows->indexOfTopLevelItem(item) != index) {
            if (m_windows->indexOfTopLevelItem(item) >= 0) {
                m_windows->takeTopLevelItem(m_windows->indexOfTopLevelItem(item));
            }
            m_windows->insertTopLevelItem(index, item);
        }
        ++index;
        const bool upscaled = w.value(QStringLiteral("upscaled")).toBool();
        anyUpscaled = anyUpscaled || upscaled;
        item->setData(1, Qt::UserRole, upscaled);
        if (!m_icons.contains(id)) {
            // fetched once per window: the icon the window itself provides
            QIcon icon;
            QDBusMessage msg = QDBusMessage::createMethodCall(kService, kPath, kInterface, QStringLiteral("WindowIcon"));
            msg << id << int(m_windows->iconSize().height() > 0 ? m_windows->iconSize().height() * 2 : 32);
            const QDBusReply<QByteArray> png = QDBusConnection::sessionBus().call(msg, QDBus::Block, 2000);
            QPixmap pixmap;
            if (png.isValid() && pixmap.loadFromData(png.value(), "PNG")) {
                icon = QIcon(pixmap);
            } else {
                icon = QIcon::fromTheme(QStringLiteral("application-x-executable"));
            }
            m_icons.insert(id, icon);
        }
        item->setIcon(0, m_icons.value(id));
        QString caption = w.value(QStringLiteral("caption")).toString();
        if (caption.isEmpty()) {
            caption = w.value(QStringLiteral("class")).toString();
        }
        item->setText(0, w.contains(QStringLiteral("saved")) ? QStringLiteral("★ ") + caption : caption);
        item->setToolTip(0, QStringLiteral("%1 (process %2)").arg(w.value(QStringLiteral("class")).toString()).arg(w.value(QStringLiteral("pid")).toInt()));
        QFont font = item->font(0);
        font.setBold(upscaled);
        item->setFont(0, font);
        if (!upscaled) {
            item->setText(1, w.value(QStringLiteral("minimized")).toBool() ? QStringLiteral("minimized") : QString());
            for (int c = 2; c < 9; ++c) {
                item->setText(c, QString());
            }
            continue;
        }
        const QJsonObject t = w.value(QStringLiteral("status")).toObject();
        const QString mode = t.value(QStringLiteral("mode")).toString();
        const QString resolved = t.value(QStringLiteral("resolvedMode")).toString();
        const QString error = t.value(QStringLiteral("error")).toString();
        item->setText(1, error.isEmpty() ? QStringLiteral("on") : QStringLiteral("error"));
        item->setIcon(1, error.isEmpty() ? QIcon::fromTheme(QStringLiteral("dialog-ok-apply")) : QIcon::fromTheme(QStringLiteral("dialog-warning")));
        item->setToolTip(1, error);
        const QJsonObject session = t.value(QStringLiteral("session")).toObject();
        const auto star = [&session](const QString &key) {
            return session.contains(key) ? QStringLiteral("*") : QString();
        };
        item->setText(2, t.value(QStringLiteral("profile")).toString() + star(QStringLiteral("Profile")));
        item->setText(3, (mode == resolved ? mode : QStringLiteral("%1 (%2)").arg(mode, resolved)) + star(QStringLiteral("Mode")));
        item->setText(4, t.value(QStringLiteral("model")).toString() + star(QStringLiteral("Model")));
        item->setText(5, QString(t.value(QStringLiteral("input")).toString()).replace(QLatin1Char('x'), QStringLiteral(" × ")));
        item->setText(6, QString(t.value(QStringLiteral("output")).toString()).replace(QLatin1Char('x'), QStringLiteral(" × ")));
        item->setText(7, QString::number(t.value(QStringLiteral("stages")).toInt()));
        item->setText(8, QStringLiteral("%1 ms").arg(t.value(QStringLiteral("estimatedFullFrameMs")).toDouble(), 0, 'f', 1));
    }
    for (auto it = rows.cbegin(); it != rows.cend(); ++it) {
        if (!seen.contains(it.key())) {
            delete it.value();
        }
    }
    for (int i = 0; i < m_windows->topLevelItemCount(); ++i) {
        if (!m_windows->topLevelItem(i)->data(1, Qt::UserRole).toBool()) {
            m_windows->topLevelItem(i)->setIcon(1, QIcon());
        }
    }
    QTreeWidgetItem *keep = nullptr;
    for (int i = 0; i < m_windows->topLevelItemCount(); ++i) {
        if (m_windows->topLevelItem(i)->data(0, Qt::UserRole).toString() == selectedId) {
            keep = m_windows->topLevelItem(i);
        }
    }
    if (!keep && m_windows->topLevelItemCount() > 0) {
        keep = m_windows->topLevelItem(0); // the selected window closed
    }
    if (keep) {
        m_windows->setCurrentItem(keep);
        m_windows->clearSelection();
        keep->setSelected(true);
    }
    m_windows->setUpdatesEnabled(true);
    m_noWindows->setText(m_connected ? QStringLiteral("No open windows.")
                                     : QStringLiteral("Open windows are listed here while the effect is running."));
    m_noWindows->setVisible(m_windows->topLevelItemCount() == 0);
    m_stopAllButton->setEnabled(anyUpscaled);
    updateWindowButtons();
}

// ---------------------------------------------------------------- saved windows

namespace
{
const QStringList &savedFields()
{
    static const QStringList f{QStringLiteral("name"),    QStringLiteral("executable"), QStringLiteral("class"),
                               QStringLiteral("caption"), QStringLiteral("autoEnable"), QStringLiteral("profile"),
                               QStringLiteral("mode"),    QStringLiteral("crop"),       QStringLiteral("source"),
                               QStringLiteral("autoFallback"), QStringLiteral("windowedScale"), QStringLiteral("fillScreen")};
    return f;
}
}

QWidget *SettingsDialog::createSavedPage()
{
    auto *page = new QWidget(this);
    auto *layout = new QHBoxLayout(page);

    auto *left = new QVBoxLayout;
    m_savedList = new QListWidget(page);
    m_savedList->setMinimumWidth(page->fontMetrics().averageCharWidth() * 30);
    left->addWidget(m_savedList, 1);
    auto *buttons = new QHBoxLayout;
    m_savedAdd = new QPushButton(QIcon::fromTheme(QStringLiteral("list-add")), QStringLiteral("Add"), page);
    m_savedAddMenu = new QMenu(m_savedAdd);
    m_savedAdd->setMenu(m_savedAddMenu);
    m_savedForget = new QPushButton(QIcon::fromTheme(QStringLiteral("edit-delete")), QStringLiteral("Forget"), page);
    buttons->addWidget(m_savedAdd);
    buttons->addWidget(m_savedForget);
    buttons->addStretch();
    left->addLayout(buttons);
    layout->addLayout(left, 2);

    auto *right = new QVBoxLayout;
    m_savedEmpty = hintLabel(QStringLiteral("Windows saved here get their settings every time they open: a profile, a mode and more. "
                                            "Add one from the open windows with Add, or with Save Window on the Windows page."),
                             page);
    right->addWidget(m_savedEmpty);
    m_savedForm = new QWidget(page);
    auto *form = new QFormLayout(m_savedForm);
    form->setContentsMargins(0, 0, 0, 0);
    m_savedName = new QLineEdit(m_savedForm);
    form->addRow(QStringLiteral("Name:"), m_savedName);
    m_savedExe = new QLineEdit(m_savedForm);
    m_savedExe->setPlaceholderText(QStringLiteral("any"));
    m_savedExe->setToolTip(QStringLiteral("A regular expression matched against the program's command line, e.g. Game\\.exe"));
    form->addRow(QStringLiteral("Program:"), m_savedExe);
    m_savedClass = new QLineEdit(m_savedForm);
    m_savedClass->setPlaceholderText(QStringLiteral("any"));
    m_savedClass->setToolTip(QStringLiteral("A regular expression matched against the window class"));
    form->addRow(QStringLiteral("Window class:"), m_savedClass);
    m_savedCaption = new QLineEdit(m_savedForm);
    m_savedCaption->setPlaceholderText(QStringLiteral("any"));
    m_savedCaption->setToolTip(QStringLiteral("A regular expression matched against the window title"));
    form->addRow(QStringLiteral("Title:"), m_savedCaption);
    m_savedState = hintLabel(QString(), m_savedForm);
    form->addRow(QString(), m_savedState);
    m_savedAuto = new QCheckBox(QStringLiteral("Upscale as soon as it opens"), m_savedForm);
    form->addRow(QString(), m_savedAuto);
    m_savedProfile = new QComboBox(m_savedForm);
    m_savedProfile->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    form->addRow(QStringLiteral("Profile:"), m_savedProfile);
    m_savedMode = new QComboBox(m_savedForm);
    m_savedMode->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    form->addRow(QStringLiteral("Mode:"), m_savedMode);
    m_savedFallback = new QComboBox(m_savedForm);
    m_savedFallback->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    m_savedFallback->setToolTip(QStringLiteral("What the automatic mode uses for a game that runs in a window."));
    form->addRow(QStringLiteral("Automatic mode, games in a window:"), m_savedFallback);
    m_savedScaleChoice = new QComboBox(m_savedForm);
    m_savedScaleChoice->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    m_savedScale = new QDoubleSpinBox(m_savedForm);
    m_savedScale->setRange(0.25, 8.0);
    m_savedScale->setSingleStep(0.25);
    m_savedScale->setDecimals(2);
    m_savedScale->setValue(2.0);
    m_savedScale->setSuffix(QStringLiteral("×"));
    auto *scaleRow = new QHBoxLayout;
    scaleRow->addWidget(m_savedScaleChoice);
    scaleRow->addWidget(m_savedScale);
    scaleRow->addStretch();
    m_savedScaleChoice->setToolTip(QStringLiteral("How many times bigger windowed mode draws the game. In framed mode, only the window's first size."));
    form->addRow(QStringLiteral("Windowed scale:"), scaleRow);
    m_savedFill = new QComboBox(m_savedForm);
    m_savedFill->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    m_savedFill->setToolTip(QStringLiteral("On: the game is shown as big as the screen allows. Off: only the model's own 2× upscale, "
                                           "the rest of the screen stays black."));
    form->addRow(QStringLiteral("Fullscreen, fill the screen:"), m_savedFill);
    m_savedCrop = new QComboBox(m_savedForm);
    m_savedCrop->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    m_savedCropTop = new QSpinBox(m_savedForm);
    m_savedCropTop->setRange(1, 400);
    m_savedCropTop->setValue(20);
    m_savedCropTop->setSuffix(QStringLiteral(" px"));
    m_savedCropTop->setToolTip(QStringLiteral("Pixels left out from the top edge of the window, its menu bar and borders included"));
    auto *cropRow = new QHBoxLayout;
    cropRow->addWidget(m_savedCrop);
    cropRow->addWidget(m_savedCropTop);
    cropRow->addStretch();
    form->addRow(QStringLiteral("Window edges:"), cropRow);
    m_savedSource = new QComboBox(m_savedForm);
    m_savedSource->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    m_savedWidth = new QSpinBox(m_savedForm);
    m_savedWidth->setRange(16, 7680);
    m_savedWidth->setValue(1280);
    m_savedHeight = new QSpinBox(m_savedForm);
    m_savedHeight->setRange(16, 4320);
    m_savedHeight->setValue(720);
    auto *sourceRow = new QHBoxLayout;
    sourceRow->addWidget(m_savedSource);
    sourceRow->addWidget(m_savedWidth);
    sourceRow->addWidget(new QLabel(QStringLiteral("×"), m_savedForm));
    sourceRow->addWidget(m_savedHeight);
    sourceRow->addStretch();
    form->addRow(QStringLiteral("Game resolution:"), sourceRow);
    right->addWidget(m_savedForm);
    right->addStretch();
    layout->addLayout(right, 3);

    connect(m_savedList, &QListWidget::currentRowChanged, this, &SettingsDialog::showSaved);
    for (QLineEdit *e : {m_savedName, m_savedExe, m_savedClass, m_savedCaption}) {
        connect(e, &QLineEdit::textChanged, this, &SettingsDialog::storeSaved);
    }
    connect(m_savedAuto, &QCheckBox::toggled, this, &SettingsDialog::storeSaved);
    for (QComboBox *c : {m_savedProfile, m_savedMode, m_savedCrop, m_savedSource, m_savedFallback, m_savedScaleChoice, m_savedFill}) {
        connect(c, &QComboBox::currentIndexChanged, this, &SettingsDialog::storeSaved);
    }
    connect(m_savedScale, &QDoubleSpinBox::valueChanged, this, &SettingsDialog::storeSaved);
    for (QSpinBox *b : {m_savedCropTop, m_savedWidth, m_savedHeight}) {
        connect(b, &QSpinBox::valueChanged, this, &SettingsDialog::storeSaved);
    }
    connect(m_savedAddMenu, &QMenu::aboutToShow, this, [this]() {
        m_savedAddMenu->clear();
        const QJsonArray windows = QJsonDocument::fromJson(call(QStringLiteral("Windows")).toUtf8()).array();
        for (const QJsonValue &v : windows) {
            const QJsonObject w = v.toObject();
            QString caption = w.value(QStringLiteral("caption")).toString();
            if (caption.isEmpty()) {
                caption = w.value(QStringLiteral("class")).toString();
            }
            QAction *a = m_savedAddMenu->addAction(m_icons.value(w.value(QStringLiteral("id")).toString()), caption);
            if (w.contains(QStringLiteral("saved"))) {
                a->setText(QStringLiteral("%1 (saved as %2)").arg(caption, w.value(QStringLiteral("savedName")).toString()));
            }
            connect(a, &QAction::triggered, this, [this, id = w.value(QStringLiteral("id")).toString()]() {
                addSavedFromWindow(id, false);
            });
        }
        if (!windows.isEmpty()) {
            m_savedAddMenu->addSeparator();
        }
        connect(m_savedAddMenu->addAction(QStringLiteral("Empty, filled in by hand")), &QAction::triggered, this, [this]() {
            SavedEntry e;
            e.v.insert(QStringLiteral("name"), QStringLiteral("New window"));
            m_saved.append(e);
            loadSaved();
            m_savedList->setCurrentRow(m_saved.size() - 1);
            m_savedName->setFocus();
            m_savedName->selectAll();
        });
    });
    connect(m_savedForget, &QPushButton::clicked, this, [this]() {
        const int row = m_savedList->currentRow();
        if (row < 0 || row >= m_saved.size() || m_saved[row].locked) {
            return;
        }
        if (!m_saved[row].group.isEmpty()) {
            m_savedForgotten << m_saved[row].group;
        }
        m_saved.removeAt(row);
        loadSaved();
        m_savedList->setCurrentRow(std::min(row, int(m_saved.size()) - 1));
        updateState();
    });
    return page;
}

// Fills the list from m_saved; with an empty m_saved and no edits, from the effect.
void SettingsDialog::loadSaved()
{
    m_savedLoading = true;
    const int row = m_savedList->currentRow();
    m_savedList->clear();
    for (const SavedEntry &e : std::as_const(m_saved)) {
        QString text = e.v.value(QStringLiteral("name"));
        if (text.isEmpty()) {
            text = QStringLiteral("(no name)");
        }
        auto *item = new QListWidgetItem(text, m_savedList);
        if (e.locked) {
            item->setIcon(QIcon::fromTheme(QStringLiteral("object-locked")));
            item->setToolTip(QStringLiteral("Written by hand in the config file (%1)").arg(e.group));
        }
    }
    m_savedEmpty->setVisible(m_saved.isEmpty());
    m_savedForm->setVisible(!m_saved.isEmpty());
    m_savedLoading = false;
    if (!m_saved.isEmpty()) {
        m_savedList->setCurrentRow(std::clamp(row, 0, int(m_saved.size()) - 1));
        showSaved(m_savedList->currentRow());
    }
    m_savedForget->setEnabled(!m_saved.isEmpty());
}

void SettingsDialog::fillSavedChoices()
{
    const QHash<QString, QString> def = values();
    const auto label = [](const QList<Choice> &list, const QString &value) {
        for (const Choice &c : list) {
            if (c.value == value) {
                return c.label;
            }
        }
        return value;
    };
    m_savedProfile->clear();
    m_savedProfile->addItem(QStringLiteral("Default"), QString());
    for (auto it = m_profiles.cbegin(); it != m_profiles.cend(); ++it) {
        if (it.key() != QLatin1String("Default")) {
            m_savedProfile->addItem(it.key(), it.key());
        }
    }
    m_savedMode->clear();
    m_savedMode->addItem(QStringLiteral("Default (%1)").arg(label(modes(), def.value(QStringLiteral("Mode")))), QString());
    for (const Choice &c : modes()) {
        m_savedMode->addItem(c.label, c.value);
    }
    m_savedFallback->clear();
    m_savedFallback->addItem(QStringLiteral("Default (%1)").arg(label(modes(), def.value(QStringLiteral("AutoFallback")))), QString());
    for (const Choice &c : modes()) {
        if (c.value != QLatin1String("auto") && c.value != QLatin1String("surface")) {
            m_savedFallback->addItem(c.label, c.value);
        }
    }
    const double defScale = def.value(QStringLiteral("WindowedScale")).toDouble();
    m_savedScaleChoice->clear();
    m_savedScaleChoice->addItem(defScale > 0 ? QStringLiteral("Default (%1×)").arg(QLocale().toString(defScale, 'f', 2))
                                             : QStringLiteral("Default (largest whole number)"),
                                QString());
    m_savedScaleChoice->addItem(QStringLiteral("Largest whole number that fits"), QStringLiteral("0"));
    m_savedScaleChoice->addItem(QStringLiteral("Custom"), QStringLiteral("custom"));
    m_savedFill->clear();
    m_savedFill->addItem(isTrue(def.value(QStringLiteral("FillScreen"))) ? QStringLiteral("Default (on)") : QStringLiteral("Default (off)"),
                         QString());
    m_savedFill->addItem(QStringLiteral("On"), QStringLiteral("true"));
    m_savedFill->addItem(QStringLiteral("Off"), QStringLiteral("false"));
    m_savedCrop->clear();
    m_savedCrop->addItem(QStringLiteral("Default"), QString());
    m_savedCrop->addItem(QStringLiteral("Keep the whole window"), QStringLiteral("off"));
    m_savedCrop->addItem(QStringLiteral("Remove menu and title bars (automatic)"), QStringLiteral("auto"));
    m_savedCrop->addItem(QStringLiteral("Remove at the top:"), QStringLiteral("custom"));
    m_savedSource->clear();
    m_savedSource->addItem(QStringLiteral("Default"), QString());
    m_savedSource->addItem(QStringLiteral("Detect automatically"), QStringLiteral("auto"));
    m_savedSource->addItem(QStringLiteral("Use the whole window"), QStringLiteral("full"));
    m_savedSource->addItem(QStringLiteral("Custom"), QStringLiteral("custom"));
}

void SettingsDialog::showSaved(int row)
{
    if (m_savedLoading || row < 0 || row >= m_saved.size()) {
        return;
    }
    m_savedLoading = true;
    const SavedEntry &e = m_saved[row];
    fillSavedChoices();
    m_savedName->setText(e.v.value(QStringLiteral("name")));
    m_savedExe->setText(e.v.value(QStringLiteral("executable")));
    m_savedClass->setText(e.v.value(QStringLiteral("class")));
    m_savedCaption->setText(e.v.value(QStringLiteral("caption")));
    m_savedAuto->setChecked(isTrue(e.v.value(QStringLiteral("autoEnable"))));
    const auto select = [](QComboBox *c, const QString &value, const QString &custom) {
        int i = c->findData(value);
        if (i < 0) {
            c->addItem(custom.arg(value), value); // a value set by hand
            i = c->count() - 1;
        }
        c->setCurrentIndex(i);
    };
    select(m_savedProfile, e.v.value(QStringLiteral("profile")) == QLatin1String("Default") ? QString() : e.v.value(QStringLiteral("profile")),
           QStringLiteral("%1 (missing)"));
    select(m_savedMode, e.v.value(QStringLiteral("mode")), QStringLiteral("%1"));
    select(m_savedFallback, e.v.value(QStringLiteral("autoFallback")), QStringLiteral("%1"));
    const QString scale = e.v.value(QStringLiteral("windowedScale"));
    if (scale.isEmpty() || scale.toDouble() <= 0) {
        m_savedScaleChoice->setCurrentIndex(scale.isEmpty() ? 0 : 1);
    } else {
        m_savedScaleChoice->setCurrentIndex(2);
        m_savedScale->setValue(scale.toDouble());
    }
    const QString fill = e.v.value(QStringLiteral("fillScreen"));
    m_savedFill->setCurrentIndex(fill.isEmpty() ? 0 : isTrue(fill) ? 1 : 2);
    // a number: leave out that many pixels at the top; four (set by hand) stay as they are
    const QString crop = e.v.value(QStringLiteral("crop"));
    bool topOnly = false;
    const int top = crop.toInt(&topOnly);
    if (topOnly) {
        m_savedCrop->setCurrentIndex(m_savedCrop->findData(QStringLiteral("custom")));
        m_savedCropTop->setValue(top);
    } else {
        select(m_savedCrop, crop, QStringLiteral("Leave out: %1 px"));
    }
    static const QRegularExpression sizeRe(QStringLiteral("^(\\d+)x(\\d+)$"));
    const QString source = e.v.value(QStringLiteral("source"));
    if (const QRegularExpressionMatch m = sizeRe.match(source); m.hasMatch()) {
        m_savedSource->setCurrentIndex(m_savedSource->findData(QStringLiteral("custom")));
        m_savedWidth->setValue(m.captured(1).toInt());
        m_savedHeight->setValue(m.captured(2).toInt());
    } else {
        select(m_savedSource, source, QStringLiteral("%1"));
    }
    QString state;
    if (e.locked) {
        state = QStringLiteral("Written by hand in the config file (group %1): change it there.").arg(e.group);
        if (!e.other.isEmpty()) {
            state += QStringLiteral(" It also sets: %1").arg(e.other);
        }
    } else if (e.group.isEmpty()) {
        state = QStringLiteral("New: saved when you apply.");
    } else if (e.running) {
        state = QStringLiteral("Matches a window that is open now.");
    } else {
        state = QStringLiteral("No open window matches it now.");
    }
    m_savedState->setText(state);
    m_savedForm->setEnabled(true);
    for (QWidget *w : std::initializer_list<QWidget *>{m_savedName, m_savedExe, m_savedClass, m_savedCaption, m_savedAuto, m_savedProfile,
                                                       m_savedMode, m_savedCrop, m_savedSource, m_savedFallback, m_savedScaleChoice,
                                                       m_savedFill}) {
        w->setEnabled(!e.locked);
    }
    m_savedScale->setEnabled(!e.locked && m_savedScaleChoice->currentData().toString() == QLatin1String("custom"));
    m_savedCropTop->setEnabled(!e.locked && m_savedCrop->currentData().toString() == QLatin1String("custom"));
    m_savedWidth->setEnabled(!e.locked && m_savedSource->currentData().toString() == QLatin1String("custom"));
    m_savedHeight->setEnabled(m_savedWidth->isEnabled());
    m_savedForget->setEnabled(!e.locked);
    m_savedLoading = false;
}

void SettingsDialog::storeSaved()
{
    const int row = m_savedList->currentRow();
    if (m_savedLoading || row < 0 || row >= m_saved.size() || m_saved[row].locked) {
        return;
    }
    QHash<QString, QString> &v = m_saved[row].v;
    const auto set = [&v](const QString &key, const QString &value) {
        if (value.isEmpty()) {
            v.remove(key);
        } else {
            v.insert(key, value);
        }
    };
    set(QStringLiteral("name"), m_savedName->text().trimmed());
    set(QStringLiteral("executable"), m_savedExe->text().trimmed());
    set(QStringLiteral("class"), m_savedClass->text().trimmed());
    set(QStringLiteral("caption"), m_savedCaption->text().trimmed());
    set(QStringLiteral("autoEnable"), m_savedAuto->isChecked() ? QStringLiteral("true") : QString());
    set(QStringLiteral("profile"), m_savedProfile->currentData().toString());
    set(QStringLiteral("mode"), m_savedMode->currentData().toString());
    const bool customCrop = m_savedCrop->currentData().toString() == QLatin1String("custom");
    const bool customSource = m_savedSource->currentData().toString() == QLatin1String("custom");
    set(QStringLiteral("crop"), customCrop ? QString::number(m_savedCropTop->value()) : m_savedCrop->currentData().toString());
    set(QStringLiteral("source"), customSource ? QStringLiteral("%1x%2").arg(m_savedWidth->value()).arg(m_savedHeight->value())
                                               : m_savedSource->currentData().toString());
    const QString scaleChoice = m_savedScaleChoice->currentData().toString();
    set(QStringLiteral("windowedScale"),
        scaleChoice == QLatin1String("custom") ? QString::number(m_savedScale->value()) : scaleChoice);
    m_savedScale->setEnabled(scaleChoice == QLatin1String("custom"));
    set(QStringLiteral("autoFallback"), m_savedFallback->currentData().toString());
    set(QStringLiteral("fillScreen"), m_savedFill->currentData().toString());
    m_savedCropTop->setEnabled(customCrop);
    m_savedWidth->setEnabled(customSource);
    m_savedHeight->setEnabled(customSource);
    if (QListWidgetItem *item = m_savedList->item(row)) {
        item->setText(v.value(QStringLiteral("name"), QStringLiteral("(no name)")));
    }
    updateState();
}

bool SettingsDialog::savedChanged() const
{
    return !m_savedForgotten.isEmpty() || m_saved != m_savedLoaded;
}

bool SettingsDialog::applySaved()
{
    for (const QString &group : std::as_const(m_savedForgotten)) {
        call(QStringLiteral("ForgetWindow"), {group});
    }
    m_savedForgotten.clear();
    QString select;
    const int row = m_savedList->currentRow();
    for (int i = 0; i < m_saved.size(); ++i) {
        SavedEntry &e = m_saved[i];
        if (e.locked) {
            continue;
        }
        const bool changed = e.group.isEmpty() || !m_savedLoaded.contains(e);
        if (!changed) {
            continue;
        }
        QJsonObject o;
        for (const QString &f : savedFields()) {
            if (e.v.contains(f)) {
                o[f] = e.v.value(f);
            }
        }
        const QString r = call(QStringLiteral("SaveWindow"), {e.group, QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact))});
        if (r.startsWith(QLatin1String("error: ")) || r.isEmpty()) {
            showPage(QStringLiteral("saved"));
            m_savedList->setCurrentRow(i);
            QMessageBox::warning(this, windowTitle(), QStringLiteral("\"%1\" could not be saved: %2")
                                                          .arg(e.v.value(QStringLiteral("name")), r.isEmpty() ? QStringLiteral("no answer") : r.mid(7)));
            return false;
        }
        e.group = r;
        if (i == row) {
            select = r;
        }
    }
    m_saved.clear(); // reloaded from the effect
    if (!select.isEmpty()) {
        selectSaved(select);
    }
    return true;
}

void SettingsDialog::selectSaved(const QString &group)
{
    if (m_saved.isEmpty() || savedChanged() == false) {
        // fresh from the effect
        m_saved.clear();
        m_savedLoaded.clear();
        const QJsonArray list = QJsonDocument::fromJson(call(QStringLiteral("SavedWindows")).toUtf8()).array();
        for (const QJsonValue &v : list) {
            const QJsonObject o = v.toObject();
            SavedEntry e;
            e.group = o.value(QStringLiteral("group")).toString();
            e.locked = o.value(QStringLiteral("locked")).toBool();
            e.running = o.value(QStringLiteral("running")).toBool();
            for (const QString &f : savedFields()) {
                const QJsonValue x = o.value(f);
                const QString value = x.isBool() ? (x.toBool() ? QStringLiteral("true") : QString()) : x.toString();
                if (!value.isEmpty()) {
                    e.v.insert(f, value);
                }
            }
            const QJsonObject other = o.value(QStringLiteral("other")).toObject();
            QStringList parts;
            for (auto it = other.constBegin(); it != other.constEnd(); ++it) {
                parts << QStringLiteral("%1=%2").arg(it.key(), it.value().toString());
            }
            e.other = parts.join(QStringLiteral(", "));
            m_saved.append(e);
        }
        m_savedLoaded = m_saved;
    }
    loadSaved();
    for (int i = 0; i < m_saved.size(); ++i) {
        if (m_saved[i].group == group) {
            m_savedList->setCurrentRow(i);
        }
    }
}

void SettingsDialog::addSavedFromWindow(const QString &window, bool show)
{
    const QJsonObject p = QJsonDocument::fromJson(call(QStringLiteral("SavePatterns"), {window}).toUtf8()).object();
    if (p.isEmpty()) {
        return;
    }
    SavedEntry e;
    e.v.insert(QStringLiteral("name"), p.value(QStringLiteral("name")).toString());
    // the program when known (stays the same when the title changes), else the class
    const QString exe = p.value(QStringLiteral("executable")).toString();
    if (!exe.isEmpty()) {
        e.v.insert(QStringLiteral("executable"), exe);
    } else {
        e.v.insert(QStringLiteral("class"), p.value(QStringLiteral("class")).toString());
    }
    // what it uses now
    const QJsonArray windows = QJsonDocument::fromJson(call(QStringLiteral("Windows")).toUtf8()).array();
    for (const QJsonValue &v : windows) {
        const QJsonObject w = v.toObject();
        if (w.value(QStringLiteral("id")).toString() != window || !w.value(QStringLiteral("upscaled")).toBool()) {
            continue;
        }
        const QJsonObject t = w.value(QStringLiteral("status")).toObject();
        const QString profile = t.value(QStringLiteral("profile")).toString();
        if (!profile.isEmpty() && profile != QLatin1String("Default")) {
            e.v.insert(QStringLiteral("profile"), profile);
        }
        const QString mode = t.value(QStringLiteral("session")).toObject().value(QStringLiteral("Mode")).toString();
        if (!mode.isEmpty()) {
            e.v.insert(QStringLiteral("mode"), mode);
        }
    }
    e.v.insert(QStringLiteral("autoEnable"), QStringLiteral("true"));
    if (m_saved.isEmpty() && !savedChanged()) {
        selectSaved(QString());
    }
    m_saved.append(e);
    loadSaved();
    m_savedList->setCurrentRow(m_saved.size() - 1);
    if (show) {
        showPage(QStringLiteral("saved"));
    }
    updateState();
}

#include "moc_settingsdialog.cpp"
