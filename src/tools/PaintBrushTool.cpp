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

// PaintBrushTool - Paint using basic styles.

#include <QPainter>
#include <QApplication>
#include "PaintBrushTool.h"

class PaintBrushToolPrivate
{
public:
    PaintBrushToolPrivate()
    {
        primaryPen = QPen(QBrush(), 1, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        secondaryPen = QPen(QBrush(), 1, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        antialiasing = false;
        hasLastPos = false;
        mouseButton = Qt::NoButton;
    }
    QPoint lastPos;
    QPen primaryPen;
    QPen secondaryPen;
    bool antialiasing;
    bool hasLastPos;
    Qt::MouseButton mouseButton;
    int pressure = 100;
    // Soft-brush stroke accumulation buffers (used when pressure < 100).
    // strokeLayer holds the current stroke drawn at full opacity; baseSnapshot
    // is the canvas state before the stroke began. On every move event the
    // canvas is restored from baseSnapshot and strokeLayer is composited at the
    // configured opacity, preventing endpoint caps from accumulating colour.
    QImage strokeLayer;
    QImage baseSnapshot;
    // Bounding box of everything drawn into strokeLayer this stroke.
    // Recompositing only this rect (instead of the whole canvas) is the
    // difference between brush-sized and photo-sized work per move event.
    QRect strokeBounds;
};

PaintBrushTool::PaintBrushTool(QObject *parent)
    : Tool(parent)
    , d(new PaintBrushToolPrivate){}

PaintBrushTool::~PaintBrushTool()
{
    delete d;
}

void PaintBrushTool::setWidth(int width)
{
    d->primaryPen.setWidth(width);
    d->secondaryPen.setWidth(width);
    emit cursorChanged(getCursor());
}

int PaintBrushTool::width() const
{
    return d->primaryPen.width();
}

void PaintBrushTool::setPrimaryColor(const QColor &color)
{
    d->primaryPen.setColor(color);
}

QColor PaintBrushTool::primaryColor() const
{
    return d->primaryPen.color();
}

void PaintBrushTool::setSecondaryColor(const QColor &color)
{
    d->secondaryPen.setColor(color);
}

QColor PaintBrushTool::secondaryColor() const
{
    return d->secondaryPen.color();
}

void PaintBrushTool::setAntialiasing(bool value)
{
    d->antialiasing = value;
}

bool PaintBrushTool::antialiasing() const
{
    return d->antialiasing;
}

void PaintBrushTool::setPressure(int value) const
{
    d->pressure = value;
}

int PaintBrushTool::pressure() const
{
    return d->pressure;
}

void PaintBrushTool::setCapStyle(Qt::PenCapStyle capStyle)
{
    d->primaryPen.setCapStyle(capStyle);
    d->secondaryPen.setCapStyle(capStyle);
    emit cursorChanged(getCursor());
}

QCursor PaintBrushTool::getCursor()
{
    int width = d->primaryPen.width()*m_scale;
    if(width < 5)
        width = 5;
    return brushCursor(width, d->primaryPen.capStyle() == Qt::SquareCap);
}

void PaintBrushTool::onMousePress(const QPoint &pos, Qt::MouseButton button)
{
    if (d->mouseButton != Qt::NoButton)
        return;
    d->mouseButton = button;

    QPen pen = d->mouseButton == Qt::LeftButton ? d->primaryPen : d->secondaryPen;
    // Cast int to double for setting opacity
    double realVal = double(d->pressure / double(100.0));

    if (d->hasLastPos && (QApplication::keyboardModifiers() & Qt::ShiftModifier)) {
        // Shift+click: draw a straight line from the last painted position to here.
        // This is a single committed segment, so draw it directly at the configured
        // opacity (no accumulation issue with one segment), then refresh the base
        // snapshot so a subsequent drag won't erase it.
        QPainter painter(m_paintDevice);
        if (d->antialiasing)
            painter.setRenderHint(QPainter::Antialiasing);
        painter.setOpacity(realVal);

        int w = pen.width();
        if (pen.capStyle() == Qt::SquareCap && w > 1) {
            painter.setPen(QPen(pen.color()));
            QBrush brush(pen.color());
            painter.setBrush(brush);

            int x1 = d->lastPos.x();
            int x2 = pos.x();
            int y1 = d->lastPos.y();
            int y2 = pos.y();

            if (x1 > x2) {
                int temp = x1; x1 = x2; x2 = temp;
                temp = y1; y1 = y2; y2 = temp;
            }
            for (int y, x = x1; x < x2; x += w/2) {
                y = (x - x1)*(y2 - y1)/(x2 - x1) + y1;
                painter.drawRect(QRect(x - w/2, y - w/2, w, w));
            }

            if (y1 > y2) {
                int temp = x1; x1 = x2; x2 = temp;
                temp = y1; y1 = y2; y2 = temp;
            }
            for (int x, y = y1; y < y2; y += w/2) {
                x = (y - y1)*(x2 - x1)/(y2 - y1) + x1;
                painter.drawRect(QRect(x - w/2, y - w/2, w, w));
            }
        } else {
            painter.setPen(pen);
            painter.drawLine(d->lastPos, pos);
        }
        painter.end();

        if (d->pressure < 100) {
            // Snapshot the post-shift-click canvas so a subsequent drag starts clean.
            QImage *canvas = static_cast<QImage*>(m_paintDevice);
            d->baseSnapshot = canvas->copy();
            d->strokeLayer = QImage(canvas->size(), QImage::Format_ARGB32_Premultiplied);
            d->strokeLayer.fill(Qt::transparent);
            d->strokeBounds = QRect();
        }
    } else {
        if (d->pressure < 100) {
            // Soft-brush: initialise the stroke layer and draw the seed point onto it.
            // The composite (baseSnapshot + strokeLayer @ opacity) is written back to
            // m_paintDevice so the display is immediately correct.
            QImage *canvas = static_cast<QImage*>(m_paintDevice);
            d->baseSnapshot = canvas->copy();
            d->strokeLayer = QImage(canvas->size(), QImage::Format_ARGB32_Premultiplied);
            d->strokeLayer.fill(Qt::transparent);

            QPainter strokePainter(&d->strokeLayer);
            if (d->antialiasing)
                strokePainter.setRenderHint(QPainter::Antialiasing);
            strokePainter.setPen(pen);
            strokePainter.drawPoint(pos.x(), pos.y());
            strokePainter.end();

            const int half = pen.width() / 2 + 1;
            d->strokeBounds = QRect(pos, pos).adjusted(-half, -half, half, half)
                                  .intersected(canvas->rect());
            QPainter canvasPainter(canvas);
            canvasPainter.setCompositionMode(QPainter::CompositionMode_Source);
            canvasPainter.drawImage(d->strokeBounds.topLeft(),
                                    d->baseSnapshot, d->strokeBounds);
            canvasPainter.setCompositionMode(QPainter::CompositionMode_SourceOver);
            canvasPainter.setOpacity(realVal);
            canvasPainter.drawImage(d->strokeBounds.topLeft(),
                                    d->strokeLayer, d->strokeBounds);
            canvasPainter.end();
        } else {
            QPainter painter(m_paintDevice);
            painter.setPen(pen);
            painter.drawPoint(pos.x(), pos.y());
            painter.end();
        }
    }

    const QPoint prevPos = d->hasLastPos ? d->lastPos : pos;
    d->lastPos = pos;
    d->hasLastPos = true;
    const int half = pen.width() / 2 + 1;
    // Shift+click paints the whole segment prevPos->pos; a plain press
    // paints just the point. Cover both.
    emit painted(m_paintDevice,
                 QRect(prevPos, pos).normalized()
                     .adjusted(-half, -half, half, half));
}

void PaintBrushTool::onMouseRelease(const QPoint &pos)
{
    Q_UNUSED(pos);
    d->mouseButton = Qt::NoButton;
    // Keep lastPos/hasLastPos as the anchor for a following Shift+click
    // straight line; clearing them here made that path unreachable.
    // Release soft-brush buffers so they don't hold onto large image data
    // between strokes.
    d->strokeLayer = QImage();
    d->baseSnapshot = QImage();
    d->strokeBounds = QRect();
}

void PaintBrushTool::onDeactivated()
{
    // The Shift+click anchor belongs to the canvas/tool session it was
    // painted in; do not carry it across a tool switch.
    d->hasLastPos = false;
    d->mouseButton = Qt::NoButton;
}

void PaintBrushTool::onMouseMove(const QPoint &pos)
{
    if (m_paintDevice && d->mouseButton != Qt::NoButton) {
        QPen pen = d->mouseButton == Qt::LeftButton ? d->primaryPen : d->secondaryPen;
        int w = pen.width();
        double realVal = double(d->pressure / double(100.0));

        if (d->pressure < 100 && !d->strokeLayer.isNull()) {
            // Soft-brush path: append the new segment to strokeLayer (at full opacity),
            // then restore the canvas from baseSnapshot and composite the whole
            // accumulated stroke at the configured pressure opacity.  This prevents
            // consecutive segment endpoints from being painted twice, which is what
            // caused the visible darker circles when pressure was below 100 %.
            QPainter strokePainter(&d->strokeLayer);
            if (d->antialiasing)
                strokePainter.setRenderHint(QPainter::Antialiasing);

            if (pen.capStyle() == Qt::SquareCap && w > 1) {
                strokePainter.setPen(QPen(pen.color()));
                QBrush brush(pen.color());
                strokePainter.setBrush(brush);

                int x1 = d->lastPos.x();
                int x2 = pos.x();
                int y1 = d->lastPos.y();
                int y2 = pos.y();

                if (x1 > x2) {
                    int temp = x1; x1 = x2; x2 = temp;
                    temp = y1; y1 = y2; y2 = temp;
                }
                for (int y, x = x1; x < x2; x += w/2) {
                    y = (x - x1)*(y2 - y1)/(x2 - x1) + y1;
                    strokePainter.drawRect(QRect(x - w/2, y - w/2, w, w));
                }

                if (y1 > y2) {
                    int temp = x1; x1 = x2; x2 = temp;
                    temp = y1; y1 = y2; y2 = temp;
                }
                for (int x, y = y1; y < y2; y += w/2) {
                    x = (y - y1)*(x2 - x1)/(y2 - y1) + x1;
                    strokePainter.drawRect(QRect(x - w/2, y - w/2, w, w));
                }
            } else {
                strokePainter.setPen(pen);
                strokePainter.drawLine(d->lastPos, pos);
            }
            strokePainter.end();

            // Composite: restore canvas to pre-stroke state, then paint the
            // accumulated stroke at the configured opacity in one pass --
            // but only inside the stroke's bounding box. Outside it neither
            // buffer differs from the canvas, so full-frame restore +
            // composite per move event was wasted work on large photos.
            QImage *canvas = static_cast<QImage*>(m_paintDevice);
            const int half = w / 2 + 1;
            const QRect segment = QRect(d->lastPos, pos).normalized()
                                      .adjusted(-half, -half, half, half);
            d->strokeBounds = d->strokeBounds.isNull()
                    ? segment
                    : d->strokeBounds.united(segment);
            d->strokeBounds = d->strokeBounds.intersected(canvas->rect());
            QPainter canvasPainter(canvas);
            canvasPainter.setCompositionMode(QPainter::CompositionMode_Source);
            canvasPainter.drawImage(d->strokeBounds.topLeft(),
                                    d->baseSnapshot, d->strokeBounds);
            canvasPainter.setCompositionMode(QPainter::CompositionMode_SourceOver);
            canvasPainter.setOpacity(realVal);
            canvasPainter.drawImage(d->strokeBounds.topLeft(),
                                    d->strokeLayer, d->strokeBounds);
            canvasPainter.end();
        } else {
            // Full-opacity path: paint directly onto the canvas (existing behaviour).
            QPainter painter(m_paintDevice);

            if (d->antialiasing)
                painter.setRenderHint(QPainter::Antialiasing);

            painter.setOpacity(realVal);

            if(pen.capStyle() == Qt::SquareCap && w > 1)
            {
                painter.setPen(QPen(pen.color()));
                QBrush brush(pen.color());
                painter.setBrush(brush);

                int x1 = d->lastPos.x();
                int x2 = pos.x();
                int y1 = d->lastPos.y();
                int y2 = pos.y();

                if(x1 > x2) {
                    int temp = x1; x1 = x2; x2 = temp;
                    temp = y1; y1 = y2; y2 = temp;
                }
                for(int y, x = x1; x < x2; x += w/2) {
                    y = (x - x1)*(y2 - y1)/(x2 - x1) + y1;
                    painter.drawRect(QRect(x - w/2, y - w/2, w, w));
                }

                if(y1 > y2) {
                    int temp = x1; x1 = x2; x2 = temp;
                    temp = y1; y1 = y2; y2 = temp;
                }
                for(int x, y = y1; y < y2; y += w/2) {
                    x = (y - y1)*(x2 - x1)/(y2 - y1) + x1;
                    painter.drawRect(QRect(x - w/2, y - w/2, w, w));
                }
            }
            else
            {
                painter.setPen(pen);
                painter.drawLine(d->lastPos, pos);
            }
        }

        QPoint prevPos = d->lastPos;
        d->lastPos = pos;
        // Soft-brush path recomposites the stroke bounds; full-opacity
        // path only touches the stroke segment. Either way the dirty
        // region is brush-sized, never the whole image.
        if (d->pressure < 100 && !d->strokeLayer.isNull()) {
            emit painted(m_paintDevice, d->strokeBounds);
        } else {
            int w = pen.width();
            int half = w / 2 + 1;
            QRect dirty = QRect(prevPos, pos).normalized().adjusted(-half, -half, half, half);
            emit painted(m_paintDevice, dirty);
        }
    }
}
