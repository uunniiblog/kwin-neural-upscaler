// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "overlaywindow.h"

#include <QPainter>
#include <QSurfaceFormat>

namespace KWin
{

OverlayWindow::OverlayWindow()
{
    QSurfaceFormat format;
    format.setAlphaBufferSize(8);
    setFormat(format);
    setFlags(Qt::FramelessWindowHint | Qt::WindowDoesNotAcceptFocus | Qt::BypassWindowManagerHint);
    setTitle(QStringLiteral("kwin-neural-upscaler overlay"));
}

void OverlayWindow::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setCompositionMode(QPainter::CompositionMode_Source);
    p.fillRect(QRect(QPoint(0, 0), size()), Qt::transparent);
}

} // namespace KWin
