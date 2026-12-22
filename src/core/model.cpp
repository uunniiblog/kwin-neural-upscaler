// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "model.h"

#include <algorithm>
#include <map>

#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <cstring>

namespace kup
{

static bool parseAct(const QString &s, Act *act)
{
    if (s.isEmpty() || s == QLatin1String("none")) {
        *act = Act::None;
    } else if (s == QLatin1String("relu")) {
        *act = Act::Relu;
    } else if (s == QLatin1String("lrelu")) {
        *act = Act::LRelu;
    } else if (s == QLatin1String("silu")) {
        *act = Act::Silu;
    } else if (s == QLatin1String("clamp01")) {
        *act = Act::Clamp01;
    } else if (s == QLatin1String("prelu")) {
        *act = Act::PRelu;
    } else if (s == QLatin1String("mpsilu")) {
        *act = Act::MPSilu;
    } else {
        return false;
    }
    return true;
}

std::optional<Model> Model::load(const QString &path, QString *error)
{
    auto fail = [&](const QString &msg) -> std::optional<Model> {
        if (error) {
            *error = path + QLatin1String(": ") + msg;
        }
        return std::nullopt;
    };

    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        return fail(f.errorString());
    }
    const QByteArray data = f.readAll();
    if (data.size() < 8 || std::memcmp(data.constData(), "VNM1", 4) != 0) {
        return fail(QStringLiteral("not a VNM1 model"));
    }
    quint32 jsonLen;
    std::memcpy(&jsonLen, data.constData() + 4, 4); // little endian hosts only
    if (qsizetype(8 + jsonLen) > data.size()) {
        return fail(QStringLiteral("truncated header"));
    }
    QJsonParseError perr;
    const QJsonDocument doc = QJsonDocument::fromJson(data.mid(8, jsonLen), &perr);
    if (!doc.isObject()) {
        return fail(QStringLiteral("bad json: ") + perr.errorString());
    }
    qsizetype pos = 8 + jsonLen;
    pos += (16 - pos % 16) % 16;
    const qsizetype nfloats = (data.size() - pos) / 4;

    const QJsonObject root = doc.object();
    Model m;
    m.path = path;
    m.name = root.value(QLatin1String("name")).toString(QFileInfo(path).completeBaseName());
    m.family = root.value(QLatin1String("family")).toString();
    m.description = root.value(QLatin1String("description")).toString();
    const QString color = root.value(QLatin1String("color")).toString();
    if (color == QLatin1String("ycbcr709")) {
        m.color = ColorMode::YCbCr709;
    } else if (color == QLatin1String("ycbcr601")) {
        m.color = ColorMode::YCbCr601;
    } else if (color == QLatin1String("ycgco")) {
        m.color = ColorMode::YCgCo;
    } else if (color == QLatin1String("rgb")) {
        m.color = ColorMode::Rgb;
    } else {
        return fail(QStringLiteral("unknown color mode ") + color);
    }
    if (root.value(QLatin1String("scale")).toInt(2) != 2) {
        return fail(QStringLiteral("only 2x models are supported"));
    }
    m.inputChannels = root.value(QLatin1String("input_channels")).toInt(1);
    if ((m.color == ColorMode::Rgb) != (m.inputChannels == 3) || (m.inputChannels != 1 && m.inputChannels != 3)) {
        return fail(QStringLiteral("inconsistent input_channels/color"));
    }
    m.input = root.value(QLatin1String("input")).toString(QStringLiteral("in")).toStdString();
    m.output = root.value(QLatin1String("output")).toString().toStdString();

