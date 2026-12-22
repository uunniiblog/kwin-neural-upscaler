// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "log.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <cstdarg>
#include <memory>

namespace kuplog
{

static std::unique_ptr<QFile> s_file;

bool setFile(const QString &path, QString *error)
{
    if (s_file && s_file->fileName() == path) {
        return true;
    }
    s_file.reset();
    if (path.isEmpty()) {
        return true;
    }
    QDir().mkpath(QFileInfo(path).absolutePath());
    auto f = std::make_unique<QFile>(path);
    if (!f->open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
        if (error) {
            *error = f->errorString();
        }
        qWarning("kwin-neural-upscaler: cannot open the log file %s: %s", qPrintable(path), qPrintable(f->errorString()));
        return false;
    }
    s_file = std::move(f);
    const QByteArray header = "---- " + QDateTime::currentDateTime().toString(Qt::ISODateWithMs).toUtf8() + " kwin-neural-upscaler log started\n";
    s_file->write(header);
    s_file->flush();
    return true;
}

QString file()
{
    return s_file ? s_file->fileName() : QString();
}

static void write(bool warn, const char *format, va_list args)
{
    const QString text = QString::vasprintf(format, args);
    if (warn) {
        qWarning("kwin-neural-upscaler: %s", qPrintable(text));
    } else {
        qInfo("kwin-neural-upscaler: %s", qPrintable(text));
    }
    if (s_file) {
        const QByteArray line = QTime::currentTime().toString(QStringLiteral("HH:mm:ss.zzz")).toUtf8() + (warn ? " warning: " : " ") + text.toUtf8() + '\n';
        s_file->write(line);
        s_file->flush();
    }
}

void info(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    write(false, format, args);
    va_end(args);
}

void warning(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    write(true, format, args);
    va_end(args);
}

} // namespace kuplog
