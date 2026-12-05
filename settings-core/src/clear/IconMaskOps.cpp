#include "clear/IconMaskOps.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace ClearIconBuilder::detail {

Mask extractAlpha(const QImage &img)
{
    Mask m(img.width(), img.height());
    for (int y = 0; y < img.height(); ++y) {
        const auto *row = reinterpret_cast<const QRgb *>(img.constScanLine(y));
        for (int x = 0; x < img.width(); ++x)
            m.at(x, y) = static_cast<uint8_t>(qAlpha(row[x]));
    }
    return m;
}

QRect maskBBox(const Mask &m, uint8_t minVal)
{
    int x0 = m.w, y0 = m.h, x1 = -1, y1 = -1;
    for (int y = 0; y < m.h; ++y) {
        const uint8_t *row = m.data.data() + static_cast<size_t>(y) * m.w;
        for (int x = 0; x < m.w; ++x) {
            if (row[x] >= minVal) {
                if (x < x0) x0 = x;
                if (x > x1) x1 = x;
                if (y < y0) y0 = y;
                if (y > y1) y1 = y;
            }
        }
    }
    if (x1 < x0 || y1 < y0)
        return QRect();
    return QRect(x0, y0, x1 - x0 + 1, y1 - y0 + 1);
}

Mask scaleMask(const Mask &m, double factor)
{
    Mask out(m.w, m.h);
    for (size_t i = 0; i < m.data.size(); ++i)
        out.data[i] = clampU8(m.data[i] * factor);
    return out;
}

Mask multiplyMask(const Mask &a, const Mask &b)
{
    Mask out(a.w, a.h);
    for (size_t i = 0; i < a.data.size(); ++i)
        out.data[i] = static_cast<uint8_t>((static_cast<unsigned>(a.data[i]) * b.data[i] + 127U) / 255U);
    return out;
}

Mask subtractMask(const Mask &a, const Mask &b)
{
    Mask out(a.w, a.h);
    for (size_t i = 0; i < a.data.size(); ++i)
        out.data[i] = a.data[i] > b.data[i] ? static_cast<uint8_t>(a.data[i] - b.data[i]) : 0;
    return out;
}

Mask shiftMask(const Mask &m, int dx, int dy)
{
    Mask out(m.w, m.h, 0);
    for (int y = 0; y < m.h; ++y) {
        const int sy = y - dy;
        if (sy < 0 || sy >= m.h)
            continue;
        for (int x = 0; x < m.w; ++x) {
            const int sx = x - dx;
            if (sx >= 0 && sx < m.w)
                out.at(x, y) = m.at(sx, sy);
        }
    }
    return out;
}

Mask minFilterMask(const Mask &m, int radius)
{
    if (radius <= 0)
        return m;
    Mask tmp(m.w, m.h);
    for (int y = 0; y < m.h; ++y) {
        const uint8_t *row = m.data.data() + static_cast<size_t>(y) * m.w;
        uint8_t *dst = tmp.data.data() + static_cast<size_t>(y) * m.w;
        for (int x = 0; x < m.w; ++x) {
            uint8_t mv = 255;
            const int lo = std::max(0, x - radius);
            const int hi = std::min(m.w - 1, x + radius);
            for (int k = lo; k <= hi; ++k)
                mv = std::min(mv, row[k]);
            dst[x] = mv;
        }
    }
    Mask out(m.w, m.h);
    for (int y = 0; y < m.h; ++y) {
        const int lo = std::max(0, y - radius);
        const int hi = std::min(m.h - 1, y + radius);
        for (int x = 0; x < m.w; ++x) {
            uint8_t mv = 255;
            for (int k = lo; k <= hi; ++k)
                mv = std::min(mv, tmp.at(x, k));
            out.at(x, y) = mv;
        }
    }
    return out;
}

Mask gaussianBlurMask(const Mask &m, double sigma)
{
    if (sigma <= 0.15)
        return m;
    const int radius = std::max(1, static_cast<int>(std::ceil(sigma * 3.0)));
    std::vector<double> kernel(static_cast<size_t>(radius * 2 + 1));
    double sum = 0.0;
    const double inv2s2 = 1.0 / (2.0 * sigma * sigma);
    for (int i = -radius; i <= radius; ++i) {
        const double w = std::exp(-(i * i) * inv2s2);
        kernel[static_cast<size_t>(i + radius)] = w;
        sum += w;
    }
    for (double &w : kernel)
        w /= sum;

    std::vector<double> tmp(static_cast<size_t>(m.w) * m.h, 0.0);
    for (int y = 0; y < m.h; ++y) {
        const uint8_t *row = m.data.data() + static_cast<size_t>(y) * m.w;
        double *dst = tmp.data() + static_cast<size_t>(y) * m.w;
        for (int x = 0; x < m.w; ++x) {
            double acc = 0.0;
            for (int k = -radius; k <= radius; ++k) {
                const int sx = std::clamp(x + k, 0, m.w - 1);
                acc += row[sx] * kernel[static_cast<size_t>(k + radius)];
            }
            dst[x] = acc;
        }
    }

    Mask out(m.w, m.h);
    for (int y = 0; y < m.h; ++y) {
        for (int x = 0; x < m.w; ++x) {
            double acc = 0.0;
            for (int k = -radius; k <= radius; ++k) {
                const int sy = std::clamp(y + k, 0, m.h - 1);
                acc += tmp[static_cast<size_t>(sy) * m.w + x] * kernel[static_cast<size_t>(k + radius)];
            }
            out.at(x, y) = clampU8(acc);
        }
    }
    return out;
}

Mask erodeSoftMask(const Mask &m, double radius)
{
    if (radius <= 0.0)
        return m;
    Mask b = gaussianBlurMask(m, radius);
    for (uint8_t &v : b.data) {
        const int scaled = (static_cast<int>(v) - 200) * 5;
        v = static_cast<uint8_t>(std::clamp(scaled, 0, 255));
    }
    return b;
}

Mask crispInnerRing(const Mask &shape, int pxWidth)
{
    return multiplyMask(subtractMask(shape, minFilterMask(shape, std::max(1, pxWidth))), shape);
}

Mask verticalGradMask(int w, int h, double top, double bottom)
{
    Mask out(w, h);
    const double denom = std::max(1.0, static_cast<double>(h - 1));
    for (int y = 0; y < h; ++y) {
        const double t = y / denom;
        const uint8_t v = clampU8(255.0 * (top + (bottom - top) * t));
        std::fill_n(out.data.data() + static_cast<size_t>(y) * w, w, v);
    }
    return out;
}

Mask glyphBBoxVGrad(const Mask &gmask, double topA, double botA)
{
    const QRect bb = maskBBox(gmask);
    if (!bb.isValid())
        return scaleMask(gmask, topA);
    const double y0 = bb.top();
    const double span = std::max(1.0, static_cast<double>(bb.height() - 1));
    Mask out(gmask.w, gmask.h);
    for (int y = 0; y < gmask.h; ++y) {
        const double t = std::clamp((y - y0) / span, 0.0, 1.0);
        const double f = topA + (botA - topA) * std::pow(t, 1.25);
        const uint8_t *src = gmask.data.data() + static_cast<size_t>(y) * gmask.w;
        uint8_t *dst = out.data.data() + static_cast<size_t>(y) * gmask.w;
        for (int x = 0; x < gmask.w; ++x)
            dst[x] = clampU8(src[x] * f);
    }
    return out;
}

} // namespace ClearIconBuilder::detail
