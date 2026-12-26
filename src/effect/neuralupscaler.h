// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "modelregistry.h"
#include "profilekeys.h"
#include "settings.h"
#include "usage.h"

#include <effect/effect.h>

#include <KSharedConfig>

#include <QElapsedTimer>
#include <QHash>
#include <QKeySequence>
#include <QMap>
#include <QPointer>
#include <QRegularExpression>
#include <QTimer>

#include <memory>

class QAction;

namespace KWin
{

class EffectWindow;
class InputRouter;
class Target;

struct Rule {
    QString name; // config group: Saved-* (settings window) or Rule* (by hand)
    QString label; // shown name (Name=), else from the group
    bool saved = false; // a Saved-* group
    QString profile; // Profile=, "" = none
    QRegularExpression windowClass, caption, executable;
    bool autoEnable = false;
    QHash<QString, QString> overrides; // config keys
};

/*
 * kwin-neural-upscaler: real-time CNN upscaling of game windows.
 *
 * D-Bus: org.kde.KWin /NeuralUpscaler org.kde.kwin.NeuralUpscaler (see scripts/kupscale).
 */
// Models Meta+Shift+M goes through until the user chooses others
inline QStringList defaultCycleModels()
{
    return {QStringLiteral("cunny-8x32"), QStringLiteral("cunny-4x16"), QStringLiteral("cunny-fast"),
            QStringLiteral("nene2x-silly"), QStringLiteral("none")};
}

// "all" (or, from older versions, nothing) means every installed model
inline QStringList parseCycleModels(const QStringList &list)
{
    QStringList out;
    for (const QString &m : list) {
        if (!m.trimmed().isEmpty()) {
            out << m.trimmed();
        }
    }
    if (out == QStringList{QStringLiteral("all")}) {
        out.clear();
    }
    return out;
}

class NeuralUpscalerEffect : public Effect
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.kde.kwin.NeuralUpscaler")

public:
    NeuralUpscalerEffect();
    ~NeuralUpscalerEffect() override;

    static bool supported();

    void reconfigure(ReconfigureFlags flags) override;
    void prePaintScreen(ScreenPrePaintData &data) override;
    bool paintScreen(const RenderTarget &renderTarget, const RenderViewport &viewport, int mask, const Region &deviceRegion,
                     LogicalOutput *screen) override;
    void prePaintWindow(RenderView *view, EffectWindow *w, WindowPrePaintData &data) override;
    bool paintWindow(const RenderTarget &renderTarget, const RenderViewport &viewport, EffectWindow *w, int mask,
                     const Region &deviceRegion, WindowPaintData &data) override;
    bool isActive() const override;
    int requestedEffectChainPosition() const override;

    ModelRegistry &models() { return m_models; }
    // Target that should get pointer input at pos (fullscreen overlay under
    // the pointer, or visible windowed image), or null.
    Target *targetForInput(const QPointF &pos, Qt::KeyboardModifiers modifiers) const;
    Target *windowedTargetAt(const QPointF &pos) const;
    void osd(const QString &text);
    // A desktop notification about a saved picture; stays in the history.
    void notifySaved(const QString &title, const QString &path);

Q_SIGNALS:
    // A setting changed (shortcut, kupscale, settings window): re-read Options().
    Q_SCRIPTABLE void OptionsChanged();

public Q_SLOTS:
    // Toggle upscaling of the active window.
    Q_SCRIPTABLE bool Toggle();
    // Upscale the first window of this process or any of its descendants
    // (for launch wrappers: works for windows that appear later, too).
    Q_SCRIPTABLE bool AttachPid(int pid);
    // Upscale windows of processes whose environment has KUP_TAG=tag (Wine
    // reparents game processes, so this is what launch wrappers use).
    // options: "Key=Value;Key=Value" with the config keys (Model, Mode, ...).
    Q_SCRIPTABLE bool AttachTag(const QString &tag, const QString &options);
    Q_SCRIPTABLE void DetachAll();
    Q_SCRIPTABLE bool SetModel(const QString &name);
    Q_SCRIPTABLE bool SetPreviewModel(const QString &name);
    Q_SCRIPTABLE bool SetMode(const QString &mode);
    Q_SCRIPTABLE bool SetFilter(const QString &filter);
    // "auto", "full" or the game resolution "WxH"
    Q_SCRIPTABLE bool SetSource(const QString &source);
    Q_SCRIPTABLE void SetPerChannel(bool enabled);
    // Final resize: remove halos at hard edges / resample in linear light.
    Q_SCRIPTABLE void SetAntiRing(bool enabled);
    Q_SCRIPTABLE void SetLinearLight(bool enabled);
    Q_SCRIPTABLE void SetWindowedScale(double scale);
    Q_SCRIPTABLE QString CycleModel();
    Q_SCRIPTABLE QString CycleMode();
    Q_SCRIPTABLE QString CycleProfile();

