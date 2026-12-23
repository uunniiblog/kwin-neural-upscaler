// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "glutil.h"
#include "model.h"

#include <QRect>
#include <QSize>

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace kup
{

/*
 * Runs a vnm model on the GPU with GLES 3.1 compute shaders.
 *
 * Every tensor is an RGBA16F 2D array texture with ceil(C/4) layers. Tensors
 * are kept between runs, so a run only recomputes the region that can be
 * affected by the dirty input rectangle: each op processes its input's dirty
 * rectangle grown by the op's footprint. Everything outside still holds the
 * values computed from the (unchanged) input of earlier runs.
 */
class ConvNet
{
public:
    struct State {
        QSize lr;
        std::map<std::string, GLuint> textures;
        bool valid = false;
        ~State();
    };

    static std::unique_ptr<ConvNet> create(const Model &model, QString *error);
    ~ConvNet();

    std::unique_ptr<State> createState(const QSize &lr) const;

    // Input tensor (lr, inputChannels) and output tensor (2x lr).
    GLuint inputTexture(const State &state) const;
    GLuint outputTexture(const State &state) const;
    int inputChannels() const { return m_inputChannels; }
    int outputChannels() const;
    int receptiveRadius() const { return m_radius; }
    qint64 stateBytes(const State &state) const; // GPU memory of the tensors
    qint64 weightBytes() const { return m_weightBytes; } // ... and of the weights, shared by all states

    // Runs the network for `dirty` (lr coordinates). Returns the output rect
    // (hr coordinates) that changed. An invalid state is always fully computed.
    QRect run(State &state, const QRect &dirty) const;

private:
    struct Tensor {
        int channels = 0;
        bool hr = false;
        int layers() const { return (channels + 3) / 4; }
    };
    struct Exec {
        const Op *op = nullptr;
        GLuint program = 0;
        GLuint weights = 0, bias = 0;
        GLint uRect = -1, uSize = -1, uIlo = -1, uIhi = -1;
        int outBlock = 1; // output layers per invocation (conv)
        int blocks = 1; // dispatch z
        std::vector<GLint> ilo, ihi;
        int grow = 0; // footprint radius in the op's *input* resolution
        bool hrIn = false; // the op's input is a 2x tensor
    };

    bool build(QString *error);
    bool buildConv(Exec &e, QString *error);

    Model m_model;
    std::map<std::string, Tensor> m_tensors;
    std::vector<Exec> m_execs;
    int m_inputChannels = 1;
    int m_radius = 0;
    qint64 m_weightBytes = 0;
};

} // namespace kup
