// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "convnet.h"
#include "model.h"

#include <QHash>
#include <QString>
#include <QStringList>

#include <memory>

namespace KWin
{

struct LoadedModel {
    QString name;
    kup::Model model;
    std::shared_ptr<kup::ConvNet> net; // null for "none" (plain resampling)
    double macsPerPixel = 0;
};

/*
 * Finds *.vnm files in (first match wins):
 *   $KUP_MODEL_DIR, ~/.local/share/kwin-neural-upscaler/models,
 *   <install prefix>/share/kwin-neural-upscaler/models
 * and compiles them on first use (GL context must be current).
 */
class ModelRegistry
{
public:
    ModelRegistry();

    void rescan();
    QStringList names() const; // sorted, "none" first
    bool contains(const QString &name) const;
    QString path(const QString &name) const;
    // Light model used as a preview for heavy models, "" if none is installed.
    QString defaultPreview() const;

    std::shared_ptr<LoadedModel> get(const QString &name, QString *error);
    void releaseGL(); // drops compiled networks (context current)

private:
    QHash<QString, QString> m_paths;
    QHash<QString, std::weak_ptr<LoadedModel>> m_loaded;
};

} // namespace KWin
