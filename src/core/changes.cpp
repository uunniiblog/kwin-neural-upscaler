// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "changes.h"

#include <string>

namespace kup
{

bool ChangeDetector::init(QString *error)
{
    std::string s = computeHeader(tileSize, tileSize);
    s += "layout(binding = 0) uniform highp sampler2D u_cur;\n"
         "layout(binding = 1) uniform highp sampler2D u_prev;\n"
         "layout(rgba8, binding = 0) writeonly uniform highp image2D u_store;\n"
         "layout(std430, binding = 0) buffer Flags { uint flags[]; };\n"
         "uniform ivec4 u_rect; // tile-aligned area, top-down\n"
         "uniform ivec2 u_size;\n"
         "uniform int u_flip;\n"
         "uniform int u_tilesX;\n"
         "shared bool s_changed;\n"
         "void main() {\n"
         "  if (gl_LocalInvocationIndex == 0u) s_changed = false;\n"
         "  barrier();\n"
         "  ivec2 p = u_rect.xy + ivec2(gl_GlobalInvocationID.xy);\n"
         "  if (p.x < u_rect.x + u_rect.z && p.y < u_rect.y + u_rect.w && p.x < u_size.x && p.y < u_size.y) {\n"
         "    ivec2 q = ivec2(p.x, u_flip != 0 ? u_size.y - 1 - p.y : p.y);\n"
         "    vec4 c = texelFetch(u_cur, q, 0);\n"
         "    if (c != texelFetch(u_prev, q, 0)) { s_changed = true; imageStore(u_store, q, c); }\n"
         "  }\n"
         "  barrier();\n"
         "  if (gl_LocalInvocationIndex == 0u && s_changed) {\n"
         "    ivec2 t = p / " + std::to_string(tileSize) + ";\n"
         "    flags[t.y * u_tilesX + t.x] = 1u;\n"
         "  }\n"
         "}\n";
    m_program = compileCompute(s, error);
    return m_program != 0;
}

ChangeDetector::~ChangeDetector()
{
    if (m_program) {
        glDeleteProgram(m_program);
    }
    if (m_buffer) {
        glDeleteBuffers(1, &m_buffer);
    }
}

QRegion ChangeDetector::run(GLuint current, GLuint previous, const QSize &size, bool flipY, const QRect &areaIn)
{
    const QRect area = areaIn & QRect(QPoint(0, 0), size);
    if (area.isEmpty()) {
        return QRegion();
    }
    const int tilesX = divUp(size.width(), tileSize), tilesY = divUp(size.height(), tileSize);
    const int count = tilesX * tilesY;

    GLStateGuard guard;
    if (count > m_capacity) {
        if (m_buffer) {
            glDeleteBuffers(1, &m_buffer);
        }
        glGenBuffers(1, &m_buffer);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_buffer);
        glBufferData(GL_SHADER_STORAGE_BUFFER, count * sizeof(uint32_t), nullptr, GL_DYNAMIC_READ);
        m_capacity = count;
        m_zeros.assign(count, 0);
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_buffer);
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, count * sizeof(uint32_t), m_zeros.data());

    // tile-aligned so each work group covers exactly one tile
    const int tx0 = area.left() / tileSize, ty0 = area.top() / tileSize;
    const int tx1 = area.right() / tileSize, ty1 = area.bottom() / tileSize;
    const QRect aligned(tx0 * tileSize, ty0 * tileSize, (tx1 - tx0 + 1) * tileSize, (ty1 - ty0 + 1) * tileSize);

    glUseProgram(m_program);
    glUniform4i(glGetUniformLocation(m_program, "u_rect"), aligned.x(), aligned.y(), aligned.width(), aligned.height());
    glUniform2i(glGetUniformLocation(m_program, "u_size"), size.width(), size.height());
    glUniform1i(glGetUniformLocation(m_program, "u_flip"), flipY ? 1 : 0);
    glUniform1i(glGetUniformLocation(m_program, "u_tilesX"), tilesX);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, current);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, previous);
    glBindImageTexture(0, previous, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, m_buffer);
    glDispatchCompute(tx1 - tx0 + 1, ty1 - ty0 + 1, 1);
    glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);

    QRegion changed;
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_buffer);
    const auto *flags = static_cast<const uint32_t *>(glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, count * sizeof(uint32_t), GL_MAP_READ_BIT));
    if (!flags) {
        return area; // be conservative
    }
    for (int ty = ty0; ty <= ty1; ++ty) {
        int run = -1;
        for (int tx = tx0; tx <= tx1 + 1; ++tx) {
            const bool set = tx <= tx1 && flags[ty * tilesX + tx];
            if (set && run < 0) {
                run = tx;
            } else if (!set && run >= 0) {
                changed += QRect(run * tileSize, ty * tileSize, (tx - run) * tileSize, tileSize);
                run = -1;
            }
        }
    }
    glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
    return changed & area;
}

} // namespace kup
