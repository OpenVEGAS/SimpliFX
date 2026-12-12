#include "gpu_effects.h"

#include <QColor>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLFramebufferObject>
#include <QOpenGLFunctions>
#include <QOpenGLShaderProgram>
#include <QOpenGLVertexArrayObject>
#include <QSurfaceFormat>
#include <QThread>
#include <QVector2D>
#include <QVector4D>

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <memory>

namespace simpli {
namespace {

constexpr int kMaxGradientStops = 32;
constexpr double kPi = 3.14159265358979323846;

// ---------------------------------------------------------------------------------------------
// Shader sources. They are written for GLSL 3.30 core and GLSL ES 3.00 at once; the #version line
// and precision qualifiers are prepended at runtime.
//
// Coordinate convention: row 0 of every texture is the TOP image row (QImage order). Shaders use
// gl_FragCoord / texelFetch with the same row index everywhere and never flip, so the result can
// be read back with glReadPixels and used as a QImage as-is. "Pixel index" below means the integer
// column/row of a pixel, exactly like x and y in the CPU loops.
// ---------------------------------------------------------------------------------------------

const char *kVertexShader = R"GLSL(
void main() {
    // One oversized triangle covering the viewport, generated from gl_VertexID (no vertex buffer).
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)GLSL";

const char *kFragmentCommon = R"GLSL(
uniform sampler2D uTex;
uniform vec2 uSize;          // output size in pixels
out vec4 fragColor;

ivec2 pixelCoord() { return ivec2(gl_FragCoord.xy); }
vec4 fetch(ivec2 p) { return texelFetch(uTex, clamp(p, ivec2(0), ivec2(uSize) - ivec2(1)), 0); }
// Same as the CPU's qRound(): round half up.
ivec2 roundToPixel(vec2 v) { return ivec2(floor(clamp(v, vec2(-65536.0), vec2(65536.0)) + 0.5)); }
)GLSL";

const char *kBlit = R"GLSL(
void main() {
    fragColor = texture(uTex, gl_FragCoord.xy / uSize);
}
)GLSL";

const char *kHslAdjust = R"GLSL(
uniform float uHue;
uniform float uSat;
uniform float uLum;

vec3 rgb2hsl(vec3 c, out bool chromatic) {
    float mx = max(c.r, max(c.g, c.b));
    float mn = min(c.r, min(c.g, c.b));
    float l = (mx + mn) * 0.5;
    float d = mx - mn;
    float h = 0.0;
    float s = 0.0;
    chromatic = d > 1e-6;
    if (chromatic) {
        s = l <= 0.5 ? d / (mx + mn) : d / (2.0 - mx - mn);
        if (mx == c.r)      h = mod((c.g - c.b) / d, 6.0);
        else if (mx == c.g) h = (c.b - c.r) / d + 2.0;
        else                h = (c.r - c.g) / d + 4.0;
        h /= 6.0;
    }
    return vec3(h, s, l);
}

vec3 hsl2rgb(vec3 hsl) {
    float a = hsl.y * min(hsl.z, 1.0 - hsl.z);
    vec3 k = mod(vec3(0.0, 8.0, 4.0) + hsl.x * 12.0, 12.0);
    return hsl.z - a * max(vec3(-1.0), min(min(k - 3.0, 9.0 - k), vec3(1.0)));
}

void main() {
    vec4 px = fetch(pixelCoord());
    bool chromatic;
    vec3 hsl = rgb2hsl(px.rgb, chromatic);
    if (chromatic) hsl.x = fract(hsl.x + uHue);      // achromatic pixels have no hue, as on the CPU
    hsl.y = clamp(hsl.y * uSat, 0.0, 1.0);
    hsl.z = clamp(hsl.z * uLum, 0.0, 1.0);
    fragColor = vec4(hsl2rgb(hsl), px.a);
}
)GLSL";

const char *kColorCorrectorSecondary = R"GLSL(
uniform vec2 uRot;   // cos, sin of the hue angle
void main() {
    vec4 px = fetch(pixelCoord());
    vec3 c = px.rgb;
    float luma = dot(c, vec3(0.299, 0.587, 0.114));
    float u = dot(c, vec3(-0.14713, -0.28886, 0.436));
    float v = dot(c, vec3(0.615, -0.51499, -0.10001));
    float ru = u * uRot.x - v * uRot.y;
    float rv = u * uRot.y + v * uRot.x;
    vec3 o = vec3(luma + 1.13983 * rv,
                  luma - 0.39465 * ru - 0.58060 * rv,
                  luma + 2.03211 * ru);
    fragColor = vec4(clamp(o, 0.0, 1.0), px.a);
}
)GLSL";