    // Profiles: named looks (the Profiles page settings). JSON
    // {"Name": {"Key": "value", ...}, ...}; "Default" is the [General] look.
    Q_SCRIPTABLE QString Profiles();
    // Creates or replaces a profile: JSON {"Key": "value"} with look keys.
    // Returns "" or the error.
    Q_SCRIPTABLE QString SaveProfile(const QString &name, const QString &json);
    Q_SCRIPTABLE QString RenameProfile(const QString &from, const QString &to);
    Q_SCRIPTABLE QString DeleteProfile(const QString &name);

    // Changes one upscaled window for this session only ("" = the active
    // one): JSON {"Key": "value"}, "" as value goes back to the saved one;
    // "Profile" picks a profile. Returns "" or the error.
    Q_SCRIPTABLE QString SetWindowOptions(const QString &window, const QString &json);
    // Drops the window's session changes.
    Q_SCRIPTABLE bool ResetWindow(const QString &window);
    // Saves the window's session changes of the look into its profile.
    Q_SCRIPTABLE QString SaveWindowToProfile(const QString &window);

    // Saved windows (Saved-* groups, plus Rule* groups as read-only): JSON
    // [{"group", "name", "locked", "class", "caption", "executable",
    //   "autoEnable", "profile", "mode", "crop", "source", "running"}]
    Q_SCRIPTABLE QString SavedWindows();
    // Creates or replaces a Saved-* group ("" = new): JSON with the keys
    // above. Returns the group name, or "error: ...".
    Q_SCRIPTABLE QString SaveWindow(const QString &group, const QString &json);
    Q_SCRIPTABLE bool ForgetWindow(const QString &group);
    // Suggested patterns to save an open window: JSON {"name", "executable", "class", "caption"}.
    Q_SCRIPTABLE QString SavePatterns(const QString &window);
    Q_SCRIPTABLE QStringList ListModels();
    Q_SCRIPTABLE QString Status();
    // Measures the GPU usage in Status() for the next seconds, as the on-screen
    // stats do while shown. "usage" > "ready" in Status() tells when it is known.
    Q_SCRIPTABLE void MeasureUsage();
    // Saves the current output (and capture) of the active target as PNG.
    // Returns an empty string on success, otherwise the error.
    Q_SCRIPTABLE QString DumpFrame(const QString &path);
    Q_SCRIPTABLE void Reload();
    Q_SCRIPTABLE void SetDebug(bool enabled);
    // Also write the log to this file, started afresh ("" = journal only). Returns "" or
    // the error.
    Q_SCRIPTABLE QString SetDebugLog(const QString &path);

    // Every setting as JSON {"Key": "value", ...} (the config file keys).
    Q_SCRIPTABLE QString Options();
    // Changes settings: JSON {"Key": "value", ...}. Applied to the defaults
    // and every upscaled window, and saved. Returns "" or the error (then
    // nothing changed).
    Q_SCRIPTABLE QString SetOptions(const QString &json);
    Q_SCRIPTABLE QString SetOption(const QString &key, const QString &value);

    // JSON [{"id", "text", "keys": [...], "defaults": [...]}]
    Q_SCRIPTABLE QString Shortcuts();
    // keys: portable text ("Meta+Shift+U"), several separated by "; ",
    // "" for none.
    Q_SCRIPTABLE bool SetShortcut(const QString &id, const QString &keys);

