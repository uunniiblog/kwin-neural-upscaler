// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QByteArray>
#include <QElapsedTimer>
#include <QHash>
#include <QString>

#include <map>

namespace kup
{

/*
 * What the process this runs in (KWin) uses: memory, and its share of one GPU
 * from the driver's per-process counters (/proc/self/fdinfo, "drm-usage-stats"
 * in the kernel's documentation). NVIDIA's own driver has no such counters.
 */
class ProcessUsage
{
public:
    // Reads the counters. The GPU share is that of the time since the
    // previous call, so it needs two.
    void sample(const QString &renderNode);
    // Forget the previous counters: the next share starts fresh.
    void restart();

    double gpuPercent() const { return m_gpuPercent; } // -1 = unknown
    qint64 vramBytes() const { return m_vram; } // -1 = unknown
    qint64 ramBytes() const { return m_ram; } // -1 = unknown

    // One fdinfo file. Public for tests.
    struct Client {
        QByteArray id, device;
        QHash<QByteArray, quint64> busyNs; // drm-engine-*
        QHash<QByteArray, quint64> cycles, totalCycles; // drm-cycles-* (xe)
        qint64 vram = -1;
    };
    static Client parse(const QByteArray &fdinfo);

private:
    std::map<QByteArray, Client> m_clients; // of the previous sample
    QElapsedTimer m_since;
    QString m_renderNode;
    QByteArray m_device; // PCI address of the render node
    double m_gpuPercent = -1;
    qint64 m_vram = -1, m_ram = -1;
};

} // namespace kup
