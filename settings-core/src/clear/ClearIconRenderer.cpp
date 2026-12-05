#include "clear/ClearIconRenderer.h"

#include "clear/IconMaskOps.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace ClearIconBuilder::detail {
namespace {

constexpr double kPi = 3.14159265358979323846;

struct GlassMaps
{
    Mask rimAng;
    Mask diagGloss;
    Mask botBounce;
};

const GlassMaps &glassMaps192()
{
    static const GlassMaps maps = [] {
        GlassMaps m;
        m.rimAng = Mask(kIconSize, kIconSize);
        m.diagGloss = Mask(kIconSize, kIconSize);
        m.botBounce = Mask(kIconSize, kIconSize);
        const double cx = (kIconSize - 1) * 0.5;
        const double cy = (kIconSize - 1) * 0.5;
        for (int y = 0; y < kIconSize; ++y) {
            const double ny = (y - cy) / std::max(1.0, cy);
            for (int x = 0; x < kIconSize; ++x) {
                const double nx = (x - cx) / std::max(1.0, cx);
                const double ang = std::atan2(ny, nx);
                const double tl = std::pow(std::max(0.0, std::cos(ang + 0.75 * kPi)), 2.4);
                const double br = std::pow(std::max(0.0, std::cos(ang - 0.25 * kPi)), 3.2);
                const double spec = std::min(1.0, 0.16 + 0.84 * tl + 0.62 * br);
                m.rimAng.at(x, y) = static_cast<uint8_t>(std::lround(255.0 * spec));

                const double td = std::clamp(1.0 - ((nx + 1.0) * 0.45 + (ny + 1.0) * 0.55), 0.0, 1.0);
                m.diagGloss.at(x, y) = static_cast<uint8_t>(std::lround(255.0 * std::pow(td, 1.7)));

                const double tb = std::clamp((((nx + 1.0) * 0.35 + (ny + 1.0) * 0.65) - 0.55) / 0.45, 0.0, 1.0);
                m.botBounce.at(x, y) = static_cast<uint8_t>(std::lround(255.0 * std::pow(tb, 1.8)));
            }
        }
        return m;
    }();
    return maps;
}

struct RgbaCanvas
{
    int w = 0;
    int h = 0;
    // Straight (non-premultiplied) float RGBA in [0..1] for accurate compositing.
    std::vector<float> r;
    std::vector<float> g;
    std::vector<float> b;
    std::vector<float> a;

    RgbaCanvas(int width, int height)
        : w(width)
        , h(height)
        , r(static_cast<size_t>(width) * height, 0.0f)
        , g(static_cast<size_t>(width) * height, 0.0f)
        , b(static_cast<size_t>(width) * height, 0.0f)
        , a(static_cast<size_t>(width) * height, 0.0f)
    {
    }

    void compositeSolid(uint8_t sr, uint8_t sg, uint8_t sb, const Mask &alpha)
    {
        const float fr = sr / 255.0f;
        const float fg = sg / 255.0f;
        const float fb = sb / 255.0f;
        const size_t n = alpha.data.size();
        for (size_t i = 0; i < n; ++i) {
            const float sa = alpha.data[i] / 255.0f;
            if (sa <= 0.0f)
                continue;
            const float da = a[i];
            const float invSa = 1.0f - sa;
            const float oa = sa + da * invSa;
            if (oa > 1e-6f) {
                r[i] = (fr * sa + r[i] * da * invSa) / oa;
                g[i] = (fg * sa + g[i] * da * invSa) / oa;
                b[i] = (fb * sa + b[i] * da * invSa) / oa;
                a[i] = oa;
            }
        }
    }

    QImage toQImage(const Mask &clipAlpha) const
    {
        QImage img(w, h, QImage::Format_ARGB32);
        for (int y = 0; y < h; ++y) {
            auto *row = reinterpret_cast<QRgb *>(img.scanLine(y));
            const size_t base = static_cast<size_t>(y) * w;
            for (int x = 0; x < w; ++x) {
                const size_t i = base + x;
                const uint8_t oa = std::min(clampU8(a[i] * 255.0), clipAlpha.data[i]);
                if (oa == 0) {
                    row[x] = qRgba(0, 0, 0, 0);
                } else {
                    row[x] = qRgba(clampU8(r[i] * 255.0), clampU8(g[i] * 255.0), clampU8(b[i] * 255.0), oa);
                }
            }
        }
        return img;
    }
};

Mask buildGlyphLuminanceMask(const QImage &artwork, const Mask &shape)
{
    const int w = artwork.width();
    const int h = artwork.height();
    const Mask ga = extractAlpha(artwork);
    std::vector<uint8_t> lum(static_cast<size_t>(w) * h);
    int hist[256] = {};
    int total = 0;

    for (int y = 0; y < h; ++y) {
        const auto *row = reinterpret_cast<const QRgb *>(artwork.constScanLine(y));
        const size_t base = static_cast<size_t>(y) * w;
        for (int x = 0; x < w; ++x) {
            const QRgb c = row[x];
            const uint8_t l = clampU8(0.2126 * qRed(c) + 0.7152 * qGreen(c) + 0.0722 * qBlue(c));
            lum[base + x] = l;
            if (ga.data[base + x] > 120) {
                ++hist[l];
                ++total;
            }
        }
    }
    if (total == 0)
        total = 1;

    int acc = 0, lo = 0, hi = 255;
    for (int v = 0; v < 256; ++v) {
        const int prev = acc;
        acc += hist[v];
        if (prev < total * 0.05 && acc >= total * 0.05)
            lo = v;
        if (prev < total * 0.95 && acc >= total * 0.95)
            hi = v;
    }

    const int spread = hi - lo;
    Mask mask(w, h);
    if (spread > 55) {
        for (size_t i = 0; i < lum.size(); ++i) {
            const double norm = std::clamp(static_cast<double>(lum[i] - lo) / spread, 0.0, 1.0);
            const unsigned shaded = static_cast<unsigned>(std::lround(165.0 + 90.0 * norm));
            mask.data[i] = static_cast<uint8_t>((static_cast<unsigned>(ga.data[i]) * shaded + 127U) / 255U);
        }
    } else {
        mask = ga;
    }
    return multiplyMask(mask, shape);
}

} // namespace

