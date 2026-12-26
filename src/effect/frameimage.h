// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <scene/surfaceitem.h>

#include <epoxy/gl.h>

#include <functional>

namespace KWin
{

/*
 * The upscaled image as a part of the frame window (framed mode).
 *
 * On screen the effect paints the image itself. Window screenshots, window
 * screencasts and thumbnails do not go through effects: KWin renders only the
 * window's scene items. This item gives them the image. KWin's items draw
 * buffers, not GL textures, so the image is copied (on the GPU) into one, but
 * only when something of that kind renders the frame.
 */
class FrameImage : public SurfaceItem // KWin's renderer draws it as one
{
public:
    // The texture to show (stored bottom-up) and its size; 0 = nothing.
    using Source = std::function<GLuint(QSize *size)>;

    // The GL context must be current when it is deleted.
    FrameImage(Item *parent, Source source);
    ~FrameImage() override;

    void setRect(const RectF &rect);
    // Off while the effect paints the image itself.
    void setPainted(bool painted) { m_painted = painted; }

    RegionF shape() const override;

protected:
    void preprocess(ItemRenderer *renderer) override;
    WindowQuadList buildQuads(ItemRenderer *renderer) const override;

private:
    bool copy(GLuint texture, const QSize &size);

    Source m_source;
    std::shared_ptr<GLTexture> m_target; // the buffer, to draw into
    bool m_failed = false;
    bool m_painted = true;
    bool m_quadsPainted = true; // what the current quads were built for
};

} // namespace KWin
