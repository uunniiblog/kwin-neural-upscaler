// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <KPageDialog>

#include <QHash>
#include <QJsonObject>
#include <QMap>
#include <QKeySequence>
#include <QTimer>

class KKeySequenceWidget;
class KMessageWidget;
class KUrlRequester;
class QCheckBox;
class QComboBox;
class QGroupBox;
class QMenu;
class QListWidget;
class QDoubleSpinBox;
class QLabel;
class QLineEdit;
class QGridLayout;
class QPushButton;
class QSpinBox;
class QToolButton;
class QTreeWidget;

/*
 * Settings of the KWin Neural Upscaler effect, and the windows it is upscaling. Talks
 * to the effect over D-Bus (org.kde.KWin /NeuralUpscaler); when the effect is not
 * loaded, settings are written to kwinneuralupscalerrc for the next time it is.
 */
class SettingsDialog : public KPageDialog
{
    Q_OBJECT

public:
    explicit SettingsDialog(QWidget *parent = nullptr);
    // general, models, saved, windows, screenshots, shortcuts, debugging
    bool showPage(const QString &name);

private:
    QWidget *createGeneralPage();
    QWidget *createQualityPage(); // the Profiles page
    QWidget *createModelsPage(); // enabled models
    QLabel *m_modelsHint = nullptr;
    void updateModelsHint(); // names the Next Model shortcut
    QWidget *createScreenshotPage();
    QWidget *createShortcutsPage();
    QWidget *createWindowsPage();
    QWidget *createSavedPage();

    // Saved page: settings remembered for windows (Saved-* groups; Rule*
    // groups written by hand are shown read-only)
    struct SavedEntry {
        QString group; // "" = new, not applied yet
        bool locked = false;
        bool running = false;
        QHash<QString, QString> v; // name, executable, class, caption, autoEnable, profile, mode, crop, source,
                                   // autoFallback, windowedScale, fillScreen
        QString other; // a hand-written rule's other settings, as text
        bool operator==(const SavedEntry &o) const { return group == o.group && v == o.v; }
    };
    void loadSaved();
    void showSaved(int row);
    void storeSaved();
    void fillSavedChoices();
    bool savedChanged() const;
    bool applySaved();
    void selectSaved(const QString &group);
    void addSavedFromWindow(const QString &window, bool show);
    QList<SavedEntry> m_saved, m_savedLoaded;
    QStringList m_savedForgotten;
    bool m_savedLoading = false;
    bool m_leavingPage = false; // going back to a page after "Cancel"
    QListWidget *m_savedList = nullptr;
    QWidget *m_savedForm = nullptr;
    QLabel *m_savedState = nullptr, *m_savedEmpty = nullptr;
    QLineEdit *m_savedName = nullptr, *m_savedExe = nullptr, *m_savedClass = nullptr, *m_savedCaption = nullptr;
    QCheckBox *m_savedAuto = nullptr;
    QComboBox *m_savedProfile = nullptr, *m_savedMode = nullptr, *m_savedCrop = nullptr, *m_savedSource = nullptr;
    QSpinBox *m_savedCropTop = nullptr, *m_savedWidth = nullptr, *m_savedHeight = nullptr;
    QComboBox *m_savedFallback = nullptr, *m_savedScaleChoice = nullptr, *m_savedFill = nullptr;
    QDoubleSpinBox *m_savedScale = nullptr;
    QPushButton *m_savedAdd = nullptr, *m_savedForget = nullptr;
    QMenu *m_savedAddMenu = nullptr;
    QWidget *createDebugPage();

    bool connectToEffect();
    void load();
    void loadValues(const QHash<QString, QString> &v);
    QHash<QString, QString> values() const; // [General]: with the Default look while another profile is shown
    QHash<QString, QString> shownValues() const; // as the controls show them
    QHash<QString, QString> changedValues() const;
    bool hasChanges() const;
    bool apply(const QString &page = QString()); // one page, or all of them
    QString currentPageKey() const;
    static QString pageOf(const QString &key); // the page a setting is on
    bool pageHasChanges(const QString &page) const;
    void discardPage(const QString &page);
    void done(int result) override; // remembers the window size
    void restoreDefaults();
    void updateState();
    void updateModeHelp();
    void updateScreenshotExample();
    void refreshWindows();
    // the effect changed a setting (e.g. by shortcut): show it, keeping edits not applied yet
    Q_SLOT void optionsChanged();
    QHash<QString, QString> effectValues(QStringList *models = nullptr) const;
    void rebuildModelCombo(const QString &select);
    QStringList enabledModels() const;
    void rebuildModeCombo(const QString &select);
    QStringList enabledModes() const;

