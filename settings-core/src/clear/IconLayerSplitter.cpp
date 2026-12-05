#include "clear/IconLayerSplitter.h"

#include "clear/SvgLayerTree.h"

#include <QFile>
#include <QPainter>

#include <algorithm>
#include <cmath>
#include <memory>
#include <queue>
#include <vector>

namespace ClearIconBuilder::detail {

QImage normalizeSquircleSize(const QImage &im, int targetSpan)
{
    const Mask alpha = extractAlpha(im);
    const QRect bb = maskBBox(alpha);
    if (!bb.isValid())
        return im;
    const int span = std::max(bb.width(), bb.height());
    if (span <= targetSpan + 3)
        return im;
    const double scale = static_cast<double>(targetSpan) / span;
    const int nw = std::max(1, static_cast<int>(std::lround(bb.width() * scale)));
    const int nh = std::max(1, static_cast<int>(std::lround(bb.height() * scale)));
    const QImage resized = im.copy(bb).scaled(nw, nh, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    QImage canvas(im.size(), QImage::Format_ARGB32);
    canvas.fill(Qt::transparent);
    QPainter p(&canvas);
    p.drawImage((im.width() - nw) / 2, (im.height() - nh) / 2, resized);
    return canvas;
}

void normalizeSplitTriple(SplitResult &sr, int targetSpan)
{
    const QRect bb = maskBBox(sr.shape);
    if (!bb.isValid())
        return;
    const int span = std::max(bb.width(), bb.height());
    if (span <= targetSpan + 3)
        return;
    const double scale = static_cast<double>(targetSpan) / span;
    const int nw = std::max(1, static_cast<int>(std::lround(bb.width() * scale)));
    const int nh = std::max(1, static_cast<int>(std::lround(bb.height() * scale)));
    const int w = sr.original.width();
    const int h = sr.original.height();
    const int ox = (w - nw) / 2;
    const int oy = (h - nh) / 2;

    auto fitImg = [&](const QImage &im) {
        QImage out(w, h, QImage::Format_ARGB32);
        out.fill(Qt::transparent);
        QPainter p(&out);
        p.drawImage(ox, oy, im.copy(bb).scaled(nw, nh, Qt::IgnoreAspectRatio, Qt::SmoothTransformation));
        return out;
    };

    QImage shapeImg(w, h, QImage::Format_ARGB32);
    for (int y = 0; y < h; ++y) {
        auto *row = reinterpret_cast<QRgb *>(shapeImg.scanLine(y));
        for (int x = 0; x < w; ++x)
            row[x] = qRgba(255, 255, 255, sr.shape.at(x, y));
    }
    sr.original = fitImg(sr.original);
    sr.artwork = fitImg(sr.artwork);
    sr.shape = extractAlpha(fitImg(shapeImg));
}

SplitResult splitFlatPng(const QImage &original)
{
    SplitResult res;
    res.original = original;
    res.shape = extractAlpha(original);
    res.artwork = original;
    res.layered = false;

    const int w = original.width();
    const int h = original.height();
    const QRect bb = maskBBox(res.shape);
    if (!bb.isValid() || bb.width() < w * 0.45 || bb.height() < h * 0.45)
        return res;

    int opaqueInBBox = 0;
    for (int y = bb.top(); y <= bb.bottom(); ++y) {
        for (int x = bb.left(); x <= bb.right(); ++x) {
            if (res.shape.at(x, y) >= 200)
                ++opaqueInBBox;
        }
    }
    const double fillRatio = static_cast<double>(opaqueInBBox) / std::max(1, bb.width() * bb.height());
    if (fillRatio < 0.72)
        return res;

    const Mask innerOpaque = minFilterMask(res.shape, 3);
    const Mask innerMore = minFilterMask(res.shape, 6);
    const Mask ringMask = subtractMask(innerOpaque, innerMore);

    auto pxAt = [&](int x, int y) -> QRgb {
        return reinterpret_cast<const QRgb *>(original.constScanLine(y))[x];
    };

    std::vector<uint8_t> plate(static_cast<size_t>(w) * h, 0);
    std::queue<int> q;
    int seedCount = 0;

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            if (ringMask.at(x, y) <= 180)
                continue;
            const QRgb c = pxAt(x, y);
            if (qAlpha(c) <= 220)
                continue;
            int maxDiff = -1;
            const int dirs[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
            for (const auto &d : dirs) {
                const int nx = x + d[0], ny = y + d[1];
                if (nx >= 0 && nx < w && ny >= 0 && ny < h && innerOpaque.at(nx, ny) > 180)
                    maxDiff = std::max(maxDiff, rgbDist(c, pxAt(nx, ny)));
            }
            if (maxDiff >= 0 && maxDiff <= 16) {
                const int idx = y * w + x;
                plate[idx] = 1;
                q.push(idx);
                ++seedCount;
            }
        }
    }

    if (seedCount < 40)
        return res;

    while (!q.empty()) {
        const int idx = q.front();
        q.pop();
        const int x = idx % w;
        const int y = idx / w;
        const QRgb c = pxAt(x, y);
        const int dirs[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
        for (const auto &d : dirs) {
            const int nx = x + d[0], ny = y + d[1];
            if (nx < 0 || nx >= w || ny < 0 || ny >= h)
                continue;
            const int nidx = ny * w + nx;
            if (plate[nidx])
                continue;
            const QRgb p = pxAt(nx, ny);
            if (qAlpha(p) < 160)
                continue;
            if (rgbDist(c, p) <= 8) {
                plate[nidx] = 1;
                q.push(nidx);
            }
        }
    }

    std::vector<QRgb> plateRgbs;
    plateRgbs.reserve(static_cast<size_t>(w) * h / 4);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            if (plate[static_cast<size_t>(y) * w + x])
                plateRgbs.push_back(pxAt(x, y));
        }
    }

