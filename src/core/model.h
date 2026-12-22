// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QString>

#include <optional>
#include <string>
#include <vector>

namespace kup
{

enum class Act {
    None,
    Relu,
    LRelu,
    Silu,
    Clamp01,
    PRelu, // conv only: a learned slope per output channel (Op::alphaOff)
    MPSilu, // magnitude-preserving SiLU (EDM2): silu(x) / 0.596
};

enum class Pad {
    Zero,
    Replicate,
};

enum class ColorMode {
    YCbCr709, // luma models
    YCbCr601,
    YCgCo,
    Rgb, // model consumes/produces RGB directly
};

struct Op {
    enum class Type {
        Conv,
        Add,
        D2S,
        Base2x,
        RmsNorm, // x / (eps + sqrt(mean of x^2 over the channels)), per pixel
    } type;
    std::string in, in2, out; // in2: second operand of Add
    // conv
    int cin = 0, cout = 0, k = 1, dil = 1, groups = 1;
    Pad pad = Pad::Zero;
    long wOff = -1, bOff = -1;
    // activation (conv/add/d2s)
    Act act = Act::None;
    Act inAct = Act::None; // conv: applied to the inputs (pre-activation)
    // add: out = act(clip(a * wa + b * wb))
    float wa = 1.f, wb = 1.f, clip = 0.f;
    // rmsnorm
    float eps = 0.f;
    float alpha = 0.f;
    long alphaOff = -1; // prelu: cout slopes in the weights
    // d2s
    bool dcr = true;
    // base2x
    std::string kind;
};

struct Model {
    QString path;
    QString name;
    QString family;
    QString description;
    ColorMode color = ColorMode::YCbCr709;
    int inputChannels = 1;
    std::string input = "in";
    std::string output;
    std::vector<Op> ops;
    std::vector<float> weights;

    long paramCount() const { return long(weights.size()); }
    // Multiply-accumulates per low-resolution input pixel (cost estimate).
    double macsPerPixel() const;
    static std::optional<Model> load(const QString &path, QString *error);
};

} // namespace kup
