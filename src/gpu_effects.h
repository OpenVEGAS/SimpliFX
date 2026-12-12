#pragma once

#include "media_engine.h"

#include <QImage>
#include <QSize>
#include <QString>

#include <memory>
#include <vector>

namespace simpli {

// GPU implementation of MediaEngine::applyVideoEffects().
//
// It runs every video effect as a GLSL fragment-shader pass on an offscreen OpenGL context
// (desktop OpenGL 3.3 core, or OpenGL ES 3.0 on Android/iOS), ping-ponging between two
// framebuffers. The shaders are line-by-line ports of the CPU code, so the output matches it.
//
// Threading: create(), render() and destruction must all happen on the same thread (the export
// worker thread). create() hops to the GUI thread internally only to make the QOffscreenSurface,
// which Qt requires on some platforms, so the GUI event loop must not be blocked while it runs.
//
// If anything is unavailable (no GL 3.3/ES 3.0, driver error, shader compile failure) create()
// or render() reports failure and the caller keeps using the CPU path.
// Set SIMPLIFX_DISABLE_GPU=1 to force the CPU path.
class GpuEffectRenderer {
public:
    ~GpuEffectRenderer();

    static std::unique_ptr<GpuEffectRenderer> create(QString *error = nullptr);

    // True if at least one of the effects changes pixels (so a GPU pass is worth setting up).
    static bool hasPixelEffects(const std::vector<VideoEffect> &effects);
    // True if every effect in the list can run on the GPU.
    static bool supports(const std::vector<VideoEffect> &effects);

    // Scales `source` to `outputSize`, then applies `effects` in order. Returns an
    // RGBA8888 image, or a null image on failure (the caller should fall back to the CPU path).
    QImage render(const QImage &source, const std::vector<VideoEffect> &effects, const QSize &outputSize, double timeSeconds = 0.0);

    QString lastError() const;

private:
    GpuEffectRenderer();
    struct Impl;
    std::unique_ptr<Impl> d;
};

} // namespace simpli