    const QJsonArray ops = root.value(QLatin1String("ops")).toArray();
    for (const QJsonValue &v : ops) {
        const QJsonObject o = v.toObject();
        const QString type = o.value(QLatin1String("op")).toString();
        Op op;
        if (!parseAct(o.value(QLatin1String("act")).toString(), &op.act)) {
            return fail(QStringLiteral("unknown activation"));
        }
        op.alpha = float(o.value(QLatin1String("alpha")).toDouble(0.0));
        op.out = o.value(QLatin1String("out")).toString().toStdString();
        if (type == QLatin1String("conv")) {
            op.type = Op::Type::Conv;
            op.in = o.value(QLatin1String("in")).toString().toStdString();
            op.cin = o.value(QLatin1String("cin")).toInt();
            op.cout = o.value(QLatin1String("cout")).toInt();
            op.k = o.value(QLatin1String("k")).toInt();
            op.dil = o.value(QLatin1String("dil")).toInt(1);
            op.groups = o.value(QLatin1String("groups")).toInt(1);
            op.pad = o.value(QLatin1String("pad")).toString() == QLatin1String("replicate") ? Pad::Replicate : Pad::Zero;
            if (!parseAct(o.value(QLatin1String("in_act")).toString(), &op.inAct) || op.inAct == Act::PRelu) {
                return fail(QStringLiteral("unknown input activation"));
            }
            op.wOff = o.value(QLatin1String("w")).toInteger(-1);
            op.bOff = o.value(QLatin1String("b")).toInteger(-1);
            if (op.k < 1 || op.k % 2 == 0 || op.groups < 1 || op.cin % op.groups || op.cout % op.groups) {
                return fail(QStringLiteral("bad conv parameters"));
            }
            const long wn = long(op.cout) * (op.cin / op.groups) * op.k * op.k;
            if (op.wOff < 0 || op.wOff + wn > nfloats || (op.bOff >= 0 && op.bOff + op.cout > nfloats)) {
                return fail(QStringLiteral("weights out of range"));
            }
            if (op.act == Act::PRelu) {
                op.alphaOff = o.value(QLatin1String("alpha_w")).toInteger(-1);
                if (op.alphaOff < 0 || op.alphaOff + op.cout > nfloats) {
                    return fail(QStringLiteral("prelu slopes out of range"));
                }
            }
        } else if (op.act == Act::PRelu) {
            return fail(QStringLiteral("prelu is only supported after a conv"));
        } else if (type == QLatin1String("add")) {
            op.type = Op::Type::Add;
            op.in = o.value(QLatin1String("a")).toString().toStdString();
            op.in2 = o.value(QLatin1String("b")).toString().toStdString();
            op.wa = float(o.value(QLatin1String("wa")).toDouble(1.0));
            op.wb = float(o.value(QLatin1String("wb")).toDouble(1.0));
            op.clip = float(o.value(QLatin1String("clip")).toDouble(0.0));
        } else if (type == QLatin1String("d2s")) {
            op.type = Op::Type::D2S;
            op.in = o.value(QLatin1String("in")).toString().toStdString();
            op.dcr = o.value(QLatin1String("mode")).toString(QStringLiteral("DCR")) == QLatin1String("DCR");
        } else if (type == QLatin1String("base2x")) {
            op.type = Op::Type::Base2x;
            op.in = o.value(QLatin1String("in")).toString().toStdString();
            op.kind = o.value(QLatin1String("kind")).toString().toStdString();
            if (op.kind != "bilinear" && op.kind != "blurbilinear" && op.kind != "edi" && op.kind != "nearest" && op.kind != "bicubic") {
                return fail(QStringLiteral("unknown base2x kind"));
            }
        } else if (type == QLatin1String("rmsnorm")) {
            op.type = Op::Type::RmsNorm;
            op.in = o.value(QLatin1String("in")).toString().toStdString();
            op.eps = float(o.value(QLatin1String("eps")).toDouble(1e-4));
            op.cin = o.value(QLatin1String("channels")).toInt(0); // the mean's divisor (0: the tensor's channels)
        } else {
            return fail(QStringLiteral("unknown op ") + type);
        }
        m.ops.push_back(std::move(op));
    }
    if (m.ops.empty() || m.output.empty()) {
        return fail(QStringLiteral("empty model"));
    }
    m.weights.resize(nfloats);
    std::memcpy(m.weights.data(), data.constData() + pos, nfloats * 4);
    return m;
}

double Model::macsPerPixel() const
{
    std::map<std::string, bool> hr{{input, false}};
    double macs = 0;
    for (const Op &op : ops) {
        const bool inHr = hr[op.in];
        bool outHr = inHr;
        if (op.type == Op::Type::Conv) {
            macs += double(op.cin / std::max(1, op.groups)) * op.cout * op.k * op.k * (inHr ? 4.0 : 1.0);
        } else if (op.type == Op::Type::D2S || op.type == Op::Type::Base2x) {
            outHr = true;
        }
        hr[op.out] = outHr;
    }
    return macs;
}

} // namespace kup
