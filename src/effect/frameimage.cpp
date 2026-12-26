// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "frameimage.h"
#include "log.h"

#include <compositor.h>
#include <core/graphicsbufferallocator.h>
#include <core/renderdevice.h>
#include <opengl/eglcontext.h>
#include <opengl/egldisplay.h>
#include <opengl/gltexture.h>
#include <scene/itemrenderer.h>

#include <drm_fourcc.h>

namespace KWin
{

FrameImage::FrameImage(Item *parent, Source source)
    : SurfaceItem(parent)
    , m_source(std::move(source))
{
}

FrameImage::~FrameImage() = default;

void FrameImage::setRect(const RectF &rect)
{
    setPosition(rect.topLeft());
    setDestinationSize(rect.size());
}

RegionF FrameImage::shape() const
{
    return RegionF(rect());
}

bool FrameImage::copy(GLuint texture, const QSize &size)
{
    if (!m_target || m_target->size() != size) {
        m_target.reset();
        setBuffer(nullptr, FileDescriptor{});
        RenderDevice *device = Compositor::self()->primaryDevice();
        EglContext *context = EglContext::currentContext();
        const uint32_t format = DRM_FORMAT_XBGR8888; // no alpha
        GraphicsBuffer *buffer = context && device->allocator()
            ? device->allocator()->allocate(GraphicsBufferOptions{
                  .size = size,
                  .format = format,
                  .modifiers = device->eglDisplay()->nonExternalOnlySupportedDrmFormats().value(format),
              })
            : nullptr;
        if (!buffer) {
            return false;
        }
        if (const DmaBufAttributes *attributes = buffer->dmabufAttributes()) {
            m_target = context->importDmaBufAsTexture(*attributes);
        }
        if (m_target) {
            setBuffer(buffer, FileDescriptor{});
            setBufferSourceBox(RectF(QPointF(0, 0), QSizeF(size)));
        }
        buffer->drop(); // deleted with the last reference: this item's
        if (!m_target) {
            return false;
        }
    }

    // KWin is in the middle of rendering: leave its state as it was
    GLint read = 0, draw = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
    const bool scissor = glIsEnabled(GL_SCISSOR_TEST);
    glDisable(GL_SCISSOR_TEST);
    GLuint fbos[2];
    glGenFramebuffers(2, fbos);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbos[0]);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbos[1]);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, m_target->target(), m_target->texture(), 0);
    const bool ok = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE
        && glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (ok) {
        // buffers are stored top-down
        glBlitFramebuffer(0, 0, size.width(), size.height(), 0, size.height(), size.width(), 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, read);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw);
    glDeleteFramebuffers(2, fbos);
    if (scissor) {
        glEnable(GL_SCISSOR_TEST);
    }
    // KWin reads the buffer through another texture object
    glFlush();
    return ok;
}

void FrameImage::preprocess(ItemRenderer *renderer)
{
    bool painted = false;
    // the upscaler's textures exist on the primary GPU only
    if (m_painted && !m_failed && renderer->renderDevice() == Compositor::self()->primaryDevice()) {
        QSize size;
        const GLuint texture = m_source(&size);
        if (texture && !size.isEmpty()) {
            painted = copy(texture, size);
            if (!painted) {
                kuplog::warning("no buffer for the frame's image: window screenshots of the frame stay black");
                m_failed = true;
            }
        }
    }
    if (painted) {
        SurfaceItem::preprocess(renderer);
    }
    if (painted != m_quadsPainted) {
        m_quadsPainted = painted;
        discardQuads();
    }
}

WindowQuadList FrameImage::buildQuads(ItemRenderer *renderer) const
{
    if (!m_quadsPainted || size().isEmpty()) {
        return {};
    }
    return SurfaceItem::buildQuads(renderer);
}

} // namespace KWin