const char *kLabAdjust = R"GLSL(
uniform float uLightness;
uniform float uA;
uniform float uB;
uniform float uInvert;
uniform float uDesaturate;
float toLinear(float c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
float toSrgb(float c) { c = max(c, 0.0); return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055; }
float labF(float t) { return t > 0.0088564517 ? pow(t, 1.0 / 3.0) : 7.787037 * t + 0.137931; }
float labInv(float t) { return t > 0.20689655 ? t * t * t : (t - 0.137931) / 7.787037; }
void main() {
    vec4 px = fetch(pixelCoord());
    vec3 rgb = vec3(toLinear(px.r), toLinear(px.g), toLinear(px.b));
    vec3 xyz = vec3(dot(rgb, vec3(0.4124564,0.3575761,0.1804375)),
                    dot(rgb, vec3(0.2126729,0.7151522,0.0721750)),
                    dot(rgb, vec3(0.0193339,0.1191920,0.9503041)));
    vec3 f = vec3(labF(xyz.x / 0.95047), labF(xyz.y), labF(xyz.z / 1.08883));
    float L = clamp((116.0 * f.y - 16.0) / 100.0 * uLightness, 0.0, 1.0);
    if (uInvert > 0.5) L = 1.0 - L;
    float a = (500.0 * (f.x - f.y) / 128.0 + uA) * (1.0 - uDesaturate);
    float b = (200.0 * (f.y - f.z) / 128.0 + uB) * (1.0 - uDesaturate);
    float fy = (L * 100.0 + 16.0) / 116.0;
    vec3 outXYZ = vec3(0.95047 * labInv(fy + a * 128.0 / 500.0), labInv(fy), 1.08883 * labInv(fy - b * 128.0 / 200.0));
    vec3 outLinear = vec3(dot(outXYZ, vec3(3.2404542,-1.5371385,-0.4985314)),
                          dot(outXYZ, vec3(-0.9692660,1.8760108,0.0415560)),
                          dot(outXYZ, vec3(0.0556434,-0.2040259,1.0572252)));
    fragColor = vec4(clamp(vec3(toSrgb(outLinear.r), toSrgb(outLinear.g), toSrgb(outLinear.b)), 0.0, 1.0), px.a);
}
)GLSL";

const char *kInvert = R"GLSL(
uniform float uMix;
void main() {
    vec4 px = fetch(pixelCoord());
    fragColor = vec4(px.rgb * (1.0 - uMix) + (1.0 - px.rgb) * uMix, px.a);
}
)GLSL";

const char *kSwirl = R"GLSL(
uniform vec2 uCenter;
uniform vec2 uRadius;
uniform float uAmount;
void main() {
    ivec2 p = pixelCoord();
    vec2 n = (vec2(p) - uCenter) / uRadius;
    float r = length(n);
    if (r >= 1.0) { fragColor = fetch(p); return; }
    float a = uAmount * 3.14159265358979 * (1.0 - r) * (1.0 - r);
    float ca = cos(a), sa = sin(a);
    vec2 src = uCenter + vec2(n.x * ca - n.y * sa, n.x * sa + n.y * ca) * uRadius;
    fragColor = fetch(roundToPixel(src));
}
)GLSL";

const char *kWave = R"GLSL(
uniform float uHWaves;
uniform float uVWaves;
uniform float uHAmp;     // horizontal displacement amplitude, pixels
uniform float uVAmp;     // vertical displacement amplitude, pixels
uniform float uHPhase;
uniform float uVPhase;
void main() {
    ivec2 p = pixelCoord();
    float fy = uSize.y > 1.0 ? float(p.y) / (uSize.y - 1.0) : 0.0;
    float fx = uSize.x > 1.0 ? float(p.x) / (uSize.x - 1.0) : 0.0;
    float hs = uHAmp * sin(fy * uHWaves * 6.283185307179586 + uHPhase);
    float vs = uVAmp * sin(fx * uVWaves * 6.283185307179586 + uVPhase);
    fragColor = fetch(roundToPixel(vec2(float(p.x) + hs, float(p.y) + vs)));
}
)GLSL";

const char *kMirror = R"GLSL(
uniform vec2 uCenter;
uniform vec2 uNormal;
uniform vec4 uBackground;
void main() {
    ivec2 p = pixelCoord();
    vec2 fp = vec2(p);
    float dist = dot(fp - uCenter, uNormal);
    vec2 src = dist < 0.0 ? fp - 2.0 * dist * uNormal : fp;
    ivec2 s = roundToPixel(src);
    ivec2 size = ivec2(uSize);
    if (s.x >= 0 && s.x < size.x && s.y >= 0 && s.y < size.y) fragColor = texelFetch(uTex, s, 0);
    else fragColor = uBackground;
}
)GLSL";

const char *kPinchPunch = R"GLSL(
uniform vec2 uCenter;
uniform vec2 uRadius;
uniform float uAmount;
void main() {
    ivec2 p = pixelCoord();
    vec2 d = vec2(p) - uCenter;
    float nr = min(length(d / uRadius), 1.0);
    float t = 1.0 - nr * nr;
    float scale = 1.0 - uAmount * 0.25 * 3.14159265358979 * (t * t);
    fragColor = fetch(roundToPixel(uCenter + d * scale));
}
)GLSL";

