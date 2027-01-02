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

#ifndef DOCUMENT_H
#define DOCUMENT_H

#include <QColor>
#include <QFont>
#include <QImage>
#include <QPainter>
#include <QRectF>
#include <QString>
#include <QVector>

// One layer of a Document. Every layer is canvas-sized; there are no
// per-layer offsets.
struct Layer
{
    QString name;
    QImage image;
    bool visible = true;
    qreal opacity = 1.0;
    QPainter::CompositionMode blendMode = QPainter::CompositionMode_SourceOver;
    bool locked = false;
    // Text layers keep their parameters so the text stays editable
    // and movable/rotatable/scalable (free transform updates the
    // rect/rotation/font size and re-renders instead of resampling
    // baked pixels). `image` is always the rendered result, so
    // compositing, export and thumbnails need no special case.
    bool isText = false;
    QString text;
    QFont font;
    QColor color = Qt::black;
    bool textAntialias = true;
    int textAlignment = Qt::AlignLeft; // Qt::AlignmentFlag
    QRectF textRect;                   // unrotated box, canvas coords
    qreal textRotation = 0.0;          // degrees, clockwise, about centre
};

// Size of `text` in `font` (multi-line aware), with a small padding so
// glyphs are not clipped by the box edge when rendered.
QSizeF measureText(const QString &text, const QFont &font);
// Re-render a text layer's pixels from its parameters at canvas size.
void renderTextLayer(Layer &layer, const QSize &canvasSize);

// The document model behind a PaintWidget canvas: an ordered stack of
// layers (index 0 = bottom) plus which one tools paint on.
class Document
{
public:
    Document() = default;
    explicit Document(const QImage &image);

    QSize canvasSize() const;
    int layerCount() const { return layers.size(); }
    int activeIndex() const { return m_activeIndex; }
    void setActiveIndex(int index);

    Layer &activeLayer();
    const Layer &activeLayer() const;
    // The image tools paint on. Callers holding a pointer to it must
    // re-fetch after the layer stack changes (vector reallocation).
    QImage &activeImage();
    const QImage &activeImage() const;

    // Flattened view of the visible layers. With one opaque layer this
    // is that layer; otherwise layers composite bottom-up honouring
    // opacity and blend mode.
    QImage composite() const;
    // Composite of just `region` (clipped to the canvas), for canvas
    // repaints that only expose part of the image.
    QImage compositeRegion(const QRect &region) const;
    // As above, but layer `replaceIndex` is drawn from `replacement`
    // (full canvas size) instead of its own pixels. Used for the free
    // transform preview, which must not modify the layer until confirmed.
    QImage compositeRegion(const QRect &region, int replaceIndex,
                           const QImage &replacement) const;
    // True when the composite is exactly the single layer's pixels, so
    // callers can skip compositing (and the checkerboard) entirely.
    bool isSingleOpaqueLayer() const;

    QVector<Layer> layers; // index 0 = bottom layer

private:
    int m_activeIndex = 0;
};

#endif // DOCUMENT_H
