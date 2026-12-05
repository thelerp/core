#pragma once

#include "clear/IconMaskOps.h"

#include <QImage>
#include <QString>

namespace ClearIconBuilder::detail {

struct SplitResult
{
    QImage original;
    Mask shape;
    QImage artwork;
    bool layered = false;
};

QImage normalizeSquircleSize(const QImage &im, int targetSpan = 160);
void normalizeSplitTriple(SplitResult &sr, int targetSpan = 160);
SplitResult splitFlatPng(const QImage &original);
SplitResult splitSvgLayers(const QString &svgPath, int size);
SplitResult loadAndSplitIcon(const QString &srcPath, bool isSvg, bool normalize, int size = kIconSize);

} // namespace ClearIconBuilder::detail
