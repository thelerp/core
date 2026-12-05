#include "clear/SvgLayerTree.h"

#include <QBuffer>
#include <QImageReader>
#include <QPainter>
#include <QXmlStreamReader>
#include <QXmlStreamWriter>

namespace ClearIconBuilder::detail {
namespace {

bool isContainerSkipTag(const QString &tag)
{
    return tag == QLatin1String("defs") || tag == QLatin1String("clipPath") || tag == QLatin1String("mask") ||
           tag == QLatin1String("pattern") || tag == QLatin1String("metadata") ||
           tag == QLatin1String("linearGradient") || tag == QLatin1String("radialGradient");
}

bool isDrawableTag(const QString &tag)
{
    return tag == QLatin1String("path") || tag == QLatin1String("rect") || tag == QLatin1String("circle") ||
           tag == QLatin1String("ellipse") || tag == QLatin1String("polygon") || tag == QLatin1String("polyline") ||
           tag == QLatin1String("image") || tag == QLatin1String("text") || tag == QLatin1String("use");
}

void writeSvgNode(QXmlStreamWriter &xw, const SvgNode &node, const std::vector<bool> &hidden)
{
    if (node.drawableId >= 0 && node.drawableId < static_cast<int>(hidden.size()) && hidden[node.drawableId])
        return;

    xw.writeStartElement(node.name);
    for (const auto &ns : node.nsDecls) {
        if (ns.prefix().isEmpty())
            xw.writeDefaultNamespace(ns.namespaceUri().toString());
        else
            xw.writeNamespace(ns.namespaceUri().toString(), ns.prefix().toString());
    }
    for (const auto &attr : node.attrs)
        xw.writeAttribute(attr.qualifiedName().toString(), attr.value().toString());
    if (!node.text.isEmpty())
        xw.writeCharacters(node.text);
    for (const auto &ch : node.children)
        writeSvgNode(xw, *ch, hidden);
    xw.writeEndElement();
}

} // namespace

QImage rasterSvg(const QByteArray &svgData, int size)
{
    QBuffer buf;
    buf.setData(svgData);
    buf.open(QIODevice::ReadOnly);
    QImageReader reader(&buf, "svg");
    QSize origSize = reader.size();
    if (origSize.isValid() && origSize.width() > 0 && origSize.height() > 0) {
        origSize.scale(size, size, Qt::KeepAspectRatio);
        reader.setScaledSize(origSize);
    } else {
        reader.setScaledSize(QSize(size, size));
    }
    QImage img = reader.read();
    if (img.isNull())
        return QImage();
    if (img.format() != QImage::Format_ARGB32)
        img = img.convertToFormat(QImage::Format_ARGB32);
    QImage canvas(size, size, QImage::Format_ARGB32);
    canvas.fill(Qt::transparent);
    QPainter p(&canvas);
    p.setRenderHint(QPainter::SmoothPixmapTransform, true);
    p.drawImage((size - img.width()) / 2, (size - img.height()) / 2, img);
    return canvas;
}

std::unique_ptr<SvgNode> parseSvgTree(const QByteArray &data, std::vector<SvgNode *> &drawables)
{
    QXmlStreamReader xr(data);
    std::vector<SvgNode *> stack;
    std::unique_ptr<SvgNode> root;
    int skipDepth = 0;

    while (!xr.atEnd()) {
        const auto token = xr.readNext();
        if (token == QXmlStreamReader::StartElement) {
            auto node = std::make_unique<SvgNode>();
            node->name = xr.qualifiedName().toString();
            node->attrs = xr.attributes();
            node->nsDecls = xr.namespaceDeclarations();
            const QString local = xr.name().toString();

            if (skipDepth == 0) {
                if (isContainerSkipTag(local)) {
                    ++skipDepth;
                } else if (isDrawableTag(local)) {
                    node->drawableId = static_cast<int>(drawables.size());
                    drawables.push_back(node.get());
                }
            } else {
                ++skipDepth;
            }

            SvgNode *raw = node.get();
            if (stack.empty())
                root = std::move(node);
            else
                stack.back()->children.push_back(std::move(node));
            stack.push_back(raw);
        } else if (token == QXmlStreamReader::Characters && !stack.empty()) {
            if (!xr.isWhitespace())
                stack.back()->text += xr.text().toString();
        } else if (token == QXmlStreamReader::EndElement && !stack.empty()) {
            if (skipDepth > 0)
                --skipDepth;
            stack.pop_back();
        }
    }
    if (xr.hasError())
        return nullptr;
    return root;
}

QByteArray serializeSvg(const SvgNode &root, const std::vector<bool> &hidden)
{
    QByteArray out;
    out.reserve(4096);
    QXmlStreamWriter xw(&out);
    writeSvgNode(xw, root, hidden);
    return out;
}

} // namespace ClearIconBuilder::detail