const char *kThreshold = R"GLSL(
uniform float uThreshold;   // 0..255
void main() {
    vec4 px = fetch(pixelCoord());
    vec3 v = floor(px.rgb * 255.0 + 0.5);
    fragColor = vec4(mix(vec3(0.0), px.rgb, step(vec3(uThreshold), v)), px.a);
}
)GLSL";

const char *kGradientMap = R"GLSL(
uniform int uCount;
uniform float uPos[32];
uniform vec4 uCol[32];
void main() {
    vec4 o = fetch(pixelCoord());
    float value = dot(o.rgb, vec3(0.2126, 0.7152, 0.0722));
    int upper = uCount;                                  // first stop with position >= value
    for (int i = 0; i < 32; ++i) {
        if (i >= uCount) break;
        if (uPos[i] >= value) { upper = i; break; }
    }
    vec4 mapped;
    if (upper == 0) mapped = uCol[0];
    else if (upper >= uCount) mapped = uCol[uCount - 1];
    else {
        float a = uPos[upper - 1];
        float b = uPos[upper];
        float t = clamp((value - a) / max(1e-9, b - a), 0.0, 1.0);
        mapped = mix(uCol[upper - 1], uCol[upper], t);
    }
    fragColor = vec4(mix(o.rgb, mapped.rgb, mapped.a), o.a);
}
)GLSL";

const char *kFlip = R"GLSL(
uniform vec2 uFlip;   // 1.0 = flip that axis
void main() {
    ivec2 p = pixelCoord();
    ivec2 size = ivec2(uSize);
    ivec2 s = ivec2(uFlip.x > 0.5 ? size.x - 1 - p.x : p.x, uFlip.y > 0.5 ? size.y - 1 - p.y : p.y);
    fragColor = fetch(s);
}
)GLSL";

const char *kPanCrop = R"GLSL(
uniform vec2 uCropOrigin;   // left, top (pixels)
uniform vec2 uCropSize;     // width, height of the crop window (pixels)
uniform vec2 uRot;          // cos, sin of the rotation angle
void main() {
    // Output pixel -> position in the rotated frame (crop window stretched to the full frame).
    vec2 q = uCropOrigin + (vec2(pixelCoord()) + 0.5) * uCropSize / uSize;
    // Undo the rotation about the frame centre to find the source position.
    vec2 c = uSize * 0.5;
    vec2 d = q - c;
    vec2 s = c + vec2(d.x * uRot.x + d.y * uRot.y, -d.x * uRot.y + d.y * uRot.x);
    if (s.x < 0.0 || s.y < 0.0 || s.x > uSize.x || s.y > uSize.y) fragColor = vec4(0.0, 0.0, 0.0, 1.0);
    else fragColor = texture(uTex, s / uSize);
}
)GLSL";

const char *kTiles = R"GLSL(
uniform vec2 uTiles;
void main() {
    ivec2 p = pixelCoord();
    ivec2 tileSize = max(ivec2(1), ivec2(uSize / max(uTiles, vec2(1.0))));
    fragColor = texelFetch(uTex, p % tileSize, 0);
}
)GLSL";

const char *kShake = R"GLSL(
uniform vec4 uShake; // x/y amplitude fractions, rotate, zoom
uniform float uTime;
void main() {
    vec2 p = vec2(pixelCoord());
    vec2 center = uSize * 0.5;
    vec2 offset = vec2(sin(uTime * 17.13) + 0.45 * sin(uTime * 31.7),
                       cos(uTime * 13.37) + 0.4 * sin(uTime * 27.1)) * uSize * uShake.xy * 0.005;
    float angle = uShake.z > 0.5 ? 0.035 * sin(uTime * 11.3) : 0.0;
    vec2 d = (p - center - offset) / max(1.0, uShake.w);
    vec2 s = center + vec2(d.x * cos(angle) + d.y * sin(angle), -d.x * sin(angle) + d.y * cos(angle));
    fragColor = fetch(roundToPixel(s));
}
)GLSL";

const char *kScroll = R"GLSL(
uniform vec4 uScroll; // speed xy, offset xy
uniform float uTime;
void main() {
    ivec2 size = ivec2(uSize);
    vec2 p = vec2(pixelCoord()) + (uScroll.xy * uTime + uScroll.zw) * uSize;
    ivec2 s = ivec2(mod(mod(floor(p), vec2(size)) + vec2(size), vec2(size)));
    fragColor = texelFetch(uTex, s, 0);
}
)GLSL";

const char *kChannelBlend = R"GLSL(
uniform vec4 uWeights[4];
uniform vec4 uOffsets;
void main() {
    vec4 p = fetch(pixelCoord());
    vec4 o = vec4(dot(uWeights[0], p) + uOffsets.r,
                  dot(uWeights[1], p) + uOffsets.g,
                  dot(uWeights[2], p) + uOffsets.b,
                  dot(uWeights[3], p) + uOffsets.a);
    fragColor = clamp(o, 0.0, 1.0);
}
)GLSL";

