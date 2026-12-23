// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "convnet.h"

#include <QPointF>
#include <QRect>
#include <QSize>

#include <memory>
#include <vector>

namespace kup
{

enum class Filter {
    Lanczos, // Lanczos-3: sharpest, slight halos at hard edges
    Bilinear,
    Nearest,
    CatmullRom, // bicubic (B=0, C=0.5): nearly as sharp, less halo
};

// A CRT look, drawn instead of the final resize (see Upscaler::crt()).
enum class Crt {
    Off,
    Subtle, // soft scanlines only
    Monitor, // PC monitor: thin scanlines, fine aperture grille
    Tv, // strong scanlines, slot mask, glow
};

enum class CrtCurve {
    Off,
    Light, // a slight bulge, ~3% at the corners
    Strong, // a CRT tube's bulge, ~7% at the corners
};

inline double crtCurveAmount(CrtCurve c)
{
    return c == CrtCurve::Strong ? 0.105 : c == CrtCurve::Light ? 0.045 : 0.0;
}

// Curved-screen mapping of the CRT look: output position (0..1, top-down)
// -> image position, a round bulge corrected for the aspect ratio (w / h).
// Shared by the shader (warp()) and by pointer input.
inline QPointF crtWarp(const QPointF &uv, double amount, double aspect)
{
    double x = (uv.x() - 0.5) * aspect, y = uv.y() - 0.5;
    const double f = 1.0 + amount * (x * x + y * y);
    x *= f;
    y *= f;
    return QPointF(x / aspect + 0.5, y + 0.5);
}

struct UpscalerConfig {
    // Maximum number of chained 2x network passes (2 = up to 4x).
    int maxStages = 2;
    // Another 2x pass is added while target/current exceeds this ratio.
    double stageThreshold = 1.2;
    // Luma models only: run the network on R, G and B separately instead of
    // luma + bilinear chroma (3x the cost, no colour fringes on thin text).
    bool perChannel = false;
    // Final resampling filter to the target size.
    Filter filter = Filter::Lanczos;
    // Clamp each resampled pixel to the range of the source pixels under the
    // filter's main lobe: removes the light/dark halos (ringing) next to
    // hard edges.
    bool antiRing = false;
    // Resample in linear light (sRGB decoded) instead of on the stored
    // values: thin dark lines and text keep their weight when shrinking.
    bool linearLight = false;
    // Without a network (model "none"): nearest by the largest whole factor,
    // then bilinear for the remainder: even, crisp pixels at any scale.
    bool sharpPixels = false;
    // CRT look instead of the final resize: scanlines on the input's lines
    // (the game's real resolution), with any model.
    Crt crt = Crt::Off;
    // Only used while crt is not Off; the defaults give the full tube look
    // as soon as a CRT look is chosen.
    CrtCurve crtCurve = CrtCurve::Strong; // with rounded corners and darker edges
    int crtBrightness = 130; // percent: above 100 brightens (highlights clip)
    // Smooth colour banding (gradients in 16-bit colour or compressed
    // backgrounds) before the network: 0 off, 1 low, 2 medium, 3 high.
    int deband = 0;
};

/*
 * RGB image in -> network-upscaled RGB image of an arbitrary size out.
 *
 *   input (RGBA8, top-down or bottom-up)
 *     -> [stage: extract planes -> ConvNet 2x -> merge to RGB] x N
 *     -> separable resample to the target size (RGBA8)
 *
 * All intermediate textures are cached; process() only recomputes what the
 * dirty rectangle can influence.
 */
class Upscaler
{
public:
    // net may be null: the upscaler then only resamples (model just selects the colour mode).
    static std::unique_ptr<Upscaler> create(std::shared_ptr<const ConvNet> net, const Model &model,
                                            const UpscalerConfig &config, QString *error);
    ~Upscaler();

    // dirty: input rectangle (top-down image coordinates) that changed.
    // outDirty: receives the output rectangle (top-down) that changed.
    // Returns the output texture (RGBA8, outSize), or 0 on error.
    GLuint process(GLuint input, const QSize &inSize, bool inFlipY, const QRect &dirty, const QSize &outSize,
                   bool outFlipY, QRect *outDirty);

    // Allocate for the given geometry and mark everything as computed without
    // computing it. Callers then process() the whole input in pieces (tiles);
    // once every input pixel was covered by a dirty rect the result is exact.
    void reset(const QSize &inSize, bool inFlipY, const QSize &outSize, bool outFlipY);

    GLuint outputTexture() const { return m_output; }
    QSize outputSize() const { return m_outSize; }
    int stageCount() const { return int(m_stages.size()); }
    void invalidate() { m_valid = false; }
    // GPU memory of all the images (not the network's weights)
    qint64 memoryBytes() const;
    const UpscalerConfig &config() const { return m_config; }

private:
    struct Stage {
        QSize lr;
        std::vector<std::unique_ptr<ConvNet::State>> states; // 1, or 3 when perChannel
        GLuint chroma = 0; // luma mode: lr chroma planes
        GLuint rgb = 0; // RGBA16F, 2x lr
        ~Stage();
    };

    bool init(QString *error);
    static std::string crtShader();
    static std::string debandShader();
    QRect deband(GLuint input, const QSize &inSize, bool inFlip, const QRect &dirty);
    void rebuild(const QSize &inSize, const QSize &outSize);
    void releaseTargets();
    QRect resample(GLuint src, const QSize &srcSize, bool srcFlip, const QRect &srcDirty);
    QRect crt(GLuint src, const QSize &srcSize, bool srcFlip, const QRect &srcDirty);

    std::shared_ptr<const ConvNet> m_net;
    ColorMode m_color = ColorMode::YCbCr709;
    UpscalerConfig m_config;
    bool m_perChannel = false;

    GLuint m_extract = 0, m_merge = 0, m_resampleH = 0, m_resampleV = 0, m_crt = 0, m_deband = 0;
    GLuint m_debanded = 0; // RGBA16F, input size
    std::vector<std::unique_ptr<Stage>> m_stages;
    GLuint m_tmp = 0; // horizontal resample result
    QSize m_tmpSize;
    GLuint m_output = 0;
    QSize m_inSize, m_outSize;
    bool m_inFlip = false, m_outFlip = false;
    bool m_valid = false;
};

} // namespace kup