void warmGlassMaps()
{
    (void)glassMaps192();
}

QImage renderClear(const SplitResult &sr, bool isDark)
{
    const int w = sr.original.width();
    const int h = sr.original.height();
    const GlassMaps &maps = glassMaps192();

    const Mask sharpRim = crispInnerRing(sr.shape, 2);
    const Mask fineRim = crispInnerRing(sr.shape, 1);
    const Mask lgRim = multiplyMask(sharpRim, maps.rimAng);
    const Mask lgFine = multiplyMask(fineRim, maps.rimAng);
    const Mask rimBloom = multiplyMask(gaussianBlurMask(lgRim, 1.8), sr.shape);

    RgbaCanvas out(w, h);

    if (!sr.layered) {
        Mask lumShaded(w, h);
        for (int y = 0; y < h; ++y) {
            const auto *row = reinterpret_cast<const QRgb *>(sr.original.constScanLine(y));
            const size_t base = static_cast<size_t>(y) * w;
            for (int x = 0; x < w; ++x) {
                const QRgb c = row[x];
                const double l = (0.2126 * qRed(c) + 0.7152 * qGreen(c) + 0.0722 * qBlue(c)) / 255.0;
                lumShaded.data[base + x] = clampU8((isDark ? 120.0 : 130.0) + (isDark ? 135.0 : 125.0) * l);
            }
        }
        const Mask vSheen = verticalGradMask(w, h, 0.92, 0.44);
        const Mask reflM = multiplyMask(multiplyMask(sr.shape, vSheen), lumShaded);
        if (isDark) {
            out.compositeSolid(8, 12, 20, scaleMask(sr.shape, 0.52));
            out.compositeSolid(245, 250, 255, scaleMask(reflM, 0.65));
            out.compositeSolid(255, 255, 255, scaleMask(lgRim, 0.42));
        } else {
            out.compositeSolid(248, 252, 255, multiplyMask(scaleMask(sr.shape, 0.24), verticalGradMask(w, h, 1.0, 0.30)));
            out.compositeSolid(255, 255, 255, scaleMask(reflM, 0.62));
            out.compositeSolid(255, 255, 255, scaleMask(lgRim, 0.52));
        }
        return out.toQImage(sr.shape);
    }

    const Mask gmask = buildGlyphLuminanceMask(sr.artwork, sr.shape);

    if (isDark) {
        out.compositeSolid(4, 8, 14, multiplyMask(scaleMask(sr.shape, 0.66), verticalGradMask(w, h, 0.48, 1.0)));
        out.compositeSolid(220, 235, 255, scaleMask(multiplyMask(sr.shape, maps.diagGloss), 0.09));
        out.compositeSolid(195, 220, 255, scaleMask(multiplyMask(sr.shape, maps.botBounce), 0.06));

        const Mask sh = multiplyMask(
            scaleMask(gaussianBlurMask(shiftMask(gmask, 0, static_cast<int>(std::lround(w * 0.015))), w * 0.018), 0.48),
            sr.shape);
        out.compositeSolid(0, 2, 6, sh);

        out.compositeSolid(250, 253, 255, glyphBBoxVGrad(gmask, 0.94, 0.44));
        out.compositeSolid(255, 255, 255, scaleMask(multiplyMask(crispInnerRing(gmask, 1), maps.rimAng), 0.35));

        out.compositeSolid(235, 245, 255, scaleMask(rimBloom, 0.16));
        out.compositeSolid(255, 255, 255, scaleMask(lgRim, 0.46));
        out.compositeSolid(255, 255, 255, scaleMask(lgFine, 0.28));
    } else {
        out.compositeSolid(248, 252, 255, multiplyMask(scaleMask(sr.shape, 0.21), verticalGradMask(w, h, 1.0, 0.18)));
        out.compositeSolid(255, 255, 255, scaleMask(multiplyMask(sr.shape, maps.diagGloss), 0.10));
        out.compositeSolid(240, 248, 255, scaleMask(multiplyMask(sr.shape, maps.botBounce), 0.06));

        const Mask sh = multiplyMask(
            scaleMask(gaussianBlurMask(shiftMask(gmask, 0, static_cast<int>(std::lround(w * 0.015))), w * 0.022), 0.22),
            sr.shape);
        out.compositeSolid(10, 22, 42, sh);

        out.compositeSolid(255, 255, 255, glyphBBoxVGrad(gmask, 0.95, 0.45));
        out.compositeSolid(255, 255, 255, scaleMask(multiplyMask(crispInnerRing(gmask, 1), maps.rimAng), 0.30));

        out.compositeSolid(255, 255, 255, scaleMask(rimBloom, 0.18));
        out.compositeSolid(255, 255, 255, scaleMask(lgRim, 0.50));
        out.compositeSolid(255, 255, 255, scaleMask(lgFine, 0.30));
    }

    return out.toQImage(sr.shape);
}

} // namespace ClearIconBuilder::detail
