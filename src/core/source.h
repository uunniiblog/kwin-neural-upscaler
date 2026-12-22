// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "glutil.h"

#include <QImage>
#include <QPointF>
#include <QRect>
#include <QRectF>
#include <QSize>

namespace kup
{

/*
 * Recovering the game's real frame from what the compositor gets.
 *
 * Old games that change the display mode (DirectDraw SetDisplayMode,
 * ChangeDisplaySettings) are emulated by Wine at the desktop resolution: the
 * X11 driver draws the 640x480 frame unscaled into a corner of a fullscreen
 * window, the Wayland driver scales it up itself (linear interpolation) into
 * a pillarboxed area. Upscaling that buffer directly would feed the network
 * black bars or an already blurred image; instead the content rectangle and
 * the game's native resolution are detected and the native frame is
 * recovered (exactly for replication, up to rounding for interpolation).
 */
struct SourceDetection {
    bool ok = false; // content found
    bool confident = false; // native size proven by the scaling pattern (or a 1:1 standard mode)
    QRect content; // content rectangle in the image (top-down)
    QSize native; // game resolution
    bool linear = false; // content was scaled with linear interpolation (else pixel replication or 1:1)
    // linear: where native sample 0 lies, in pixels from the content edge
    // (sample p at p * scale + phase). Scalers differ: 0.5 * scale - 0.5
    // when pixel centres are aligned, 0 when the corners are.
    QPointF phase;
};

// img: top-down RGBA8888.
SourceDetection detectSource(const QImage &img);

// A Win32 menu bar (File, Edit, ...) that Wine draws at the top of a game's
// window, above the game picture: returns its height in pixels, or 0.
// top: the top rows of the window (top-down RGBA8888, at least 64 rows,
// full width); windowSize: the whole window. Only a light, mostly uniform
// strip with some text, ending in a clear change, whose removal leaves a
// standard game size or aspect ratio, counts.
int detectMenuBar(const QImage &top, const QSize &windowSize);
// The sunken Win32 client edge around the picture below a menu bar ending
// at row top: its width on each side (0 if there is none).
int detectClientEdge(const QImage &img, int top);

// Extracts the game frame: `region` (source pixels, top-down) holds a dstSize
// frame scaled up by replication (linear = false) or linear interpolation
// (linear = true, samples at `phase`, see SourceDetection; the original
// samples are recovered by extrapolating the linear segments next to each
// sample position). Output top-down, restricted to dstDirty.
class SourceExtractor
{
public:
    bool init(QString *error);
    ~SourceExtractor();
    void run(GLuint src, const QSize &srcSize, bool srcFlipY, const QRectF &region, bool linear, const QPointF &phase, GLuint dst,
             const QSize &dstSize, const QRect &dstDirty);

private:
    GLuint m_program = 0;
};

} // namespace kup