    bool hasUniformMed = false;
    QRgb uniformMed = 0;
    if (plateRgbs.size() > 100) {
        std::vector<int> rs, gs, bs;
        rs.reserve(plateRgbs.size() / 4 + 1);
        gs.reserve(plateRgbs.size() / 4 + 1);
        bs.reserve(plateRgbs.size() / 4 + 1);
        for (size_t i = 0; i < plateRgbs.size(); i += 4) {
            rs.push_back(qRed(plateRgbs[i]));
            gs.push_back(qGreen(plateRgbs[i]));
            bs.push_back(qBlue(plateRgbs[i]));
        }
        auto median = [](std::vector<int> &v) {
            std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
            return v[v.size() / 2];
        };
        const QRgb med = qRgb(median(rs), median(gs), median(bs));
        int agree = 0;
        for (size_t i = 0; i < plateRgbs.size(); i += 4) {
            if (rgbDist(plateRgbs[i], med) <= 26)
                ++agree;
        }
        const double frac = static_cast<double>(agree) / std::max<size_t>(1, rs.size());
        if (frac >= 0.78) {
            hasUniformMed = true;
            uniformMed = med;
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    const size_t idx = static_cast<size_t>(y) * w + x;
                    if (!plate[idx]) {
                        const QRgb p = pxAt(x, y);
                        if (qAlpha(p) > 160 && rgbDist(p, med) <= 28)
                            plate[idx] = 1;
                    }
                }
            }
        } else {
            for (int y = 0; y < h; ++y) {
                std::vector<int> rrow, grow, brow;
                std::vector<QRgb> rowP;
                for (int x = 0; x < w; ++x) {
                    if (plate[static_cast<size_t>(y) * w + x]) {
                        const QRgb p = pxAt(x, y);
                        rowP.push_back(p);
                        rrow.push_back(qRed(p));
                        grow.push_back(qGreen(p));
                        brow.push_back(qBlue(p));
                    }
                }
                if (rowP.size() >= 12) {
                    const QRgb rmed = qRgb(median(rrow), median(grow), median(brow));
                    int ragree = 0;
                    for (QRgb p : rowP) {
                        if (rgbDist(p, rmed) <= 22)
                            ++ragree;
                    }
                    if (static_cast<double>(ragree) / rowP.size() >= 0.80) {
                        for (int x = 0; x < w; ++x) {
                            const size_t idx = static_cast<size_t>(y) * w + x;
                            if (!plate[idx]) {
                                const QRgb p = pxAt(x, y);
                                if (qAlpha(p) > 160 && rgbDist(p, rmed) <= 22)
                                    plate[idx] = 1;
                            }
                        }
                    }
                }
            }
        }
    }

    int opaqueCnt = 0;
    int plateCnt = 0;
    Mask artAlpha(w, h, 0);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const uint8_t sa = res.shape.at(x, y);
            if (sa > 180)
                ++opaqueCnt;
            const bool isPlate = plate[static_cast<size_t>(y) * w + x] || (sa > 0 && innerOpaque.at(x, y) == 0);
            if (isPlate) {
                if (sa > 180)
                    ++plateCnt;
                continue;
            }
            if (sa > 0) {
                if (hasUniformMed) {
                    const int d = rgbDist(pxAt(x, y), uniformMed);
                    const int soft = std::clamp(static_cast<int>(std::lround(255.0 * (d - 16) / 48.0)), 0, 255);
                    artAlpha.at(x, y) = static_cast<uint8_t>((static_cast<unsigned>(sa) * soft) / 255U);
                } else {
                    artAlpha.at(x, y) = sa;
                }
            }
        }
    }

    const double ratio = static_cast<double>(plateCnt) / std::max(1, opaqueCnt);
    if (ratio < 0.22 || ratio > 0.96)
        return res;

    artAlpha = multiplyMask(artAlpha, erodeSoftMask(res.shape, std::max(1.0, w * 0.025)));
    if (!maskBBox(artAlpha).isValid())
        return res;

    QImage artwork = original.copy();
    for (int y = 0; y < h; ++y) {
        auto *row = reinterpret_cast<QRgb *>(artwork.scanLine(y));
        for (int x = 0; x < w; ++x)
            row[x] = qRgba(qRed(row[x]), qGreen(row[x]), qBlue(row[x]), artAlpha.at(x, y));
    }
    res.artwork = artwork;
    res.layered = true;
    return res;
}

