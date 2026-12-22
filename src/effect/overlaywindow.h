// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QRasterWindow>

namespace KWin
{

/*
 * Transparent, non-focusable internal window covering an output while a
 * target is presented fullscreen. It never takes keyboard focus
 * (InternalWindow::wantsInput() is false), so the game stays the active
 * window. It exists so that KWin's own pointer focus rests on something
 * without a Wayland surface; the input router then gives pointer focus to the
 * game with a scaling transform. The effect paints the upscaled frame in
 * place of the overlay's (empty) contents.
 */
class OverlayWindow : public QRasterWindow
{
    Q_OBJECT
public:
    OverlayWindow();

protected:
    void paintEvent(QPaintEvent *event) override;
};

} // namespace KWin
