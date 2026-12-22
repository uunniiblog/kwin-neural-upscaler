// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "glutil.h"

#include <vector>

namespace kup
{

std::string computeHeader(int localX, int localY)
{
    return "#version 310 es\n"
           "precision highp float;\n"
           "precision highp int;\n"
           "precision highp sampler2D;\n"
           "precision highp sampler2DArray;\n"
           "precision highp image2D;\n"
           "precision highp image2DArray;\n"
           "layout(local_size_x = "
        + std::to_string(localX) + ", local_size_y = " + std::to_string(localY) + ", local_size_z = 1) in;\n";
}

GLuint compileCompute(const std::string &source, QString *error)
{
    const GLuint sh = glCreateShader(GL_COMPUTE_SHADER);
    const char *src = source.c_str();
    glShaderSource(sh, 1, &src, nullptr);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        GLint len = 0;
        glGetShaderiv(sh, GL_INFO_LOG_LENGTH, &len);
        std::vector<char> log(std::max(len, 1));
        glGetShaderInfoLog(sh, len, nullptr, log.data());
        if (error) {
            *error = QStringLiteral("compute shader compile failed: ") + QString::fromUtf8(log.data())
                + QStringLiteral("\n--- source ---\n") + QString::fromStdString(source);
        }
        glDeleteShader(sh);
        return 0;
    }
    const GLuint prog = glCreateProgram();
    glAttachShader(prog, sh);
    glLinkProgram(prog);
    glDeleteShader(sh);
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        GLint len = 0;
        glGetProgramiv(prog, GL_INFO_LOG_LENGTH, &len);
        std::vector<char> log(std::max(len, 1));
        glGetProgramInfoLog(prog, len, nullptr, log.data());
        if (error) {
            *error = QStringLiteral("compute program link failed: ") + QString::fromUtf8(log.data());
        }
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

static void setNearest(GLenum target)
{
    glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

GLuint createTexture2D(GLenum internalFormat, int w, int h)
{
    GLuint t = 0;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexStorage2D(GL_TEXTURE_2D, 1, internalFormat, w, h);
    setNearest(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, 0);
    return t;
}

GLuint createTextureArray(GLenum internalFormat, int w, int h, int layers)
{
    GLuint t = 0;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D_ARRAY, t);
    glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, internalFormat, w, h, layers);
    setNearest(GL_TEXTURE_2D_ARRAY);
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    return t;
}

void dispatch(const QRect &rect, int z, int local)
{
    if (rect.isEmpty() || z <= 0) {
        return;
    }
    glDispatchCompute(divUp(rect.width(), local), divUp(rect.height(), local), z);
}

void barrier()
{
    glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_FRAMEBUFFER_BARRIER_BIT
                    | GL_TEXTURE_UPDATE_BARRIER_BIT);
}

GLStateGuard::GLStateGuard()
{
    glGetIntegerv(GL_CURRENT_PROGRAM, &m_program);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &m_activeTexture);
    for (int i = 0; i < 4; ++i) {
        glActiveTexture(GL_TEXTURE0 + i);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &m_tex2D[i]);
        glGetIntegerv(GL_TEXTURE_BINDING_2D_ARRAY, &m_tex2DArray[i]);
    }
    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &m_ssbo);
}

GLStateGuard::~GLStateGuard()
{
    for (int i = 0; i < 4; ++i) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, m_tex2D[i]);
        glBindTexture(GL_TEXTURE_2D_ARRAY, m_tex2DArray[i]);
    }
    glActiveTexture(m_activeTexture);
    // Image units are left bound: KWin never uses image load/store.
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, 0);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, 0);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_ssbo);
    glUseProgram(m_program);
}

} // namespace kup