    // Saves a screenshot of the upscaled image of a window ("" = the active
    // or only one, else an id from Status). Returns the file path, or
    // "error: ..." when nothing could be taken.
    Q_SCRIPTABLE QString Screenshot(const QString &window);
    // Stops upscaling one window (an id from Status or Windows).
    Q_SCRIPTABLE bool Detach(const QString &window);
    // Every window that can be upscaled, top of the stack first, JSON
    // [{"id", "caption", "class", "desktopFile", "pid", "active",
    //   "minimized", "upscaled", "status": {...} when upscaled}]
    Q_SCRIPTABLE QString Windows();
    // Upscales a window (an id from Windows). options: "Key=Value;..." with
    // config keys, e.g. "Mode=framed"; "" for the current settings.
    Q_SCRIPTABLE bool Attach(const QString &window, const QString &options);
    // The window's icon as PNG (size x size), empty if it has none.
    Q_SCRIPTABLE QByteArray WindowIcon(const QString &window, int size);

private:
    void loadConfig();
    void saveDefaults();
    TargetSettings settingsFor(EffectWindow *w, bool *autoEnable) const;
    // defaults < profile < matching rules < session
    TargetSettings resolve(EffectWindow *w, const QHash<QString, QString> &session, QString *profile, bool *autoEnable) const;
    QList<const Rule *> matchRules(EffectWindow *w) const;
    void refreshTarget(Target *t);
    void refreshTargets();
    // a shortcut or kupscale changing the active window for this session;
    // with nothing upscaled, the defaults (saved)
    bool changeActive(const QString &key, const QString &value);
    void loadProfiles(KSharedConfig::Ptr config);
    bool applyOverrides(TargetSettings &s, const QHash<QString, QString> &values) const;
    bool attach(EffectWindow *w);
    void detach(EffectWindow *w);
    Target *targetFor(EffectWindow *w) const; // by group membership
    Target *activeTarget() const;
    void windowAdded(EffectWindow *w);
    void windowClosed(EffectWindow *w);
    void schedulePresentationUpdate();
    void updatePresentation();
    void applyToTargets(const std::function<void(TargetSettings &)> &change);
    QString checkOption(const QString &key, const QString &value) const;
    void applyExtra(const QString &key, const QString &value);
    Target *targetById(const QString &id) const;
    Target *targetOrActive(const QString &window) const;
    bool canUpscale(EffectWindow *w) const;
    void addShortcut(const QString &id, const QString &text, const QKeySequence &seq, std::function<void()> slot);
    void attachPending();
    bool attach(EffectWindow *w, const QHash<QString, QString> &overrides);

    ModelRegistry m_models;
    TargetSettings m_defaults;
    QList<Rule> m_rules;
    QMap<QString, QHash<QString, QString>> m_profiles; // [Profile-NAME] groups
    std::vector<std::unique_ptr<Target>> m_targets;
    struct PendingAttach {
        pid_t pid = 0; // match descendants
        QString tag; // match KUP_TAG in the process environment
        QHash<QString, QString> overrides;
        qint64 deadline = 0; // ms since epoch
    };
    QList<PendingAttach> m_pending;
    std::unique_ptr<InputRouter> m_router;
public:
    bool statsShown() const { return m_extras.stats; }
    bool measuringUsage() const { return m_extras.stats || m_measureTimer.isActive(); }
    // The GPU, VRAM and RAM lines of the on-screen stats
    QStringList usageLines(const Target *target) const;
    // Window rules forcing adaptive sync for the upscaled games that want it
    // (TargetSettings::adaptiveSync); written to kwinrulesrc, removed again
    // when they are no longer upscaled.
    void syncVrrRules(bool reload = true);
    void setStatsShown(bool shown);
private:
    // Settings of the effect itself (not per window)
    struct Extras {
        QString screenshotDir; // "" = ~/Pictures/Neural Upscaler
        QString screenshotName;
        QString screenshotFormat = QStringLiteral("png");
        int screenshotQuality = 95;
        bool screenshotOriginal = false; // also save the game's own image
        bool screenshotClipboard = false; // also copy the upscaled image
        bool debug = false;
        bool stats = false; // on-screen stats over the images
        // What the cycle shortcuts go through; empty models = all
        // empty: every installed model ("all" in the config)
        QStringList cycleModels = defaultCycleModels();
        QStringList cycleModes{QStringLiteral("auto"), QStringLiteral("framed")};
        QString debugLogFile;
    } m_extras;
    struct Shortcut {
        QAction *action;
        QString text;
        QKeySequence defaultKeys;
    };
    QMap<QString, Shortcut> m_shortcuts;
    QTimer m_presentationTimer;
    QTimer m_osdTimer;
    // KWin's own usage, sampled each second while someone looks
    void updateUsageTimer();
    void sampleUsage();
    kup::ProcessUsage m_usage;
    QTimer m_usageTimer;
    QElapsedTimer m_usagePeriod;
    QTimer m_measureTimer; // runs after MeasureUsage()
};

} // namespace KWin