const char *kColorCurves = R"GLSL(
uniform sampler2D uCurveLut;
float curveValue(float value, int channel) {
    int x = int(floor(clamp(value, 0.0, 1.0) * 255.0 + 0.5));
    return texelFetch(uCurveLut, ivec2(x, 0), 0)[channel];
}
void main() {
    vec4 px = fetch(pixelCoord());
    float r = curveValue(curveValue(px.r, 0), 1);
    float g = curveValue(curveValue(px.g, 0), 2);
    float b = curveValue(curveValue(px.b, 0), 3);
    fragColor = vec4(r, g, b, px.a);
}
)GLSL";

double curveLookup(const std::vector<CurvePoint> &points, double x, bool smooth)
{
    if (points.size() < 2) return x;
    const auto upper = std::upper_bound(points.begin(), points.end(), x,
        [](double value, const CurvePoint &point) { return value < point.x; });
    if (upper == points.begin()) return points.front().y;
    if (upper == points.end()) return points.back().y;
    const size_t i = size_t(upper - points.begin() - 1);
    const CurvePoint &a = points[i], &b = points[i + 1];
    const double t = std::clamp((x - a.x) / std::max(1e-9, b.x - a.x), 0.0, 1.0);
    if (!smooth) return std::clamp(a.y + (b.y - a.y) * t, 0.0, 1.0);
    const double y0 = points[i == 0 ? i : i - 1].y;
    const double y3 = points[std::min(i + 2, points.size() - 1)].y;
    const double t2 = t * t, t3 = t2 * t;
    return std::clamp(0.5 * ((2.0 * a.y) + (-y0 + b.y) * t + (2.0 * y0 - 5.0 * a.y + 4.0 * b.y - y3) * t2
        + (-y0 + 3.0 * a.y - 3.0 * b.y + y3) * t3), 0.0, 1.0);
}

bool isPixelEffect(const QString &type)
{
    return type == QLatin1String("HSL Adjust") || type == QLatin1String("Color Corrector (Secondary)")
        || type == QLatin1String("Invert") || type == QLatin1String("Swirl") || type == QLatin1String("Wave")
        || type == QLatin1String("Mirror") || type == QLatin1String("Pinch/Punch") || type == QLatin1String("Threshold")
        || type == QLatin1String("Gradient Map") || type == QLatin1String("Dunaj Flip") || type == QLatin1String("Pan/Crop")
        || type == QLatin1String("Tiles") || type == QLatin1String("Shake") || type == QLatin1String("Scroll")
        || type == QLatin1String("Channel Blend") || type == QLatin1String("Channel blend")
        || type == QLatin1String("LAB Adjust") || type == QLatin1String("Color Curves");
}

} // namespace

struct GpuEffectRenderer::Impl {
    QOffscreenSurface *surface = nullptr;   // owned by the GUI thread, released with deleteLater()
    QOpenGLContext context;
    QOpenGLFunctions gl;
    QOpenGLVertexArrayObject vao;
    std::map<QString, std::unique_ptr<QOpenGLShaderProgram>> programs;
    std::unique_ptr<QOpenGLFramebufferObject> targets[2];
    GLuint sourceTexture = 0;
    GLuint curveTexture = 0;
    QSize sourceSize;
    bool gles = false;
    bool ready = false;
    QString failure;

    ~Impl()
    {
        if (surface && context.isValid() && context.makeCurrent(surface)) {
            programs.clear();
            targets[0].reset();
            targets[1].reset();
            if (sourceTexture) gl.glDeleteTextures(1, &sourceTexture);
            if (curveTexture) gl.glDeleteTextures(1, &curveTexture);
            vao.destroy();
            context.doneCurrent();
        }
        if (surface) surface->deleteLater();   // QOffscreenSurface must die on the GUI thread
    }

    bool makeCurrent()
    {
        if (QOpenGLContext::currentContext() == &context) return true;
        if (!context.makeCurrent(surface)) { failure = QStringLiteral("Could not make the OpenGL context current."); return false; }
        return true;
    }

    QOpenGLShaderProgram *program(const QString &name, const char *fragmentBody)
    {
        const auto found = programs.find(name);
        if (found != programs.end()) return found->second.get();
        const QByteArray header = gles
            ? QByteArray("#version 300 es\nprecision highp float;\nprecision highp int;\nprecision highp sampler2D;\n")
            : QByteArray("#version 330 core\n");
        auto shader = std::make_unique<QOpenGLShaderProgram>();
        const bool ok = shader->addShaderFromSourceCode(QOpenGLShader::Vertex, header + kVertexShader)
            && shader->addShaderFromSourceCode(QOpenGLShader::Fragment, header + kFragmentCommon + fragmentBody)
            && shader->link();
        if (!ok) {
            failure = QStringLiteral("GLSL program '%1' failed: %2").arg(name, shader->log());
            return nullptr;
        }
        return (programs[name] = std::move(shader)).get();
    }