SplitResult splitSvgLayers(const QString &svgPath, int size)
{
    SplitResult res;
    QFile f(svgPath);
    if (!f.open(QIODevice::ReadOnly))
        return res;
    const QByteArray data = f.readAll();
    const QImage original = rasterSvg(data, size);
    if (original.isNull())
        return res;

    std::vector<SvgNode *> drawables;
    std::unique_ptr<SvgNode> root = parseSvgTree(data, drawables);
    if (!root || drawables.empty())
        return splitFlatPng(original);

    const int count = static_cast<int>(drawables.size());
    const int probeLimit = std::min(count, 24);
    std::vector<bool> removed(static_cast<size_t>(count), false);
    int plateIdx = -1;
    bool foundArt = false;

    for (int i = 0; i < probeLimit; ++i) {
        const QString cid = drawables[i]->attrs.value(QStringLiteral("id")).toString();
        if (cid == QLatin1String("tahoeShadow") || cid == QLatin1String("tahoeOutline")) {
            removed[i] = true;
            continue;
        }

        std::vector<bool> onlyOne(static_cast<size_t>(count), true);
        onlyOne[i] = false;
        const QImage iso = rasterSvg(serializeSvg(*root, onlyOne), 64);
        if (iso.isNull())
            return splitFlatPng(original);

        const Mask a = extractAlpha(iso);
        int centerSolid = 0;
        for (int y = 12; y < 52; ++y) {
            for (int x = 12; x < 52; ++x) {
                if (a.at(x, y) >= 231)
                    ++centerSolid;
            }
        }
        int totalSolid = 0;
        for (uint8_t v : a.data) {
            if (v >= 231)
                ++totalSolid;
        }
        const double solid = centerSolid / 1600.0;
        const double area = totalSolid / 4096.0;

        if (!foundArt && solid > 0.85 && area > 0.48) {
            if (plateIdx < 0)
                plateIdx = i;
            for (int k = 0; k <= i; ++k)
                removed[k] = true;
        } else if (plateIdx >= 0) {
            uint8_t centralMax = 0;
            for (int y = 18; y < 46; ++y) {
                for (int x = 18; x < 46; ++x)
                    centralMax = std::max(centralMax, a.at(x, y));
            }
            const QRect bb = maskBBox(a);
            const bool wide = bb.isValid() && bb.left() < 9 && bb.top() < 9 && bb.right() > 54 && bb.bottom() > 54;
            const QString tag = drawables[i]->name.section(QLatin1Char(':'), -1);
            if (centralMax < 8 && wide) {
                removed[i] = true;
            } else if (tag == QLatin1String("image") && !foundArt) {
                removed[i] = true;
            } else {
                foundArt = true;
            }
        }
    }

    if (plateIdx < 0)
        return splitFlatPng(original);

    const QImage artwork = rasterSvg(serializeSvg(*root, removed), size);
    std::vector<bool> onlyPlate(static_cast<size_t>(count), true);
    onlyPlate[plateIdx] = false;
    const QImage plateImg = rasterSvg(serializeSvg(*root, onlyPlate), size);
    if (artwork.isNull() || plateImg.isNull())
        return splitFlatPng(original);

    const Mask artAlpha = extractAlpha(artwork);
    if (!maskBBox(artAlpha).isValid())
        return splitFlatPng(original);

    res.original = original;
    res.shape = extractAlpha(plateImg);
    res.artwork = artwork;
    res.layered = true;
    return res;
}

SplitResult loadAndSplitIcon(const QString &srcPath, bool isSvg, bool normalize, int size)
{
    if (isSvg) {
        SplitResult sr = splitSvgLayers(srcPath, size);
        if (sr.original.isNull())
            return {};
        if (normalize)
            normalizeSplitTriple(sr);
        return sr;
    }

    QImage raw(srcPath);
    if (raw.isNull())
        return {};
    if (raw.format() != QImage::Format_ARGB32)
        raw = raw.convertToFormat(QImage::Format_ARGB32);
    if (raw.width() > size || raw.height() > size)
        raw = raw.scaled(size, size, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    QImage orig(size, size, QImage::Format_ARGB32);
    orig.fill(Qt::transparent);
    {
        QPainter p(&orig);
        p.drawImage((size - raw.width()) / 2, (size - raw.height()) / 2, raw);
    }
    if (normalize)
        orig = normalizeSquircleSize(orig);
    return splitFlatPng(orig);
}

} // namespace ClearIconBuilder::detail
