#pragma once

#include "clear/IconLayerSplitter.h"

#include <QImage>

namespace ClearIconBuilder::detail {

void warmGlassMaps();
QImage renderClear(const SplitResult &sr, bool isDark);

} // namespace ClearIconBuilder::detail