    void configureSampling(GLuint texture, GLint minFilter = GL_LINEAR)
    {
        gl.glBindTexture(GL_TEXTURE_2D, texture);
        gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, minFilter);
        gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }

    bool ensureTargets(const QSize &size)
    {
        if (targets[0] && targets[0]->size() == size) return true;
        for (auto &target : targets) {
            target = std::make_unique<QOpenGLFramebufferObject>(size);
            if (!target->isValid()) { failure = QStringLiteral("Could not create an OpenGL framebuffer."); target.reset(); return false; }
            configureSampling(target->texture());
        }
        return true;
    }

    void uploadSource(const QImage &rgba, const QSize &outputSize)
    {
        if (!sourceTexture) gl.glGenTextures(1, &sourceTexture);
        gl.glActiveTexture(GL_TEXTURE0);
        gl.glBindTexture(GL_TEXTURE_2D, sourceTexture);
        gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        if (sourceSize != rgba.size()) {
            gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, rgba.width(), rgba.height(), 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.constBits());
            sourceSize = rgba.size();
        } else {
            gl.glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, rgba.width(), rgba.height(), GL_RGBA, GL_UNSIGNED_BYTE, rgba.constBits());
        }
        // Downscaling by a lot needs mipmaps to avoid aliasing; same-size copies stay exact.
        const bool mipmapped = rgba.width() * 2 > outputSize.width() * 3 || rgba.height() * 2 > outputSize.height() * 3;
        configureSampling(sourceTexture, mipmapped ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
        if (mipmapped) gl.glGenerateMipmap(GL_TEXTURE_2D);
    }

    bool draw(QOpenGLShaderProgram *shader, GLuint inputTexture, QOpenGLFramebufferObject *target,
        const std::function<void(QOpenGLShaderProgram &)> &setUniforms = {})
    {
        if (!shader || !target->bind()) return false;
        gl.glViewport(0, 0, target->width(), target->height());
        gl.glDisable(GL_BLEND);
        gl.glDisable(GL_DEPTH_TEST);
        gl.glDisable(GL_CULL_FACE);
        gl.glDisable(GL_SCISSOR_TEST);
        shader->bind();
        gl.glActiveTexture(GL_TEXTURE0);
        gl.glBindTexture(GL_TEXTURE_2D, inputTexture);
        shader->setUniformValue("uTex", 0);
        shader->setUniformValue("uSize", QVector2D(float(target->width()), float(target->height())));
        if (setUniforms) setUniforms(*shader);
        vao.bind();
        gl.glDrawArrays(GL_TRIANGLES, 0, 3);
        vao.release();
        shader->release();
        return true;
    }

    // Runs one effect. `applied` is false when the effect is a no-op (nothing was drawn).
    bool applyEffect(const VideoEffect &effect, GLuint input, QOpenGLFramebufferObject *target, bool *applied, double timeSeconds)
    {
        *applied = true;
        const double w = target->width();
        const double h = target->height();
        const QString &type = effect.type;
        const double scaleY = effect.proportional ? effect.scaleX : effect.scaleY;

        if (type == QLatin1String("HSL Adjust")) {
            return draw(program(type, kHslAdjust), input, target, [&](QOpenGLShaderProgram &p) {
                p.setUniformValue("uHue", float(effect.hue));
                p.setUniformValue("uSat", float(effect.saturation));
                p.setUniformValue("uLum", float(effect.luminance));
            });
        }
        if (type == QLatin1String("Color Corrector (Secondary)")) {
            const double angle = std::clamp(effect.hue, 0.0, 360.0) * kPi / 180.0;
            return draw(program(type, kColorCorrectorSecondary), input, target, [&](QOpenGLShaderProgram &p) {
                p.setUniformValue("uRot", QVector2D(float(std::cos(angle)), float(std::sin(angle))));
            });
        }
        if (type == QLatin1String("LAB Adjust")) {
            return draw(program(type, kLabAdjust), input, target, [&](QOpenGLShaderProgram &p) {
                p.setUniformValue("uLightness", float(std::clamp(effect.labLightness, 0.0, 2.0)));
                p.setUniformValue("uA", float(std::clamp(effect.labA, -1.0, 1.0)));
                p.setUniformValue("uB", float(std::clamp(effect.labB, -1.0, 1.0)));
                p.setUniformValue("uInvert", effect.invertLuminance ? 1.0f : 0.0f);
                p.setUniformValue("uDesaturate", float(std::clamp(effect.labDesaturate, 0.0, 1.0)));
            });
        }
        if (type == QLatin1String("Color Curves")) {
            QImage lut(256, 1, QImage::Format_RGBA8888);
            for (int i = 0; i < 256; ++i) {
                const double value = i / 255.0;
                const int all = qRound(curveLookup(effect.curves[0], value, effect.smoothCurves) * 255.0);
                const int red = qRound(curveLookup(effect.curves[1], value, effect.smoothCurves) * 255.0);
                const int green = qRound(curveLookup(effect.curves[2], value, effect.smoothCurves) * 255.0);
                const int blue = qRound(curveLookup(effect.curves[3], value, effect.smoothCurves) * 255.0);
                uchar *pixel = lut.scanLine(0) + i * 4;
                pixel[0] = uchar(all);
                pixel[1] = uchar(red);
                pixel[2] = uchar(green);
                pixel[3] = uchar(blue);
            }
            if (!curveTexture) gl.glGenTextures(1, &curveTexture);
            gl.glActiveTexture(GL_TEXTURE1);
            gl.glBindTexture(GL_TEXTURE_2D, curveTexture);
            gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, lut.constBits());
            gl.glActiveTexture(GL_TEXTURE0);
            return draw(program(type, kColorCurves), input, target, [&](QOpenGLShaderProgram &p) {
                gl.glActiveTexture(GL_TEXTURE1);
                gl.glBindTexture(GL_TEXTURE_2D, curveTexture);
                p.setUniformValue("uCurveLut", 1);
                gl.glActiveTexture(GL_TEXTURE0);
            });
        }
        if (type == QLatin1String("Invert")) {
            return draw(program(type, kInvert), input, target, [&](QOpenGLShaderProgram &p) {
                p.setUniformValue("uMix", float(std::clamp(effect.blend, 0.0, 1.0)));
            });
        }
        if (type == QLatin1String("Swirl")) {
            const double cx = std::clamp(effect.centerX, 0.0, 1.0) * (w - 1);
            const double cy = std::clamp(effect.centerY, 0.0, 1.0) * (h - 1);
            const double rx = std::max(1.0, (w - 1) * 0.5 * std::clamp(effect.scaleX, 0.05, 1.0));
            const double ry = std::max(1.0, (h - 1) * 0.5 * std::clamp(scaleY, 0.05, 1.0));
            return draw(program(type, kSwirl), input, target, [&](QOpenGLShaderProgram &p) {
                p.setUniformValue("uCenter", QVector2D(float(cx), float(cy)));
                p.setUniformValue("uRadius", QVector2D(float(rx), float(ry)));
                p.setUniformValue("uAmount", float(effect.amount));
            });
        }
        if (type == QLatin1String("Wave")) {
            return draw(program(type, kWave), input, target, [&](QOpenGLShaderProgram &p) {
                p.setUniformValue("uHWaves", float(std::clamp(effect.horizontalWaves, 0.0, 32.0)));
                p.setUniformValue("uVWaves", float(std::clamp(effect.verticalWaves, 0.0, 32.0)));
                p.setUniformValue("uHAmp", float(std::clamp(effect.horizontalAmplitude, 0.0, 0.5) * w));
                p.setUniformValue("uVAmp", float(std::clamp(effect.verticalAmplitude, 0.0, 0.5) * h));
                p.setUniformValue("uHPhase", float(effect.horizontalPhase));
                p.setUniformValue("uVPhase", float(effect.verticalPhase));
            });
        }
        if (type == QLatin1String("Mirror")) {
            const double cx = std::clamp(effect.centerX, 0.0, 1.0) * (w - 1);
            const double cy = std::clamp(effect.centerY, 0.0, 1.0) * (h - 1);
            const double angle = effect.angle * kPi / 180.0;
            const QColor &bg = effect.background;
            return draw(program(type, kMirror), input, target, [&](QOpenGLShaderProgram &p) {
                p.setUniformValue("uCenter", QVector2D(float(cx), float(cy)));
                p.setUniformValue("uNormal", QVector2D(float(std::cos(angle)), float(std::sin(angle))));
                p.setUniformValue("uBackground", QVector4D(float(bg.redF()), float(bg.greenF()), float(bg.blueF()), float(bg.alphaF())));
            });
        }
        if (type == QLatin1String("Pinch/Punch")) {
            const double cx = std::clamp(effect.centerX, 0.0, 1.0) * w;
            const double cy = std::clamp(effect.centerY, 0.0, 1.0) * h;
            const double rx = std::max(1.0, w * std::clamp(effect.scaleX, 0.0, 1.0));
            const double ry = std::max(1.0, h * std::clamp(scaleY, 0.0, 1.0));
            return draw(program(type, kPinchPunch), input, target, [&](QOpenGLShaderProgram &p) {
                p.setUniformValue("uCenter", QVector2D(float(cx), float(cy)));
                p.setUniformValue("uRadius", QVector2D(float(rx), float(ry)));
                p.setUniformValue("uAmount", float(std::clamp(effect.amount, -1.0, 1.0)));
            });
        }
        if (type == QLatin1String("Threshold")) {
            return draw(program(type, kThreshold), input, target, [&](QOpenGLShaderProgram &p) {
                p.setUniformValue("uThreshold", float(std::clamp(effect.amount, 0.0, 1.0) * 255.0));
            });
        }
        if (type == QLatin1String("Gradient Map")) {
            std::vector<GradientStop> stops = effect.gradient;
            if (stops.empty()) { *applied = false; return true; }   // CPU path maps to transparent: no change
            if (stops.size() > size_t(kMaxGradientStops)) { failure = QStringLiteral("Too many gradient stops for the GPU path."); return false; }
            std::stable_sort(stops.begin(), stops.end(), [](const GradientStop &a, const GradientStop &b) { return a.position < b.position; });
            float positions[kMaxGradientStops] = {};
            QVector4D colors[kMaxGradientStops];
            for (size_t i = 0; i < stops.size(); ++i) {
                positions[i] = float(stops[i].position);
                colors[i] = QVector4D(float(stops[i].color.redF()), float(stops[i].color.greenF()),
                    float(stops[i].color.blueF()), float(stops[i].color.alphaF()));
            }
            return draw(program(type, kGradientMap), input, target, [&](QOpenGLShaderProgram &p) {
                p.setUniformValue("uCount", int(stops.size()));
                p.setUniformValueArray("uPos", positions, kMaxGradientStops, 1);
                p.setUniformValueArray("uCol", colors, kMaxGradientStops);
            });
        }
        if (type == QLatin1String("Dunaj Flip")) {
            if (!effect.flipHorizontal && !effect.flipVertical) { *applied = false; return true; }
            return draw(program(type, kFlip), input, target, [&](QOpenGLShaderProgram &p) {
                p.setUniformValue("uFlip", QVector2D(effect.flipHorizontal ? 1.0f : 0.0f, effect.flipVertical ? 1.0f : 0.0f));
            });
        }
        if (type == QLatin1String("Pan/Crop")) {
            const int left = qRound(std::clamp(effect.cropLeft, 0.0, 0.45) * w);
            const int right = qRound(std::clamp(effect.cropRight, 0.0, 0.45) * w);
            const int top = qRound(std::clamp(effect.cropTop, 0.0, 0.45) * h);
            const int bottom = qRound(std::clamp(effect.cropBottom, 0.0, 0.45) * h);
            if (effect.panCropAngle == 0.0 && left == 0 && right == 0 && top == 0 && bottom == 0) { *applied = false; return true; }
            const double angle = effect.panCropAngle * kPi / 180.0;
            const int cropW = std::max(1, int(w) - left - right);
            const int cropH = std::max(1, int(h) - top - bottom);
            return draw(program(type, kPanCrop), input, target, [&](QOpenGLShaderProgram &p) {
                p.setUniformValue("uCropOrigin", QVector2D(float(left), float(top)));
                p.setUniformValue("uCropSize", QVector2D(float(cropW), float(cropH)));
                p.setUniformValue("uRot", QVector2D(float(std::cos(angle)), float(std::sin(angle))));
            });
        }
        if (type == QLatin1String("Tiles")) {
            return draw(program(type, kTiles), input, target, [&](QOpenGLShaderProgram &p) {
                p.setUniformValue("uTiles", QVector2D(float(std::clamp(effect.tilesX, 1, 10)), float(std::clamp(effect.tilesY, 1, 10))));
            });
        }
        if (type == QLatin1String("Shake")) {
            return draw(program(type, kShake), input, target, [&](QOpenGLShaderProgram &p) {
                p.setUniformValue("uShake", QVector4D(float(std::clamp(effect.shakeX, 0.0, 100.0)),
                    float(std::clamp(effect.shakeY, 0.0, 100.0)), effect.shakeRotate ? 1.0f : 0.0f,
                    float(std::clamp(effect.shakeZoom, 1.0, 3.0))));
                p.setUniformValue("uTime", float(timeSeconds));
            });
        }
        if (type == QLatin1String("Scroll")) {
            return draw(program(type, kScroll), input, target, [&](QOpenGLShaderProgram &p) {
                p.setUniformValue("uScroll", QVector4D(float(std::clamp(effect.scrollSpeedX, 0.0, 1.0)),
                    float(std::clamp(effect.scrollSpeedY, 0.0, 1.0)), float(std::clamp(effect.scrollOffsetX, 0.0, 1.0)),
                    float(std::clamp(effect.scrollOffsetY, 0.0, 1.0))));
                p.setUniformValue("uTime", float(timeSeconds));
            });
        }
        if (type == QLatin1String("Channel Blend") || type == QLatin1String("Channel blend")) {
            QVector4D weights[4];
            float offsets[4] = {};
            for (int row = 0; row < 4; ++row) {
                auto values = effect.channelRows[size_t(row)];
                double sum = values[0] + values[1] + values[2] + values[3];
                if (effect.channelNormalize && std::abs(sum) > 1e-12)
                    for (int col = 0; col < 4; ++col) values[size_t(col)] /= sum;
                weights[row] = QVector4D(float(values[0]), float(values[1]), float(values[2]), float(values[3]));
                offsets[row] = float(values[4]);
            }
            return draw(program(type, kChannelBlend), input, target, [&](QOpenGLShaderProgram &p) {
                p.setUniformValueArray("uWeights", weights, 4);
                p.setUniformValue("uOffsets", QVector4D(offsets[0], offsets[1], offsets[2], offsets[3]));
            });
        }
        *applied = false;   // "Slow Down" and unknown types do not touch pixels
        return true;
    }

    QImage renderFrame(const QImage &source, const std::vector<VideoEffect> &effects, const QSize &outputSize, double timeSeconds)
    {
        if (!ensureTargets(outputSize)) return {};
        const QImage rgba = source.format() == QImage::Format_RGBA8888 ? source : source.convertToFormat(QImage::Format_RGBA8888);
        uploadSource(rgba, outputSize);

        if (!draw(program(QStringLiteral("blit"), kBlit), sourceTexture, targets[0].get())) return {};
        int current = 0;
        for (const VideoEffect &effect : effects) {
            bool applied = false;
            if (!applyEffect(effect, targets[current]->texture(), targets[1 - current].get(), &applied, timeSeconds)) return {};
            if (applied) current = 1 - current;
        }

        QImage image(outputSize, QImage::Format_RGBA8888);
        targets[current]->bind();
        gl.glPixelStorei(GL_PACK_ALIGNMENT, 4);
        gl.glReadPixels(0, 0, outputSize.width(), outputSize.height(), GL_RGBA, GL_UNSIGNED_BYTE, image.bits());
        QOpenGLFramebufferObject::bindDefault();
        return image;
    }
};

