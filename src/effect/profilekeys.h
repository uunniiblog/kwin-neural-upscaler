// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QStringList>

// The settings a profile holds: the Profiles page (how it looks)
inline const QStringList &lookKeys()
{
    static const QStringList keys{QStringLiteral("Model"),        QStringLiteral("PreviewModel"),   QStringLiteral("MaxStages"),
                                  QStringLiteral("MaxFps"),       QStringLiteral("AdaptiveSync"),   QStringLiteral("PerChannel"),
                                  QStringLiteral("Deband"),       QStringLiteral("Filter"),         QStringLiteral("AntiRing"),
                                  QStringLiteral("LinearLight"),  QStringLiteral("SharpPixels"),    QStringLiteral("Crt"),
                                  QStringLiteral("CrtCurvature"), QStringLiteral("CrtBrightness"),  QStringLiteral("RefineBudgetMs"),
                                  QStringLiteral("SettleMs")};
    return keys;
}
