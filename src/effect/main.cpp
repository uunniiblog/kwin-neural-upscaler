// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "neuralupscaler.h"

namespace KWin
{

KWIN_EFFECT_FACTORY_SUPPORTED(NeuralUpscalerEffect,
                              "metadata.json",
                              return NeuralUpscalerEffect::supported();)

} // namespace KWin

#include "main.moc"
