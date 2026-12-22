// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "glutil.h"

#include <QRegion>
#include <QSize>

#include <vector>

namespace kup
{

/*
 * Finds what really changed between two frames.
 *
 * Clients often report far more damage than they changed (Wine's Wayland
 * driver damages the whole surface on every commit), and every damaged input
 * pixel costs a network evaluation of its whole receptive field. This compares
 * the two frames on the GPU in tiles and reads back one flag per tile.
 */
class ChangeDetector
{
public:
    bool init(QString *error);
    ~ChangeDetector();

    // Both textures have `size`; only `area` is compared. Returns the changed
    // tiles (clipped to area) and copies the changed pixels of `current` into
    // `previous` (an RGBA8 texture). Both use the same orientation; `flipY` =
    // stored bottom-up (the result is top-down).
    QRegion run(GLuint current, GLuint previous, const QSize &size, bool flipY, const QRect &area);

    static constexpr int tileSize = 16;

private:
    GLuint m_program = 0;
    GLuint m_buffer = 0;
    int m_capacity = 0;
    std::vector<uint32_t> m_zeros;
};

} // namespace kup
