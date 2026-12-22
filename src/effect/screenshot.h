// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QDateTime>
#include <QImage>
#include <QSize>
#include <QString>

/*
 * Screenshot file names. A name template may contain these wildcards:
 *
 *   {title}        window title            {class}       window class
 *   {model}        model                   {mode}        presentation mode
 *   {date}         2026-12-21              {time}        14-03-59
 *   {date:FORMAT}  Qt date/time format, e.g. {date:yyyyMMdd-HHmmss}
 *   {width}x{height}            size of the saved upscaled image
 *   {gamewidth}x{gameheight}    the game's own resolution
 *   {n}            the first free number (001, 002, ...)
 *
 * "/" in the template makes folders: "{title}/{date} {time}". The folder
 * setting takes wildcards too: "~/Pictures/VNs/{title}". Characters
 * that cannot be in a file name are replaced in the values.
 */
namespace kupshot
{

struct Info {
    QString title, windowClass, model, mode;
    QSize image, game;
    QDateTime time;
};

QString defaultDirectory();
inline const char *defaultName() { return "{title} {date} {time}"; }
QStringList formats(); // writable formats offered: png, jpg, webp, ...

// The folder setting may use the same wildcards ("~/Pictures/VNs/{title}"):
// the folder for a screenshot, and the fixed part before any wildcard.
QString expandDirectory(const QString &directory, const Info &info);
QString baseDirectory(const QString &directory);
// Name without extension, relative to the directory.
QString expand(const QString &nameTemplate, const Info &info, int number);
// Absolute path for a new file: fills {n}, or adds " (2)", " (3)", ...
// to a name that already exists.
QString newPath(const QString &directory, const QString &nameTemplate, const QString &format, const Info &info);
// "x.png" -> "x (original).png"
QString originalPath(const QString &path);
bool save(const QImage &image, const QString &path, const QString &format, int quality, QString *error);

} // namespace kupshot
