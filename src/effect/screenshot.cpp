// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "screenshot.h"

#include <QDir>
#include <QFileInfo>
#include <QImageWriter>
#include <QRegularExpression>
#include <QStandardPaths>

#include <utility>

namespace kupshot
{

QString defaultDirectory()
{
    QString pictures = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
    if (pictures.isEmpty()) {
        pictures = QDir::homePath();
    }
    return pictures + QStringLiteral("/Neural Upscaler");
}

QStringList formats()
{
    QStringList out;
    const auto supported = QImageWriter::supportedImageFormats();
    for (const char *f : {"png", "jpg", "webp", "avif", "jxl"}) {
        if (supported.contains(f)) {
            out << QLatin1String(f);
        }
    }
    return out;
}

// A value placed in a file name: no folder separators or control characters,
// no leading dots, bounded length.
static QString clean(QString v)
{
    static const QRegularExpression bad(QStringLiteral("[/\\\\\\x00-\\x1f\\x7f]"));
    v.replace(bad, QStringLiteral("_"));
    v = v.simplified();
    while (v.startsWith(QLatin1Char('.'))) {
        v.remove(0, 1);
    }
    if (v.size() > 100) {
        v.truncate(100);
    }
    return v.trimmed();
}

QString expand(const QString &nameTemplate, const Info &info, int number)
{
    static const QRegularExpression wildcard(QStringLiteral("\\{([a-z]+)(?::([^}]*))?\\}"));
    QString out;
    qsizetype last = 0;
    auto it = wildcard.globalMatch(nameTemplate);
    while (it.hasNext()) {
        const auto m = it.next();
        out += nameTemplate.mid(last, m.capturedStart() - last);
        last = m.capturedEnd();
        const QString key = m.captured(1);
        const QString arg = m.captured(2);
        QString v;
        if (key == QLatin1String("title")) {
            v = info.title.isEmpty() ? QStringLiteral("untitled") : info.title;
        } else if (key == QLatin1String("class")) {
            v = info.windowClass;
        } else if (key == QLatin1String("model")) {
            v = info.model;
        } else if (key == QLatin1String("mode")) {
            v = info.mode;
        } else if (key == QLatin1String("date")) {
            v = info.time.toString(arg.isEmpty() ? QStringLiteral("yyyy-MM-dd") : arg);
        } else if (key == QLatin1String("time")) {
            v = info.time.toString(arg.isEmpty() ? QStringLiteral("HH-mm-ss") : arg);
        } else if (key == QLatin1String("width")) {
            v = QString::number(info.image.width());
        } else if (key == QLatin1String("height")) {
            v = QString::number(info.image.height());
        } else if (key == QLatin1String("gamewidth")) {
            v = QString::number(info.game.width());
        } else if (key == QLatin1String("gameheight")) {
            v = QString::number(info.game.height());
        } else if (key == QLatin1String("n")) {
            v = QStringLiteral("%1").arg(number, 3, 10, QLatin1Char('0'));
        } else {
            v = m.captured(0); // unknown: kept as written
        }
        out += clean(v);
    }
    out += nameTemplate.mid(last);

    // Folders from "/" in the template: clean each part, drop empty ones and ".."
    QStringList parts;
    const QStringList raw = out.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    for (const QString &p : raw) {
        const QString c = clean(p);
        if (!c.isEmpty()) {
            parts << c;
        }
    }
    if (parts.isEmpty()) {
        parts << QStringLiteral("screenshot");
    }
    return parts.join(QLatin1Char('/'));
}

// The folders up to the first one with a wildcard, and the rest.
static std::pair<QString, QString> splitDirectory(const QString &directory)
{
    QString dir = directory.trimmed().isEmpty() ? defaultDirectory() : QDir::cleanPath(directory.trimmed());
    if (dir == QLatin1String("~") || dir.startsWith(QLatin1String("~/"))) {
        dir = QDir::homePath() + dir.mid(1);
    }
    const qsizetype brace = dir.indexOf(QLatin1Char('{'));
    if (brace < 0) {
        return {dir, QString()};
    }
    const qsizetype slash = dir.lastIndexOf(QLatin1Char('/'), brace);
    if (slash <= 0) {
        return {defaultDirectory(), dir.mid(slash + 1)}; // no fixed folder at all
    }
    return {dir.left(slash), dir.mid(slash + 1)};
}

QString baseDirectory(const QString &directory)
{
    return splitDirectory(directory).first;
}

QString expandDirectory(const QString &directory, const Info &info)
{
    const auto [base, rest] = splitDirectory(directory);
    return rest.isEmpty() ? base : base + QLatin1Char('/') + expand(rest, info, 1);
}

QString newPath(const QString &directory, const QString &nameTemplate, const QString &format, const Info &info)
{
    QString dir = expandDirectory(directory, info);
    if (dir.endsWith(QLatin1Char('/'))) {
        dir.chop(1); // "/"
    }
    const QString tmpl = nameTemplate.trimmed().isEmpty() ? QLatin1String(defaultName()) : nameTemplate;
    const QString ext = QLatin1Char('.') + format;
    const auto taken = [](const QString &path) {
        return QFileInfo::exists(path) || QFileInfo::exists(originalPath(path));
    };
    if (tmpl.contains(QLatin1String("{n}"))) {
        for (int n = 1; n < 100000; ++n) {
            const QString path = dir + QLatin1Char('/') + expand(tmpl, info, n) + ext;
            if (!taken(path)) {
                return path;
            }
        }
    }
    const QString base = dir + QLatin1Char('/') + expand(tmpl, info, 1);
    QString path = base + ext;
    for (int k = 2; taken(path); ++k) {
        path = base + QStringLiteral(" (%1)").arg(k) + ext;
    }
    return path;
}

QString originalPath(const QString &path)
{
    const int dot = path.lastIndexOf(QLatin1Char('.'));
    const int slash = path.lastIndexOf(QLatin1Char('/'));
    if (dot <= slash) {
        return path + QStringLiteral(" (original)");
    }
    return path.left(dot) + QStringLiteral(" (original)") + path.mid(dot);
}

bool save(const QImage &image, const QString &path, const QString &format, int quality, QString *error)
{
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) {
        *error = QStringLiteral("cannot create the folder %1").arg(QFileInfo(path).absolutePath());
        return false;
    }
    QImageWriter writer(path, format.toLatin1());
    if (format != QLatin1String("png")) {
        writer.setQuality(quality);
    }
    if (!writer.write(image)) {
        *error = writer.errorString();
        return false;
    }
    return true;
}

} // namespace kupshot
