// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <epoxy/gl.h>

#include <QRect>
#include <QString>

#include <string>

namespace kup
{

// GLSL ES 3.10 prelude shared by all compute shaders (KWin uses GLES 3.2).
std::string computeHeader(int localX = 8, int localY = 8);

// Compile + link a compute program. Returns 0 and fills *error on failure.
GLuint compileCompute(const std::string &source, QString *error);

GLuint createTexture2D(GLenum internalFormat, int w, int h);
GLuint createTextureArray(GLenum internalFormat, int w, int h, int layers);

// What a texture of these functions takes, without the driver's padding.
inline qint64 textureBytes(int bytesPerPixel, int w, int h, int layers = 1)
{
    return qint64(bytesPerPixel) * w * h * layers;
}

inline int divUp(int a, int b)
{
    return (a + b - 1) / b;
}

void dispatch(const QRect &rect, int z = 1, int local = 8);
void barrier();

// Saves and restores the bits of GL state the upscaler touches, so it can run
// in the middle of KWin's frame without disturbing the compositor.
class GLStateGuard
{
public:
    GLStateGuard();
    ~GLStateGuard();

private:
    GLint m_program = 0;
    GLint m_activeTexture = 0;
    GLint m_tex2D[4] = {};
    GLint m_tex2DArray[4] = {};
    GLint m_ssbo = 0;
};

} // namespace kup
