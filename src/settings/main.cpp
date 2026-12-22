// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "settingsdialog.h"

#include <KAboutData>
#include <KDBusService>
#include <KWindowSystem>

#include <QApplication>
#include <QCommandLineParser>
#include <QHelpEvent>
#include <QIcon>
#include <QStyle>
#include <QTextDocument>
#include <QToolTip>
#include <QWindow>

namespace
{
// Qt does not wrap plain-text tooltips: a long one becomes a single line
// wider than the window. Show long ones word-wrapped to the width of their
// window instead, and moved so that they stay inside it when they fit.
class ToolTipWrapper : public QObject
{
public:
    using QObject::QObject;

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (event->type() != QEvent::ToolTip || !watched->isWidgetType()) {
            return false;
        }
        auto *widget = static_cast<QWidget *>(watched);
        const QString text = widget->toolTip();
        if (text.isEmpty() || Qt::mightBeRichText(text)) {
            return false; // item tooltips, or already formatted
        }
        // in the coordinates of the event: on Wayland, frameGeometry() is a
        // guess while event positions are relative to the window
        const QWidget *window = widget->window();
        const QRect frame(window->mapToGlobal(QPoint(0, 0)), window->size());
        const QFontMetrics fm(QToolTip::font());
        // label frame and text margins on both sides
        const int padding = 2 * (widget->style()->pixelMetric(QStyle::PM_ToolTipLabelFrameWidth, nullptr, widget) + 1 + 4) + 2;
        const int maxText = std::max(frame.width() - padding - 16, fm.averageCharWidth() * 40);
        int natural = 0;
        for (const QString &line : text.split(QLatin1Char('\n'))) {
            natural = std::max(natural, fm.horizontalAdvance(line));
        }
        const int width = std::min(natural, maxText);
        const QString shown = natural <= maxText
            ? text
            : QStringLiteral("<table width=\"%1\" cellspacing=\"0\" cellpadding=\"0\"><tr><td>%2</td></tr></table>")
                  .arg(width)
                  .arg(text.toHtmlEscaped().replace(QLatin1Char('\n'), QStringLiteral("<br>")));
        // QToolTip places the tip a little right of the given point
        const QPoint cursor = static_cast<QHelpEvent *>(event)->globalPos();
        const int right = frame.right() - 8 - (width + padding) - 2;
        const QPoint at(std::max(frame.left() + 8, std::min(cursor.x(), right)), cursor.y());
        QToolTip::showText(at, shown, widget);
        return true;
    }
};
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    KAboutData about(QStringLiteral("kwin-neural-upscaler-settings"), QStringLiteral("KWin Neural Upscaler Settings"), QStringLiteral(KUP_VERSION),
                     QStringLiteral("Settings of the KWin Neural Upscaler effect"), KAboutLicense::GPL_V2);
    about.setDesktopFileName(QStringLiteral("kwin-neural-upscaler-settings"));
    KAboutData::setApplicationData(about);
    QApplication::setWindowIcon(QIcon::fromTheme(QStringLiteral("zoom-in")));

    QCommandLineParser parser;
    const QCommandLineOption page(QStringLiteral("page"),
                                  QStringLiteral("Open this page: general, profiles, models, saved, windows, screenshots, shortcuts or debugging."),
                                  QStringLiteral("name"));
    parser.addOption(page);
    about.setupCommandLine(&parser);
    parser.process(app);
    about.processCommandLine(&parser);

    // one settings window: starting it again forwards the arguments (--page)
    // to the running one and exits, and that one comes to the front
    KDBusService service(KDBusService::Unique);

    app.installEventFilter(new ToolTipWrapper(&app));

    SettingsDialog dialog;
    if (parser.isSet(page) && !dialog.showPage(parser.value(page))) {
        qWarning("unknown page %s", qPrintable(parser.value(page)));
    }
    QObject::connect(&service, &KDBusService::activateRequested, &dialog, [&dialog, &page](const QStringList &arguments, const QString &) {
        QCommandLineParser again;
        again.addOption(page);
        if (again.parse(arguments) && again.isSet(page) && !dialog.showPage(again.value(page))) {
            qWarning("unknown page %s", qPrintable(again.value(page)));
        }
        dialog.setWindowState((dialog.windowState() & ~Qt::WindowMinimized) | Qt::WindowActive);
        dialog.show();
        dialog.raise();
        // a question shown over the window (unapplied changes) gets the focus
        QWidget *front = QApplication::activeModalWidget() ? QApplication::activeModalWidget() : &dialog;
        if (QWindow *window = front->windowHandle()) {
            // the activation token the new start brought (Wayland), or the
            // startup id (X11)
            KWindowSystem::updateStartupId(window);
            KWindowSystem::activateWindow(window);
        }
    });
    dialog.show();
    return app.exec();
}
