#pragma once

#include <QByteArray>
#include <QImage>
#include <QString>
#include <QXmlStreamAttributes>
#include <QXmlStreamNamespaceDeclaration>

#include <memory>
#include <vector>

namespace ClearIconBuilder::detail {

struct SvgNode
{
    QString name;
    QXmlStreamAttributes attrs;
    QXmlStreamNamespaceDeclarations nsDecls;
    QString text;
    std::vector<std::unique_ptr<SvgNode>> children;
    int drawableId = -1;
};

QImage rasterSvg(const QByteArray &svgData, int size);
std::unique_ptr<SvgNode> parseSvgTree(const QByteArray &data, std::vector<SvgNode *> &drawables);
QByteArray serializeSvg(const SvgNode &root, const std::vector<bool> &hidden);

} // namespace ClearIconBuilder::detail