GpuEffectRenderer::GpuEffectRenderer() : d(std::make_unique<Impl>()) {}
GpuEffectRenderer::~GpuEffectRenderer() = default;

QString GpuEffectRenderer::lastError() const { return d->failure; }

bool GpuEffectRenderer::hasPixelEffects(const std::vector<VideoEffect> &effects)
{
    return std::any_of(effects.begin(), effects.end(), [](const VideoEffect &e) { return isPixelEffect(e.type); });
}

bool GpuEffectRenderer::supports(const std::vector<VideoEffect> &effects)
{
    return std::none_of(effects.begin(), effects.end(), [](const VideoEffect &e) {
        return e.type == QLatin1String("Gradient Map") && e.gradient.size() > size_t(kMaxGradientStops);
    });
}

std::unique_ptr<GpuEffectRenderer> GpuEffectRenderer::create(QString *error)
{
    const auto fail = [error](const QString &message) {
        if (error) *error = message;
        return std::unique_ptr<GpuEffectRenderer>();
    };
    if (qEnvironmentVariableIntValue("SIMPLIFX_DISABLE_GPU") != 0)
        return fail(QStringLiteral("GPU effects disabled by SIMPLIFX_DISABLE_GPU."));
    QCoreApplication *app = QCoreApplication::instance();
    if (!app || !qobject_cast<QGuiApplication *>(app))
        return fail(QStringLiteral("GPU effects need a running QGuiApplication."));

    std::unique_ptr<GpuEffectRenderer> renderer(new GpuEffectRenderer);
    Impl &d = *renderer->d;
    d.gles = QOpenGLContext::openGLModuleType() != QOpenGLContext::LibGL;

    QSurfaceFormat format;
    if (d.gles) {
        format.setRenderableType(QSurfaceFormat::OpenGLES);
        format.setVersion(3, 0);
    } else {
        format.setRenderableType(QSurfaceFormat::OpenGL);
        format.setVersion(3, 3);
        format.setProfile(QSurfaceFormat::CoreProfile);
    }

    // QOffscreenSurface has to be created on the GUI thread on some platforms (macOS, Android).
    const auto makeSurface = [&] {
        auto *surface = new QOffscreenSurface;
        surface->setFormat(format);
        surface->create();
        d.surface = surface;
    };
    if (QThread::currentThread() == app->thread()) makeSurface();
    else QMetaObject::invokeMethod(app, makeSurface, Qt::BlockingQueuedConnection);
    if (!d.surface || !d.surface->isValid()) return fail(QStringLiteral("Could not create an offscreen OpenGL surface."));

    d.context.setFormat(format);
    if (!d.context.create()) return fail(QStringLiteral("Could not create an OpenGL 3.3 / ES 3.0 context."));
    if (!d.context.makeCurrent(d.surface)) return fail(QStringLiteral("Could not activate the OpenGL context."));
    if (d.context.format().majorVersion() < 3) return fail(QStringLiteral("OpenGL 3.0 or newer is required."));
    d.gl.initializeOpenGLFunctions();
    if (!d.vao.create()) return fail(QStringLiteral("Could not create an OpenGL vertex array."));
    d.ready = true;
    return renderer;
}

QImage GpuEffectRenderer::render(const QImage &source, const std::vector<VideoEffect> &effects, const QSize &outputSize, double timeSeconds)
{
    if (!d->ready || source.isNull() || outputSize.isEmpty()) return {};
    if (!d->makeCurrent()) return {};
    return d->renderFrame(source, effects, outputSize, timeSeconds);
}

} // namespace simpli
