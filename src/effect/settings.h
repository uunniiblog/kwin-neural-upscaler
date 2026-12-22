// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// `kupscale debug on`: log layout changes and painting decisions
inline bool g_kupDebug = false;

#include "upscaler.h"

#include <QString>

namespace KWin
{

enum class PresentMode {
    // Surface when the window buffer is smaller than what the compositor shows
    // (DirectDraw/Wine mode-change emulation), otherwise Fullscreen.
    Auto,
    // Upscale in place: the window keeps its geometry, only its low-res buffer
    // is replaced by the network output. Input is untouched.
    Surface,
    // The native-size window is presented fit to its output on an overlay;
    // pointer input is mapped back to the window.
    Fullscreen,
    // The window is drawn `windowedScale` times larger at its own position;
    // pointer input on the enlarged area is mapped back. Meta + drag moves it.
    Windowed,
    // The game is shown in a separate, ordinary window (kwin-neural-upscaler-frame)
    // with a title bar: moved, resized, maximized and minimized like any other
    // window. The native game window is hidden underneath it.
    Framed,
};

QString modeName(PresentMode mode);
bool parseMode(const QString &s, PresentMode *mode);

struct TargetSettings {
    QString model; // "none" = plain resampling
    QString previewModel = QStringLiteral("auto"); // fast model shown while a heavy model catches up
    PresentMode mode = PresentMode::Auto;
    // What the network sees: "auto" (detect Wine's emulated display mode in
    // fullscreen windows), "full" (whole window), or "WxH" (game resolution;
    // the content rectangle is still detected).
    QString source = QStringLiteral("auto");
    // Window edges that are not part of the game picture: "auto" removes a
    // Win32 menu bar, "off", or "TOP" / "TOP,RIGHT,BOTTOM,LEFT" in pixels
    // of the game window.
    QString crop = QStringLiteral("off");
    PresentMode autoFallback = PresentMode::Fullscreen; // what Auto picks for normal windows
    double windowedScale = 2.0; // <= 0: largest integer factor that fits the output
    // Fullscreen: as big as the output allows. Off: the model's exact 2x
    // output (one pass, no final resize), centered on black; smaller if 2x
    // does not fit.
    bool fillScreen = true;
    kup::UpscalerConfig upscaler;
    // Upscaled frames per second at most (0 = every frame KWin draws, up to
    // the refresh rate). Game frames in between are skipped; the last one is
    // always upscaled.
    int maxFps = 0;
    // Adaptive sync (VRR) while upscaled: KWin's Automatic policy only uses
    // it for fullscreen windows, so a window rule forcing it is written for
    // the game while it is upscaled (NeuralUpscalerEffect::syncVrrRules()).
    bool adaptiveSync = false;
    int settleMs = 150; // quiet time before heavy-model refinement starts
    double refineBudgetMs = 8.0; // GPU time per frame for heavy-model refinement
    double gpuMacPerMs = 1.4e10; // throughput estimate (RX 9070 XT ~1.47e10)
    bool centerOnEnable = true; // fullscreen: keep the native window on-screen
};

} // namespace KWin
