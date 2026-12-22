// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "modelregistry.h"

#include <QDir>
#include <QStandardPaths>

namespace KWin
{

static const QString s_none = QStringLiteral("none");

ModelRegistry::ModelRegistry()
{
    rescan();
}

void ModelRegistry::rescan()
{
    m_paths.clear();
    QStringList dirs;
    const QString env = qEnvironmentVariable("KUP_MODEL_DIR");
    if (!env.isEmpty()) {
        dirs += env.split(QLatin1Char(':'), Qt::SkipEmptyParts);
    }
    dirs += QStandardPaths::locateAll(QStandardPaths::GenericDataLocation, QStringLiteral("kwin-neural-upscaler/models"),
                                      QStandardPaths::LocateDirectory);
    dirs += QStringLiteral(KUP_DATADIR "/models");
    for (const QString &dir : std::as_const(dirs)) {
        const auto entries = QDir(dir).entryInfoList({QStringLiteral("*.vnm")}, QDir::Files | QDir::Readable);
        for (const QFileInfo &fi : entries) {
            const QString name = fi.completeBaseName();
            if (!m_paths.contains(name)) {
                m_paths.insert(name, fi.absoluteFilePath());
            }
        }
    }
}

QStringList ModelRegistry::names() const
{
    QStringList list = m_paths.keys();
    list.sort();
    list.prepend(s_none);
    return list;
}

bool ModelRegistry::contains(const QString &name) const
{
    return name == s_none || m_paths.contains(name);
}

QString ModelRegistry::path(const QString &name) const
{
    return m_paths.value(name);
}

QString ModelRegistry::defaultPreview() const
{
    for (const char *candidate : {"artcnn-c4f16", "nene2x-medium", "cunny-fast", "artcnn-c4f32", "nene2x-pico", "cunny-veryfast"}) {
        if (m_paths.contains(QLatin1String(candidate))) {
            return QLatin1String(candidate);
        }
    }
    return QString();
}

std::shared_ptr<LoadedModel> ModelRegistry::get(const QString &name, QString *error)
{
    if (auto existing = m_loaded.value(name).lock()) {
        return existing;
    }
    auto loaded = std::make_shared<LoadedModel>();
    loaded->name = name;
    if (name != s_none) {
        const QString file = m_paths.value(name);
        if (file.isEmpty()) {
            *error = QStringLiteral("unknown model '%1'").arg(name);
            return nullptr;
        }
        auto model = kup::Model::load(file, error);
        if (!model) {
            return nullptr;
        }
        std::shared_ptr<kup::ConvNet> net = kup::ConvNet::create(*model, error);
        if (!net) {
            return nullptr;
        }
        loaded->macsPerPixel = model->macsPerPixel();
        loaded->model = std::move(*model);
        loaded->model.weights.clear();
        loaded->model.weights.shrink_to_fit(); // uploaded already
        loaded->net = std::move(net);
    }
    m_loaded.insert(name, loaded);
    return loaded;
}

void ModelRegistry::releaseGL()
{
    m_loaded.clear();
}

} // namespace KWin
