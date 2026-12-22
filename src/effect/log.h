// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QString>

/*
 * Messages of the effect. They go to KWin's log (the journal) and, when a
 * log file is set (DebugLogFile, `kupscale debug file PATH`), are also
 * written to that file with a timestamp. The file is started afresh when it
 * is opened: when KWin starts the effect (each session) or the path changes.
 */
namespace kuplog
{

// Empty: journal only. Returns false (and keeps logging to the journal) if
// the file cannot be opened for writing.
bool setFile(const QString &path, QString *error = nullptr);
QString file();

void info(const char *format, ...) __attribute__((format(printf, 1, 2)));
void warning(const char *format, ...) __attribute__((format(printf, 1, 2)));

} // namespace kuplog
