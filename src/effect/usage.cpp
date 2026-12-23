// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "usage.h"

#include <QFile>
#include <QFileInfo>

#include <algorithm>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

namespace kup
{

static constexpr unsigned int drmMajor = 226;

// "123 KiB" -> bytes
static qint64 bytes(const QByteArray &value)
{
    const QList<QByteArray> parts = value.simplified().split(' ');
    const qint64 n = parts.first().toLongLong();
    const QByteArray unit = parts.size() > 1 ? parts[1] : QByteArray();
    return unit == "KiB" ? n << 10 : unit == "MiB" ? n << 20 : unit == "GiB" ? n << 30 : n;
}

// The engines that draw and compute, under the names of amdgpu, i915 and xe;
// not the video and copy engines.
static bool isRenderEngine(const QByteArray &name)
{
    return name == "gfx" || name == "compute" || name == "render" || name == "rcs" || name == "ccs" || name == "gpu";
}

ProcessUsage::Client ProcessUsage::parse(const QByteArray &fdinfo)
{
    Client c;
    qint64 resident = -1, legacy = -1;
    const QList<QByteArray> lines = fdinfo.split('\n');
    for (const QByteArray &line : lines) {
        const int colon = line.indexOf(':');
        if (colon < 0 || !line.startsWith("drm-")) {
            continue;
        }
        const QByteArray key = line.left(colon), value = line.mid(colon + 1).trimmed();
        const auto number = [&]() {
            return value.split(' ').first().toULongLong();
        };
        if (key == "drm-client-id") {
            c.id = value;
        } else if (key == "drm-pdev") {
            c.device = value;
        } else if (key.startsWith("drm-engine-capacity-")) {
            continue;
        } else if (key.startsWith("drm-engine-")) {
            if (isRenderEngine(key.mid(11))) {
                c.busyNs[key.mid(11)] = number();
            }
        } else if (key.startsWith("drm-total-cycles-")) {
            c.totalCycles[key.mid(17)] = number();
        } else if (key.startsWith("drm-cycles-")) {
            if (isRenderEngine(key.mid(11))) {
                c.cycles[key.mid(11)] = number();
            }
        } else if (key.startsWith("drm-resident-vram") || key.startsWith("drm-resident-local")) {
            resident = std::max<qint64>(resident, 0) + bytes(value); // one per memory region
        } else if (key == "drm-memory-vram") {
            legacy = bytes(value);
        }
    }
    c.vram = resident >= 0 ? resident : legacy;
    return c;
}

void ProcessUsage::restart()
{
    m_clients.clear();
    m_since.invalidate();
    m_gpuPercent = -1;
}

void ProcessUsage::sample(const QString &renderNode)
{
    if (renderNode != m_renderNode) {
        restart();
        m_renderNode = renderNode;
        m_device.clear();
        struct stat st;
        if (!renderNode.isEmpty() && stat(QFile::encodeName(renderNode).constData(), &st) == 0 && S_ISCHR(st.st_mode)) {
            m_device = QFileInfo(QStringLiteral("/sys/dev/char/%1:%2/device").arg(major(st.st_rdev)).arg(minor(st.st_rdev)))
                           .canonicalFilePath()
                           .section(QLatin1Char('/'), -1)
                           .toLatin1();
        }
    }

    m_ram = -1;
    if (QFile f(QStringLiteral("/proc/self/statm")); f.open(QIODevice::ReadOnly)) {
        const QList<QByteArray> fields = f.readAll().split(' ');
        if (fields.size() > 1) {
            m_ram = fields[1].toLongLong() * sysconf(_SC_PAGESIZE);
        }
    }

    // several descriptors can belong to one client, which counts once
    std::map<QByteArray, Client> clients;
    if (DIR *dir = opendir("/proc/self/fd")) {
        while (const dirent *entry = readdir(dir)) {
            struct stat st;
            if (entry->d_name[0] == '.' || fstat(atoi(entry->d_name), &st) != 0 || !S_ISCHR(st.st_mode) || major(st.st_rdev) != drmMajor) {
                continue;
            }
            QFile f(QStringLiteral("/proc/self/fdinfo/") + QLatin1String(entry->d_name));
            if (!f.open(QIODevice::ReadOnly)) {
                continue;
            }
            Client c = parse(f.readAll());
            if (c.id.isEmpty() || (!m_device.isEmpty() && !c.device.isEmpty() && c.device != m_device)) {
                continue;
            }
            const QByteArray key = c.device + '/' + c.id;
            clients.insert_or_assign(key, std::move(c));
        }
        closedir(dir);
    }

    m_vram = -1;
    QHash<QByteArray, double> share; // engine -> part of the time it was busy with our work
    const double elapsed = m_since.isValid() ? double(m_since.nsecsElapsed()) : 0;
    m_since.start();
    for (const auto &[key, c] : clients) {
        if (c.vram >= 0) {
            m_vram = std::max<qint64>(m_vram, 0) + c.vram;
        }
        const auto before = m_clients.find(key);
        if (before == m_clients.end() || elapsed <= 0) {
            continue;
        }
        const Client &b = before->second;
        for (auto it = c.busyNs.cbegin(); it != c.busyNs.cend(); ++it) {
            // amdgpu leaves out engines that were not used yet
            const quint64 old = b.busyNs.value(it.key(), 0);
            share[it.key()] += it.value() > old ? double(it.value() - old) / elapsed : 0.0;
        }
        for (auto it = c.cycles.cbegin(); it != c.cycles.cend(); ++it) {
            const quint64 old = b.cycles.value(it.key(), 0);
            const quint64 total = c.totalCycles.value(it.key(), 0), oldTotal = b.totalCycles.value(it.key(), 0);
            share[it.key()] += it.value() > old && total > oldTotal ? double(it.value() - old) / double(total - oldTotal) : 0.0;
        }
    }
    m_gpuPercent = -1;
    for (const double s : std::as_const(share)) {
        m_gpuPercent = std::max(m_gpuPercent, std::min(100.0, s * 100));
    }
    m_clients = std::move(clients);
}

} // namespace kup
