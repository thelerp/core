#pragma once

#include <QColor>
#include <QImage>
#include <QRect>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace ClearIconBuilder::detail {

constexpr int kIconSize = 192;

struct Mask
{
    int w = 0;
    int h = 0;
    std::vector<uint8_t> data;

    Mask() = default;
    Mask(int width, int height, uint8_t fill = 0)
        : w(width)
        , h(height)
        , data(static_cast<size_t>(width) * static_cast<size_t>(height), fill)
    {
    }

    uint8_t &at(int x, int y) { return data[static_cast<size_t>(y) * w + x]; }
    uint8_t at(int x, int y) const { return data[static_cast<size_t>(y) * w + x]; }
};

inline uint8_t clampU8(double v)
{
    if (v <= 0.0)
        return 0;
    if (v >= 255.0)
        return 255;
    return static_cast<uint8_t>(std::lround(v));
}

inline int rgbDist(QRgb a, QRgb b)
{
    return std::max({std::abs(qRed(a) - qRed(b)),
                     std::abs(qGreen(a) - qGreen(b)),
                     std::abs(qBlue(a) - qBlue(b))});
}

Mask extractAlpha(const QImage &img);
QRect maskBBox(const Mask &m, uint8_t minVal = 1);
Mask scaleMask(const Mask &m, double factor);
Mask multiplyMask(const Mask &a, const Mask &b);
Mask subtractMask(const Mask &a, const Mask &b);
Mask shiftMask(const Mask &m, int dx, int dy);
Mask minFilterMask(const Mask &m, int radius);
Mask gaussianBlurMask(const Mask &m, double sigma);
Mask erodeSoftMask(const Mask &m, double radius);
Mask crispInnerRing(const Mask &shape, int pxWidth);
Mask verticalGradMask(int w, int h, double top, double bottom);
Mask glyphBBoxVGrad(const Mask &gmask, double topA, double botA);

} // namespace ClearIconBuilder::detail
