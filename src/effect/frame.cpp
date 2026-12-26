// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "log.h"
#include "frame.h"

#include <core/output.h>
#include <effect/effecthandler.h>
#include <effect/effectwindow.h>
#include <main.h>
#include <wayland/plasmawindowmanagement.h>
#include <wayland_server.h>
#include <window.h>
#include <workspace.h>

#include <QFileInfo>
#include <QPointer>

#include <algorithm>

namespace KWin
{

static QString helperPath()
{
    const QString env = qEnvironmentVariable("KUP_FRAME_HELPER");
    if (!env.isEmpty()) {
        return env;
    }
    return QStringLiteral(KUP_FRAME_HELPER);
}

static QString sizeArg(const QSize &s)
{
    return QStringLiteral("%1x%2").arg(s.width()).arg(s.height());
}

Frame::Frame(const QString &title, const QSize &clientSize, const QSize &minSize, const QPointF &center, const QString &iconPath, pid_t gamePid)
    : m_center(center)
    , m_title(title)
    , m_minSize(minSize)
    , m_gamePid(gamePid)
{
    QProcessEnvironment env = kwinApp()->processStartupEnvironment();
    env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("wayland"));
    m_process.setProcessEnvironment(env);
    m_process.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    connect(&m_process, &QProcess::readyReadStandardOutput, this, [this]() {
        m_output += m_process.readAllStandardOutput();
        qsizetype nl;
        while ((nl = m_output.indexOf('\n')) >= 0) {
            const QByteArray line = m_output.left(nl).trimmed();
            m_output.remove(0, nl + 1);
            if (line == "close") {
                Q_EMIT closeRequested();
            }
        }
    });
    connect(&m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart || error == QProcess::Crashed) {
            kuplog::warning("frame helper %s: %s", qPrintable(helperPath()), qPrintable(m_process.errorString()));
            m_failed = true;
            Q_EMIT failedChanged();
        }
    });
    connect(&m_process, &QProcess::finished, this, [this]() {
        if (!m_failed) {
            kuplog::warning("frame helper exited");
            m_failed = true;
            Q_EMIT failedChanged();
        }
    });

    // Tell the taskbar this is the game's process: it finds the sound a window
    // plays (speaker icon, mute) by process. It looks only when it first hears
    // of the window, so windowAdded() is too late: KWin announces the window
    // right after creating it.
    const auto useGamePid = [this](Window *w) {
        PlasmaWindowInterface *task = w->windowManagementInterface();
        if (task && m_gamePid > 0 && m_process.processId() > 0 && w->pid() == m_process.processId()) {
            task->setPid(m_gamePid);
        }
    };
    connect(waylandServer(), &WaylandServer::windowCreated, this, [this, useGamePid](Window *w) {
        QMetaObject::invokeMethod(this, [useGamePid, w = QPointer<Window>(w)]() {
            if (w) {
                useGamePid(w);
            }
        }, Qt::QueuedConnection);
    });
    connect(workspace(), &Workspace::windowAdded, this, useGamePid);

    QStringList args{QStringLiteral("--title"), title, QStringLiteral("--size"), sizeArg(clientSize), QStringLiteral("--min"), sizeArg(minSize)};
    if (!iconPath.isEmpty()) {
        args << QStringLiteral("--icon") << iconPath;
    }
    m_process.start(helperPath(), args);
}

Frame::~Frame()
{
    m_process.disconnect(this);
    if (m_process.state() != QProcess::NotRunning) {
        m_process.write("quit\n");
        m_process.closeWriteChannel();
        if (!m_process.waitForFinished(300)) {
            m_process.kill();
            m_process.waitForFinished(300);
        }
    }
}

EffectWindow *Frame::window() const
{
    return (m_window && !m_window->isDeleted()) ? m_window.data() : nullptr;
}

Window *Frame::client() const
{
    EffectWindow *w = window();
    return w ? w->window() : nullptr;
}

bool Frame::owns(EffectWindow *w) const
{
    if (!w) {
        return false;
    }
    if (w == m_window) {
        return true;
    }
    const qint64 pid = m_process.processId();
    return pid > 0 && w->pid() == pid;
}

bool Frame::claim(EffectWindow *w)
{
    if (!owns(w)) {
        return false;
    }
    if (m_window == w || w->isDeleted() || !w->isNormalWindow()) {
        return true;
    }
    m_window = w;
    place();
    Q_EMIT appeared();
    return true;
}

void Frame::place()
{
    Window *c = client();
    if (!c) {
        return;
    }
    const RectF frame = c->frameGeometry();
    const RectF client = c->clientGeometry();
    QPointF tl = m_center - QPointF(client.width() / 2, client.height() / 2) - (client.topLeft() - frame.topLeft());
    // keep it on the output the game was on
    if (LogicalOutput *out = workspace()->outputAt(m_center)) {
        const RectF area = workspace()->clientArea(MaximizeArea, c, out);
        tl.setX(std::clamp(tl.x(), area.left(), std::max(area.left(), area.right() - frame.width())));
        tl.setY(std::clamp(tl.y(), area.top(), std::max(area.top(), area.bottom() - frame.height())));
    }
    c->move(QPointF(std::round(tl.x()), std::round(tl.y())));
}

void Frame::send(const QString &line)
{
    if (m_process.state() == QProcess::Running) {
        QString l = line;
        l.replace(QLatin1Char('\n'), QLatin1Char(' '));
        m_process.write(l.toUtf8() + '\n');
    }
}

void Frame::setTitle(const QString &title)
{
    if (title != m_title) {
        m_title = title;
        send(QStringLiteral("title ") + title);
    }
}

void Frame::setMinimumSize(const QSize &size)
{
    if (size != m_minSize) {
        m_minSize = size;
        send(QStringLiteral("min %1 %2").arg(size.width()).arg(size.height()));
    }
}

void Frame::setIcon(const QString &path)
{
    send(QStringLiteral("icon ") + path);
}

} // namespace KWin
