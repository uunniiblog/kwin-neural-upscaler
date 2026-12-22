// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later

/*
 * kwin-neural-upscaler-frame: the window of the "framed" presentation mode.
 *
 * Started by the effect. It is an ordinary toplevel, so KWin gives it a title
 * bar, lets it be moved, resized, maximized and minimized, and lists it in
 * the taskbar and task switcher. It paints itself black; the effect draws the
 * upscaled game into its client area and routes input to the game.
 *
 * Commands on stdin, one per line:
 *   title TEXT       window title
 *   icon PATH        window icon (an image file)
 *   min W H          minimum client size (logical pixels)
 *   quit
 * Messages on stdout:
 *   close            the user asked to close the window (it stays open; the
 *                    effect asks the game to close instead)
 */

#include <QCloseEvent>
#include <QGuiApplication>
#include <QIcon>
#include <QPainter>
#include <QRasterWindow>
#include <QSocketNotifier>

#include <cstdio>
#include <unistd.h>

namespace
{

class FrameWindow : public QRasterWindow
{
protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.fillRect(QRect(QPoint(0, 0), size()), Qt::black);
    }
    void closeEvent(QCloseEvent *event) override
    {
        event->ignore();
        std::fputs("close\n", stdout);
        std::fflush(stdout);
    }
};

QSize parseSize(const QString &s)
{
    const QStringList p = s.split(QLatin1Char('x'));
    if (p.size() != 2) {
        return QSize();
    }
    return QSize(p[0].toInt(), p[1].toInt());
}

void command(FrameWindow &w, const QString &line)
{
    const qsizetype space = line.indexOf(QLatin1Char(' '));
    const QString cmd = space < 0 ? line : line.left(space);
    const QString arg = space < 0 ? QString() : line.mid(space + 1);
    if (cmd == QLatin1String("title")) {
        w.setTitle(arg);
    } else if (cmd == QLatin1String("icon")) {
        const QIcon icon(arg);
        if (!icon.isNull()) {
            w.setIcon(icon);
        }
    } else if (cmd == QLatin1String("min")) {
        const QStringList p = arg.split(QLatin1Char(' '));
        if (p.size() == 2) {
            w.setMinimumSize(QSize(p[0].toInt(), p[1].toInt()));
        }
    } else if (cmd == QLatin1String("quit")) {
        QCoreApplication::quit();
    }
}

} // namespace

int main(int argc, char **argv)
{
    QGuiApplication::setDesktopFileName(QStringLiteral("kwin-neural-upscaler-frame"));
    QGuiApplication app(argc, argv);
    app.setQuitOnLastWindowClosed(false);

    FrameWindow window;
    QSize size(800, 600);
    const QStringList args = app.arguments();
    for (qsizetype i = 1; i + 1 < args.size(); i += 2) {
        if (args[i] == QLatin1String("--title")) {
            window.setTitle(args[i + 1]);
        } else if (args[i] == QLatin1String("--size")) {
            const QSize s = parseSize(args[i + 1]);
            if (s.isValid() && !s.isEmpty()) {
                size = s;
            }
        } else if (args[i] == QLatin1String("--min")) {
            const QSize s = parseSize(args[i + 1]);
            if (s.isValid()) {
                window.setMinimumSize(s);
            }
        } else if (args[i] == QLatin1String("--icon")) {
            const QIcon icon(args[i + 1]);
            if (!icon.isNull()) {
                window.setIcon(icon);
            }
        }
    }
    window.resize(size);
    window.show();

    // commands from the effect; end of input (the effect is gone) quits
    QByteArray buffer;
    QSocketNotifier notifier(STDIN_FILENO, QSocketNotifier::Read);
    QObject::connect(&notifier, &QSocketNotifier::activated, &app, [&]() {
        char chunk[4096];
        const ssize_t n = ::read(STDIN_FILENO, chunk, sizeof(chunk));
        if (n <= 0) {
            QCoreApplication::quit();
            return;
        }
        buffer.append(chunk, n);
        qsizetype nl;
        while ((nl = buffer.indexOf('\n')) >= 0) {
            const QString line = QString::fromUtf8(buffer.left(nl));
            buffer.remove(0, nl + 1);
            command(window, line);
        }
    });
    return app.exec();
}