    // profiles (Profiles page): the page's controls show the selected one
    void loadProfiles();
    void rebuildProfileCombo();
    void switchProfile(const QString &name);
    void showLook(const QHash<QString, QString> &look);
    QHash<QString, QString> lookValues() const; // as shown
    QMap<QString, QHash<QString, QString>> profileChanges() const; // not applied yet
    QComboBox *m_profile = nullptr;
    QPushButton *m_profileNew = nullptr, *m_profileRename = nullptr, *m_profileDelete = nullptr;
    QLabel *m_profileHint = nullptr;
    QString m_currentProfile = QStringLiteral("Default");
    QMap<QString, QHash<QString, QString>> m_profiles; // as saved, "Default" included
    QMap<QString, QHash<QString, QString>> m_profileEdits; // profiles not shown, changed and not applied
    QString selectedWindow() const;
    bool selectedUpscaled() const;
    void updateWindowButtons();
    QString call(const QString &method, const QVariantList &args = {}, bool *ok = nullptr) const;

    QHash<QString, KPageWidgetItem *> m_pages;
    bool m_connected = false;
    QHash<QString, QString> m_loaded;
    QStringList m_models;

    KMessageWidget *m_status = nullptr;

    // general
    QComboBox *m_mode = nullptr;
    QLabel *m_modeHelp = nullptr;
    QComboBox *m_autoFallback = nullptr;
    QDoubleSpinBox *m_windowedScale = nullptr;
    QCheckBox *m_fillScreen = nullptr;
    QHash<QString, QCheckBox *> m_cycleModes;
    QComboBox *m_source = nullptr;
    QSpinBox *m_sourceWidth = nullptr;
    QSpinBox *m_sourceHeight = nullptr;
    // quality
    QComboBox *m_model = nullptr;
    QComboBox *m_preview = nullptr;
    QSpinBox *m_maxStages = nullptr;
    QSpinBox *m_maxFps = nullptr;
    QCheckBox *m_perChannel = nullptr;
    QCheckBox *m_sharpPixels = nullptr;
    QGridLayout *m_cycleModelsGrid = nullptr;
    QList<QPair<QString, QCheckBox *>> m_cycleModels; // enabled models, best first
    QString m_pendingModel;
    QString m_pendingMode;
    QComboBox *m_filter = nullptr;
    QCheckBox *m_antiRing = nullptr;
    QCheckBox *m_linearLight = nullptr;
    QComboBox *m_crt = nullptr;
    QComboBox *m_crtCurvature = nullptr;
    QSpinBox *m_crtBrightness = nullptr;
    QComboBox *m_deband = nullptr;
    QComboBox *m_crop = nullptr;
    QCheckBox *m_adaptiveSync = nullptr;
    QSpinBox *m_cropTop = nullptr;
    QString m_cropLoaded; // to keep four margins set with kupscale
    QCheckBox *m_stats = nullptr;
    QDoubleSpinBox *m_refineBudget = nullptr;
    QSpinBox *m_settle = nullptr;
    // screenshots
    KUrlRequester *m_shotDir = nullptr;
    QLineEdit *m_shotName = nullptr;
    QLabel *m_shotExample = nullptr;
    QComboBox *m_shotFormat = nullptr;
    QSpinBox *m_shotQuality = nullptr;
    QCheckBox *m_shotOriginal = nullptr;
    QCheckBox *m_shotClipboard = nullptr;
    // shortcuts
    struct ShortcutRow {
        KKeySequenceWidget *widget;
        QKeySequence loaded, defaults;
    };
    QHash<QString, ShortcutRow> m_shortcuts;
    // windows
    QTreeWidget *m_windows = nullptr;
    QHash<QString, QJsonObject> m_windowData; // last Windows() entry by id
    QComboBox *m_windowProfile = nullptr; // the selected window's profile
    QComboBox *m_windowMode = nullptr; // and mode
    QHash<QString, QString> m_chosenMode; // for windows not upscaled yet: the mode to start with
    QPushButton *m_windowSave = nullptr;
    QHash<QString, QString> m_chosenProfile; // for windows not upscaled yet: the profile to start with
    bool m_windowPanelLoading = false;
    void updateWindowPanel();
    QString attachOptions() const; // for Attach: the profile and mode chosen, when not the window's own
    QLabel *m_noWindows = nullptr;
    QPushButton *m_upscaleButton = nullptr;
    QPushButton *m_shotButton = nullptr;
    QPushButton *m_stopButton = nullptr;
    QPushButton *m_stopAllButton = nullptr;
    QTimer m_refresh;
    QHash<QString, QIcon> m_icons; // window id -> its icon
    // debug
    QCheckBox *m_debug = nullptr;
    QCheckBox *m_logToFile = nullptr;
    KUrlRequester *m_logFile = nullptr;
};
