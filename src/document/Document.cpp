/*
    This file is part of Photoflare.

    Photoflare is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    Photoflare is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with Photoflare.  If not, see <https://www.gnu.org/licenses/>.
*/

#include "Document.h"

#include <QCoreApplication>

Document::Document(const QImage &image)
{
    Layer layer;
    // Same context as PaintWidget::flattenVisibleLayers so the
    // existing translation applies; not a hard-coded English name.
    layer.name = QCoreApplication::translate("PaintWidget", "Background");
    layer.image = image;
    layers.append(layer);
}

QSize Document::canvasSize() const
{
    return layers.isEmpty() ? QSize() : layers.first().image.size();
}

void Document::setActiveIndex(int index)
{
    if (index >= 0 && index < layers.size())
        m_activeIndex = index;
}

Layer &Document::activeLayer()
{
    return layers[m_activeIndex];
}

const Layer &Document::activeLayer() const
{
    return layers.at(m_activeIndex);
}

QImage &Document::activeImage()
{
    return activeLayer().image;
}

const QImage &Document::activeImage() const
{
    return activeLayer().image;
}

bool Document::isSingleOpaqueLayer() const
{
    return layers.size() == 1 && layers.first().visible
            && layers.first().opacity >= 1.0
            && layers.first().image.format() == QImage::Format_RGB32;
}

QImage Document::composite() const
{
    if (layers.isEmpty())
        return QImage();
    if (layers.size() == 1 && layers.first().visible
            && layers.first().opacity >= 1.0)
        return layers.first().image;
    return compositeRegion(QRect(QPoint(0, 0), canvasSize()));
}

QImage Document::compositeRegion(const QRect &region) const
{
    return compositeRegion(region, -1, QImage());
}

QImage Document::compositeRegion(const QRect &region, int replaceIndex,
                                 const QImage &replacement) const
{
    const QRect clipped = region.intersected(QRect(QPoint(0, 0), canvasSize()));
    if (clipped.isEmpty())
        return QImage();

    QImage result(clipped.size(), QImage::Format_ARGB32_Premultiplied);
    result.fill(Qt::transparent);
    QPainter painter(&result);
    for (int i = 0; i < layers.size(); ++i) {
        const Layer &layer = layers.at(i);
        if (!layer.visible || layer.opacity <= 0.0)
            continue;
        painter.setOpacity(layer.opacity);
        painter.setCompositionMode(layer.blendMode);
        const QImage &pixels = (i == replaceIndex && !replacement.isNull())
                ? replacement : layer.image;
        painter.drawImage(QPoint(0, 0), pixels, clipped);
    }
    painter.end();
    return result;
}
