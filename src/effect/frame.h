// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QPointF>
#include <QPointer>
#include <QProcess>
#include <QSize>
#include <QString>

namespace KWin
{

class EffectWindow;
class Window;

/*
 * The window of the framed presentation mode: a kwin-neural-upscaler-frame
 * process (src/frame) whose toplevel KWin decorates and manages like any
 * other window. The effect draws the upscaled game into its client area.
 */
class Frame : public QObject
{
    Q_OBJECT
public:
    // clientSize, minSize: logical pixels; center: where the client area
    // should be centered once the window appears (global logical position)
    Frame(const QString &title, const QSize &clientSize, const QSize &minSize, const QPointF &center, const QString &iconPath, pid_t gamePid);
    ~Frame() override;

    // The toplevel, once it has appeared.
    EffectWindow *window() const;
    Window *client() const;
    bool failed() const { return m_failed; }

    // Takes the window if it belongs to the helper process.
    bool claim(EffectWindow *w);
    bool owns(EffectWindow *w) const;

    void setTitle(const QString &title);
    void setMinimumSize(const QSize &size);
    void setIcon(const QString &path);

Q_SIGNALS:
    void appeared();
    void closeRequested();
    void failedChanged();

private:
    void send(const QString &line);
    void place();

    QProcess m_process;
    QPointer<EffectWindow> m_window;
    QPointF m_center;
    QString m_title;
    QSize m_minSize;
    pid_t m_gamePid;
    QByteArray m_output;
    bool m_failed = false;
};

} // namespace KWin
