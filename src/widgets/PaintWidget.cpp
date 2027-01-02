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

// Paint widget class. Handles the drawing area.

//#include <QDebug>

#include <QLabel>
#include <QPainter>
#include <QPainterPath>
#include <QMouseEvent>
#include <QScrollBar>
#include <QGraphicsScene>
#include <QGraphicsSceneMouseEvent>
#include <QGraphicsProxyWidget>
#include <QGraphicsEffect>
#include <QImageReader>
#include <QFileInfo>
#include <QTimer>
#include <QtMath>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QTransform>
#include <QCursor>
#include <QPixmap>
#include <QSet>

#include <Magick++.h>

#include <functional>
#include <algorithm>

#include <QGraphicsItem>
#include <QStyleOptionGraphicsItem>

#include "../Settings.h"
#include "PaintWidget.h"
#include "./Tool.h"
#include "RulerWidget.h"
#include "../document/Document.h"

// Scene coordinates are continuous; the pixel under a point is its floor,
// not its truncation toward zero (which maps -0.5 to pixel 0 instead of -1).
static QPoint scenePosToPixel(const QPointF &pos)
{
    return QPoint(qFloor(pos.x()), qFloor(pos.y()));
}

// The image is loaded with QImageReader::setAutoTransform(true), so the
// EXIF orientation is already baked into the pixels. Reset the tag in the
// preserved EXIF blob to 1 (normal); otherwise viewers would rotate the
// saved file a second time. Bounds-checked TIFF walk: any malformed blob
// is left untouched.
static void resetExifOrientation(QByteArray &blob)
{
    int tiffOffset = 0;
    if (blob.left(6) == QByteArray("Exif\0\0", 6))
        tiffOffset = 6;
    if (blob.size() < tiffOffset + 8)
        return;

    const auto byteAt = [&blob](int offset) -> int {
        return static_cast<unsigned char>(blob.at(offset));
    };
    bool littleEndian;
    if (byteAt(tiffOffset) == 'I' && byteAt(tiffOffset + 1) == 'I')
        littleEndian = true;
    else if (byteAt(tiffOffset) == 'M' && byteAt(tiffOffset + 1) == 'M')
        littleEndian = false;
    else
        return;

    const auto read16 = [&](int offset) -> quint32 {
        const quint32 b0 = static_cast<quint32>(byteAt(offset));
        const quint32 b1 = static_cast<quint32>(byteAt(offset + 1));
        return littleEndian ? (b0 | (b1 << 8)) : ((b0 << 8) | b1);
    };
    const auto read32 = [&](int offset) -> quint32 {
        quint32 value = 0;
        for (int i = 0; i < 4; ++i) {
            const int shift = littleEndian ? 8 * i : 8 * (3 - i);
            value |= static_cast<quint32>(byteAt(offset + i)) << shift;
        }
        return value;
    };
    const auto write16 = [&](int offset, quint32 value) {
        if (littleEndian) {
            blob.data()[offset] = static_cast<char>(value & 0xff);
            blob.data()[offset + 1] = static_cast<char>((value >> 8) & 0xff);
        } else {
            blob.data()[offset] = static_cast<char>((value >> 8) & 0xff);
            blob.data()[offset + 1] = static_cast<char>(value & 0xff);
        }
    };
    const auto write32 = [&](int offset, quint32 value) {
        if (littleEndian) {
            for (int i = 0; i < 4; ++i)
                blob.data()[offset + i] = static_cast<char>((value >> (8 * i)) & 0xff);
        } else {
            for (int i = 0; i < 4; ++i)
                blob.data()[offset + i] = static_cast<char>((value >> (8 * (3 - i))) & 0xff);
        }
    };

    if (read16(tiffOffset + 2) != 42)
        return;
    quint32 ifdOffset = read32(tiffOffset + 4);
    // IFD0, then the thumbnail IFD1 chain; cap iterations against cycles.
    for (int ifdIndex = 0; ifdIndex < 4 && ifdOffset != 0; ++ifdIndex) {
        const qint64 ifdPos = static_cast<qint64>(tiffOffset) + ifdOffset;
        if (ifdPos + 2 > blob.size())
            return;
        const quint32 entryCount = read16(static_cast<int>(ifdPos));
        const qint64 entriesPos = ifdPos + 2;
        const qint64 nextPos = entriesPos + static_cast<qint64>(entryCount) * 12;
        if (nextPos + 4 > blob.size())
            return;
        for (quint32 i = 0; i < entryCount; ++i) {
            const int entryPos = static_cast<int>(entriesPos + static_cast<qint64>(i) * 12);
            if (read16(entryPos) != 0x0112) // Orientation
                continue;
            const quint32 type = read16(entryPos + 2);
            const quint32 count = read32(entryPos + 4);
            if (count < 1)
                continue;
            if (type == 3)       // SHORT, stored in the first two value bytes
                write16(entryPos + 8, 1);
            else if (type == 4)  // LONG (non-standard for orientation)
                write32(entryPos + 8, 1);
        }
        ifdOffset = read32(static_cast<int>(nextPos));
    }
}

// ---------------------------------------------------------------------------
// ImageCanvasItem — custom QGraphicsItem that paints directly from a QImage*,
// compositing checkers only for the exposed (dirty) region.  Zero extra copies.
// ---------------------------------------------------------------------------
class ImageCanvasItem : public QGraphicsItem
{
public:
    // Pointer into PaintWidgetPrivate — never own this. The item paints
    // the document composite, not any single layer.
    const Document *m_document   = nullptr;
    // Optional overlay (e.g. tool preview line).  Null size = no overlay.
    QImage        m_overlay;
    QPainter::CompositionMode m_overlayMode = QPainter::CompositionMode_SourceOver;
    bool          m_hasOverlay   = false;

    // Selection polygon to paint on top (may be empty).
    const QPolygon *m_selection          = nullptr;
    bool            m_selectionVisible   = false;
    bool            m_hotspotVisible     = false;

    // drawSelection callback — we call it via a std::function so we don't need
    // to duplicate the selection drawing logic.
    std::function<void(QPainter &)> drawSelectionFn;

    // Runs before drawing so a repaint that beats the update timer can't show
    // paint outside the selection.
    std::function<void()> beforePaintFn;
    // Free-transform preview: replacement pixels for one layer plus a
    // callback drawing the control box/handles on top.
    const QImage *m_transformPreview = nullptr;
    int m_transformLayer = -1;
    // Zoomed-out display cache (single opaque layer): the whole canvas
    // pre-scaled once per (image version, zoom), so scrolling blits a
    // small image instead of resampling the full photo every frame.
    mutable QImage m_scaledCache;
    mutable qint64 m_scaledCacheKey = 0;
    mutable qreal  m_scaledCacheScale = 0;
    std::function<void(QPainter &)> drawTransformFn;

    QRectF boundingRect() const override
    {
        return m_document ? QRectF(QPoint(0, 0), m_document->canvasSize())
                              .adjusted(-256, -256, 256, 256) : QRectF();
    }

    void paint(QPainter *painter, const QStyleOptionGraphicsItem *option, QWidget *) override
    {
        if (!m_document || m_document->layers.isEmpty()) return;
        if (beforePaintFn) beforePaintFn();

        const QRect canvasRect(QPoint(0, 0), m_document->canvasSize());
        const QRect exposed = option->exposedRect.toAlignedRect().intersected(canvasRect);
        if (exposed.isEmpty()) return;

        const bool opaque = m_document->isSingleOpaqueLayer() && m_transformLayer < 0;

        if (opaque) {
            // Single opaque layer is exactly the composite: draw it (and
            // any overlay) straight to the screen. The old code copied
            // the exposed rect into a temporary tile first, doubling the
            // pixel traffic on every repaint -- the common case.
            const QImage &src = m_document->layers.first().image;
            const qreal viewScale = painter->transform().m11();
            if (viewScale > 0 && viewScale < 0.99) {
                if (m_scaledCacheKey != src.cacheKey()
                        || qAbs(m_scaledCacheScale - viewScale) > 0.001) {
                    m_scaledCache = src.scaled(
                        qMax(1, qRound(src.width() * viewScale)),
                        qMax(1, qRound(src.height() * viewScale)),
                        Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
                    m_scaledCacheKey = src.cacheKey();
                    m_scaledCacheScale = viewScale;
                }
                const QRectF srcRect(exposed.x() * viewScale,
                                     exposed.y() * viewScale,
                                     exposed.width() * viewScale,
                                     exposed.height() * viewScale);
                painter->drawImage(QRectF(exposed), m_scaledCache, srcRect);
            } else {
                painter->drawImage(exposed, src, exposed);
            }
            if (m_hasOverlay && !m_overlay.isNull()) {
                painter->save();
                painter->setCompositionMode(m_overlayMode);
                painter->drawImage(exposed, m_overlay, exposed);
                painter->restore();
            }
        } else {
            // Composite into a small temporary surface covering only the
            // exposed rect: checkers, then the layer composite, then overlay.
            QImage tile(exposed.size(), QImage::Format_ARGB32_Premultiplied);
            QPainter p(&tile);
            // Cache the checker texture: reloading it from resources on
            // every paint event was pure overhead.
            static const QBrush checkerBrush = []() {
                QBrush brush;
                brush.setTextureImage(
                    QImage(":/pixmaps/assets/pixmaps/checkers.png"));
                return brush;
            }();
            p.setCompositionMode(QPainter::CompositionMode_Source);
            p.fillRect(tile.rect(), checkerBrush);
            p.setCompositionMode(QPainter::CompositionMode_SourceOver);
            p.drawImage(QPoint(0, 0), (m_transformLayer >= 0 && m_transformPreview)
                        ? m_document->compositeRegion(exposed, m_transformLayer,
                                                      *m_transformPreview)
                        : m_document->compositeRegion(exposed));
            if (m_hasOverlay && !m_overlay.isNull()) {
                p.setCompositionMode(m_overlayMode);
                p.drawImage(QPoint(0, 0), m_overlay, exposed);
            }
            p.end();
            painter->drawImage(exposed.topLeft(), tile);
        }

        if (m_selectionVisible && m_selection && !m_selection->isEmpty() && drawSelectionFn) {
            drawSelectionFn(*painter);
        }
        if (m_transformLayer >= 0 && drawTransformFn)
            drawTransformFn(*painter);
    }
};

#include "QProgressIndicator.h"

class PaintWidgetPrivate : public QGraphicsScene
{
public:
    PaintWidgetPrivate(PaintWidget *widget) :
        QGraphicsScene(widget)
    {
        currentTool = 0;
        scale = 1.0f;
        q = widget;
        q->setScene(this);

        isSelectionVisible = true;
        hotspotVisible = false;

        updateTimer = new QTimer(this);
        updateTimer->setSingleShot(true);
        updateTimer->setInterval(0);
        connect(updateTimer, &QTimer::timeout, [this]() { flushPendingUpdate(); });
    }
    ~PaintWidgetPrivate()
    {
    }

    void initialize(const QImage &image)
    {
        QImage img = image;
        if (img.hasAlphaChannel()) {
            // Convert to RGB32 if no pixel is actually transparent so that
            // format-based checks (e.g. eraser transparency) behave correctly.
            // 32-bit layouts share the QRgb scanline layout; scanning
            // them directly avoids a full-image convert + allocation
            // on every open (the common PNG/JPEG cases).
            const QImage argb = (img.format() == QImage::Format_ARGB32
                    || img.format() == QImage::Format_ARGB32_Premultiplied
                    || img.format() == QImage::Format_RGB32)
                    ? img : img.convertToFormat(QImage::Format_ARGB32);
            bool actuallyTransparent = false;
            for (int y = 0; y < argb.height() && !actuallyTransparent; ++y) {
                const QRgb *line = reinterpret_cast<const QRgb *>(argb.constScanLine(y));
                for (int x = 0; x < argb.width() && !actuallyTransparent; ++x) {
                    if (qAlpha(line[x]) < 255)
                        actuallyTransparent = true;
                }
            }
            if (!actuallyTransparent)
                img = img.convertToFormat(QImage::Format_RGB32);
        }
        document = Document(img);
        q->setSceneRect(img.rect());

        canvas = new ImageCanvasItem();
        canvas->m_document = &document;
        canvas->m_selection = &this->selection;
        canvas->m_selectionVisible = this->isSelectionVisible;
        canvas->drawSelectionFn = [this](QPainter &painter){ drawSelection(painter); };
        canvas->beforePaintFn = [this](){ applySelectionMask(); };
        canvas->drawTransformFn = [this](QPainter &painter){ drawTransform(painter); };
        addItem(canvas);

        q->setStyleSheet("background-color: rgb(160, 160, 160);");
    }

    void drawSelection(QPainter &painter)
    {
        // Antialiased outline with round joins: without this the marquee
        // stair-steps badly on ellipse/lasso/wand selections, especially
        // zoomed out.
        painter.setRenderHint(QPainter::Antialiasing, true);
        // Keep screen-visible line width at ~2px regardless of zoom and
        // device pixel ratio: image-space width = desired_screen_px / (scale * dpr).
        float dpr = q->devicePixelRatioF();
        float effectiveScale = scale * dpr;
        float scaledVal = qBound(1.0f, 2.0f / effectiveScale, 20.0f);
        // Corner size must match PointerTool's hit-test formula exactly,
        // which is based on the zoom scale alone (m_scale), not on
        // scale * devicePixelRatio. Using effectiveScale here made the
        // drawn squares disagree with the clickable squares on HiDPI
        // displays (e.g. scale 0.6 / dpr 2: drawn 20, clickable 50).
        // The dpr still applies to the line width above, which is a
        // purely visual quantity with no hit-test counterpart.
        const int cornerSize = (scale > 1.0f) ? 20 : (scale < 0.5f ? 100 : 50);

        //Draw the selection hotspots. Uses the bounding box so this works for
        //rect, ellipse and lasso selections alike, matching PointerTool's
        //corner hit-test geometry. Edges are resized by dragging the
        //selection border itself (see PointerTool's edge hit-test strips),
        //so no separate edge handles are drawn here.
        QRect rect = selection.boundingRect();
        if(rect.width() > 0 && rect.height() > 0 && hotspotVisible)
        {
            QPoint topLeft = rect.topLeft();
            QPoint bottomRight = rect.bottomRight();

            QRect tl(topLeft.x(),                  topLeft.y(),                  cornerSize, cornerSize);
            QRect tr(bottomRight.x() - cornerSize, topLeft.y(),                  cornerSize, cornerSize);
            QRect br(bottomRight.x() - cornerSize, bottomRight.y() - cornerSize, cornerSize, cornerSize);
            QRect bl(topLeft.x(),                  bottomRight.y() - cornerSize, cornerSize, cornerSize);

            // Thin dotted outline of the bounding box itself — skipped for
            // plain rectangle selections (where it would exactly overlap the
            // selection outline and add nothing). For ellipse/lasso
            // selections it shows the resize boundary that the corner
            // handles and edge-drag strips operate on.
            const bool isRectSelection = (selection == QPolygon(rect));
            if (!isRectSelection)
            {
                const float boundWidth = qBound(0.5f, 1.0f / effectiveScale, 10.0f);
                QPen boundBg(Qt::white, boundWidth, Qt::DotLine);
                painter.setPen(boundBg);
                painter.setBrush(QBrush());
                painter.drawRect(rect);

                QPen boundFg(Qt::gray, boundWidth, Qt::DotLine);
                boundFg.setDashOffset(2);
                painter.setPen(boundFg);
                painter.drawRect(rect);
            }

            QPen penbg = QPen(QBrush(), scaledVal, Qt::SolidLine);
            penbg.setColor(Qt::white);
            painter.setPen(penbg);
            painter.setBrush(QBrush());
            painter.drawPolygon(tl);
            painter.drawPolygon(tr);
            painter.drawPolygon(br);
            painter.drawPolygon(bl);

            QPen cornerpen = QPen(QBrush(), scaledVal, Qt::DashLine);
            cornerpen.setColor(Qt::gray);
            painter.setPen(cornerpen);
            painter.setBrush(QBrush());
            painter.drawPolygon(tl);
            painter.drawPolygon(tr);
            painter.drawPolygon(br);
            painter.drawPolygon(bl);
        }
        //Grey and white dashed line for visibility no matter the background colours
        QPen penbg = QPen(QBrush(), scaledVal, Qt::SolidLine,
                          Qt::RoundCap, Qt::RoundJoin);
        penbg.setColor(Qt::white);
        painter.setPen(penbg);
        painter.setBrush(QBrush());
        painter.drawPolygon(selection, Qt::WindingFill);

        QPen pen = QPen(QBrush(), scaledVal, Qt::DashLine,
                        Qt::RoundCap, Qt::RoundJoin);
        pen.setColor(Qt::gray);
        painter.setPen(pen);
        painter.setBrush(QBrush());
        painter.drawPolygon(selection, Qt::WindingFill);
    }

    // Invalidate the canvas item for the given region (or fully if null).
    // The item's paint() will composite checkers/overlay/selection on demand,
    // touching only the pixels Qt actually needs to redraw.
    void updateImageCanvas(const QRect &region = QRect())
    {
        canvas->m_hasOverlay = false;
        canvas->m_selectionVisible = isSelectionVisible;
        if (region.isNull())
            canvas->update();
        else
            canvas->update(QRectF(region));
    }

    void updateImageCanvasWithOverlay(const QImage &overlayImage, QPainter::CompositionMode mode, const QRect &region = QRect())
    {
        canvas->m_overlay      = overlayImage;
        canvas->m_overlayMode  = mode;
        canvas->m_hasOverlay   = true;
        canvas->m_selectionVisible = isSelectionVisible;
        if (region.isNull())
            canvas->update();
        else
            canvas->update(QRectF(region));
    }

    void scheduleCanvasUpdate(const QRect &dirty = QRect())
    {
        pendingOverlayUpdate = false;
        pendingCanvasUpdate = true;
        // Accumulate dirty rects: null means full image
        if (dirty.isNull() || pendingDirtyRect.isNull())
            pendingDirtyRect = QRect();
        else
            pendingDirtyRect = pendingDirtyRect.united(dirty);
        if (!updateTimer->isActive())
            updateTimer->start();
    }

    void scheduleOverlayUpdate(const QImage &overlay, QPainter::CompositionMode mode, const QRect &dirty = QRect())
    {
        pendingOverlayImage = overlay;
        pendingOverlayMode = mode;
        pendingOverlayUpdate = true;
        if (dirty.isNull() || pendingDirtyRect.isNull())
            pendingDirtyRect = QRect();
        else
            pendingDirtyRect = pendingDirtyRect.united(dirty);
        if (!updateTimer->isActive())
            updateTimer->start();
    }

    // Only call once all tool QPainter scopes on d->document.activeImage() have unwound.
    void applySelectionMask()
    {
        if (pendingSelectionMask) {
            pendingSelectionMask = false;
            if (!selection.isEmpty() && !preStrokeSnapshot.isNull()
                    && preStrokeSnapshot.size()
                           == document.activeImage().size()) {
                // Restore pre-stroke pixels only where the tool actually
                // painted AND outside the selection. The old code copied
                // and redrew the whole image on every flush, so painting
                // with a selection on a large photo was full-frame work
                // per mouse move. A null dirty rect means "unknown", in
                // which case fall back to the full canvas.
                const QRect canvas(QPoint(0, 0), document.activeImage().size());
                const QRect dirty = pendingMaskFull
                        ? canvas
                        : pendingMaskRect.intersected(canvas);
                pendingMaskRect = QRect();
                pendingMaskFull = true;
                if (dirty.isEmpty())
                    return;
                QPainterPath outside;
                outside.addRect(QRectF(dirty));
                outside = outside.subtracted(
                            PaintWidget::selectionClipPath(selection));
                if (outside.isEmpty())
                    return;
                QPainter p(&document.activeImage());
                p.setRenderHint(QPainter::Antialiasing, true);
                p.setCompositionMode(QPainter::CompositionMode_Source);
                p.setClipPath(outside);
                p.drawImage(dirty.topLeft(), preStrokeSnapshot, dirty);
            } else {
                pendingMaskRect = QRect();
                pendingMaskFull = true;
            }
        }
    }

    void flushPendingUpdate()
    {
        applySelectionMask();
        QRect dirty = pendingDirtyRect;
        pendingDirtyRect = QRect();
        if (pendingOverlayUpdate) {
            pendingOverlayUpdate = false;
            updateImageCanvasWithOverlay(pendingOverlayImage, pendingOverlayMode, dirty);
        } else if (pendingCanvasUpdate) {
            pendingCanvasUpdate = false;
            updateImageCanvas(dirty);
        }
    }

    void resetPendingUpdates()
    {
        updateTimer->stop();
        pendingCanvasUpdate = false;
        pendingOverlayUpdate = false;
        pendingSelectionMask = false;
        pendingMaskRect = QRect();
        pendingMaskFull = true;
        pendingDirtyRect = QRect();
    }

    // Returns true when a size change invalidated (and cleared) the
    // selection, whose coordinates no longer refer to the same pixels.
    bool setImage(const QImage &image)
    {
        resetPendingUpdates();
        bool sizeChanged = (document.activeImage().size() != image.size());
        const bool selectionCleared = sizeChanged && !selection.isEmpty();
        if (selectionCleared)
            selection.clear();
        if(sizeChanged)
        {
            q->setSceneRect(image.rect());
        }
        if (sizeChanged && document.layerCount() > 1) {
            // A size-changing replacement (crop, rotate, frame, canvas
            // resize...) was computed from one layer's pixels; there is
            // no per-layer mapping for it yet, so the document flattens
            // to that result. Undo restores the full layer stack.
            // Image > Resize scales every layer instead (resizeDocument).
            document = Document(image);
        } else {
            document.activeImage() = image;
            // A filter result replaces the pixels; the layer is no
            // longer editable text (undo restores it).
            document.activeLayer().isText = false;
        }
        this->updateImageCanvas();
        // Adjust the grid if the image size changed and the grid is currently enabled
        if(sizeChanged && showGridEnabled)
        {
            for (int i = 0; i < lines.length(); i++)
            {
                q->scene()->removeItem(lines[i]);
            }
            lines.clear();
            QPen pen(Qt::gray);
            pen.setCosmetic(true);
            for (int x = 0; x <= image.width(); x += gridWidth)
            {
                xline = q->scene()->addLine(x, 0, x, image.height(), pen);
                lines.append(xline);
            }
            for (int y = 0; y <= image.height(); y += gridWidth)
            {
                yline = q->scene()->addLine(0, y, image.width(), y, pen);
                lines.append(yline);
            }
        }
        return selectionCleared;
    }

    void disconnectLastTool()
    {
        QObject::disconnect(lastConnection);
        QObject::disconnect(lastOverlayConnection);
        QObject::disconnect(cursorConnection);
        QObject::disconnect(selectionConnection);
        lastConnection = {};
        lastOverlayConnection = {};
        cursorConnection = {};
        selectionConnection = {};
    }


    // ---- Free transform (stage 2) ----
    // Preview only until confirmed: the layer's pixels are untouched,
    // the canvas composites transformPreview in its place. Confirm
    // bakes the preview as the new layer image (one resample, one undo
    // step); cancel simply drops the preview.
    bool transforming = false;
    int transformLayer = -1;
    QImage transformContent;      // cropped non-transparent content
    QImage transformPreview;      // full-canvas preview pixels
    QPointF transformCenter;
    QSizeF transformSize;
    qreal transformAngle = 0.0;   // degrees, clockwise
    int transformDragMode = -1;   // -1 none, 0..7 handle, 8 move, 9 rotate
    QPointF transformDragStart;
    QPointF transformStartCenter;
    QSizeF transformStartSize;
    qreal transformStartAngle = 0.0;
    qreal transformStartPointerAngle = 0.0;
    QDialog *transformDialog = nullptr;
    QDoubleSpinBox *transformXSpin = nullptr;
    QDoubleSpinBox *transformYSpin = nullptr;
    QDoubleSpinBox *transformWSpin = nullptr;
    QDoubleSpinBox *transformHSpin = nullptr;
    QDoubleSpinBox *transformAngleSpin = nullptr;
    bool transformSyncing = false;
    // Text-layer transform: preview/confirm re-render from parameters
    // (crisp at any scale) instead of resampling baked pixels.
    QSizeF transformTextBaseSize;
    int transformTextBaseFontPx = 0;

    QTransform transformMatrix() const
    {
        QTransform t;
        t.translate(transformCenter.x(), transformCenter.y());
        t.rotate(transformAngle);
        return t;
    }

    QPointF transformHandlePos(int handle) const
    {
        const qreal hw = transformSize.width() / 2.0;
        const qreal hh = transformSize.height() / 2.0;
        const QPointF local[8] = {
            {-hw, -hh}, {0, -hh}, {hw, -hh}, {hw, 0},
            {hw, hh}, {0, hh}, {-hw, hh}, {-hw, 0}
        };
        return transformMatrix().map(local[handle]);
    }

    // Rotate handles sit outside the four corners, along the diagonal,
    // so users can see rotation is draggable (corner = scale).
    QPointF transformRotateHandlePos(int corner) const
    {
        const QPointF c = transformHandlePos(corner * 2);
        QPointF dir = c - transformCenter;
        const qreal len = qSqrt(dir.x() * dir.x() + dir.y() * dir.y());
        if (len > 0)
            dir /= len;
        return c + dir * (26.0 / qMax(0.05f, scale));
    }

    static QCursor rotateCursor()
    {
        static QCursor cursor = []() {
            QPixmap pix(32, 32);
            pix.fill(Qt::transparent);
            QPainter painter(&pix);
            painter.setRenderHint(QPainter::Antialiasing);
            QPen pen(Qt::black, 2.5);
            painter.setPen(pen);
            painter.setBrush(Qt::NoBrush);
            painter.drawArc(QRectF(6, 6, 20, 20), 40 * 16, 280 * 16);
            painter.setBrush(Qt::black);
            const QPointF tip(24.5, 8.5);
            painter.drawPolygon(QPolygonF({tip, QPointF(18, 7),
                                           QPointF(23, 14)}));
            return QCursor(pix, 16, 16);
        }();
        return cursor;
    }

    void updateTransformPreview()
    {
        if (transformLayer >= 0 && transformLayer < document.layerCount()
                && document.layers.at(transformLayer).isText) {
            Layer preview = document.layers.at(transformLayer);
            preview.textRect = QRectF(
                        transformCenter.x() - transformSize.width() / 2.0,
                        transformCenter.y() - transformSize.height() / 2.0,
                        transformSize.width(), transformSize.height());
            preview.textRotation = transformAngle;
            if (transformTextBaseSize.height() > 0
                    && transformTextBaseFontPx > 0) {
                const qreal ratio = transformSize.height()
                        / transformTextBaseSize.height();
                preview.font.setPixelSize(qMax(1, qRound(
                        transformTextBaseFontPx * ratio)));
            }
            renderTextLayer(preview, document.canvasSize());
            transformPreview = preview.image;
            canvas->m_transformPreview = &transformPreview;
            canvas->m_transformLayer = transformLayer;
            canvas->update();
            syncTransformDialog();
            return;
        }
        transformPreview = QImage(document.canvasSize(),
                                  QImage::Format_ARGB32_Premultiplied);
        transformPreview.fill(Qt::transparent);
        // Pre-shrink in halves for large reductions so the final
        // bilinear pass does not alias (mipmap-style).
        QImage content = transformContent;
        while (content.width() > transformSize.width() * 2
               && content.height() > transformSize.height() * 2
               && content.width() > 2 && content.height() > 2) {
            content = content.scaled(content.width() / 2, content.height() / 2,
                                     Qt::IgnoreAspectRatio,
                                     Qt::SmoothTransformation);
        }
        QPainter painter(&transformPreview);
        painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
        painter.setTransform(transformMatrix());
        painter.drawImage(QRectF(-transformSize.width() / 2.0,
                                 -transformSize.height() / 2.0,
                                 transformSize.width(),
                                 transformSize.height()),
                          content);
        painter.end();
        canvas->m_transformPreview = &transformPreview;
        canvas->m_transformLayer = transformLayer;
        canvas->update();
        syncTransformDialog();
    }

    void syncTransformDialog()
    {
        if (!transformDialog || transformSyncing)
            return;
        transformSyncing = true;
        transformXSpin->setValue(transformCenter.x() - transformSize.width() / 2.0);
        transformYSpin->setValue(transformCenter.y() - transformSize.height() / 2.0);
        transformWSpin->setValue(transformSize.width());
        transformHSpin->setValue(transformSize.height());
        transformAngleSpin->setValue(transformAngle);
        transformSyncing = false;
    }

    void applyTransformDialogValues()
    {
        if (!transforming || transformSyncing)
            return;
        transformSize = QSizeF(qMax(1.0, transformWSpin->value()),
                               qMax(1.0, transformHSpin->value()));
        transformCenter = QPointF(transformXSpin->value() + transformSize.width() / 2.0,
                                  transformYSpin->value() + transformSize.height() / 2.0);
        transformAngle = transformAngleSpin->value();
        updateTransformPreview();
    }

    bool beginTransform()
    {
        if (transforming)
            return true;
        if (document.activeLayer().isText) {
            const Layer &layer = document.activeLayer();
            transformContent = QImage();
            transformCenter = layer.textRect.center();
            transformSize = layer.textRect.size();
            transformAngle = layer.textRotation;
            transformTextBaseSize = layer.textRect.size();
            transformTextBaseFontPx = layer.font.pixelSize() > 0
                    ? layer.font.pixelSize() : 12;
            transformLayer = document.activeIndex();
            transforming = true;
            transformDragMode = -1;
            updateTransformPreview();
            return true;
        }
        const QImage image = document.activeImage().convertToFormat(
                    QImage::Format_ARGB32_Premultiplied);
        // Bounding box of non-transparent content.
        int minX = image.width(), minY = image.height(), maxX = -1, maxY = -1;
        for (int y = 0; y < image.height(); ++y) {
            const QRgb *line = reinterpret_cast<const QRgb *>(
                        image.constScanLine(y));
            for (int x = 0; x < image.width(); ++x) {
                if (qAlpha(line[x]) > 0) {
                    minX = qMin(minX, x); maxX = qMax(maxX, x);
                    minY = qMin(minY, y); maxY = qMax(maxY, y);
                }
            }
        }
        if (maxX < 0)
            return false; // fully transparent layer: nothing to transform
        const QRect bbox(minX, minY, maxX - minX + 1, maxY - minY + 1);
        transformContent = image.copy(bbox);
        transformCenter = QRectF(bbox).center();
        transformSize = QSizeF(bbox.size());
        transformAngle = 0.0;
        transformLayer = document.activeIndex();
        transforming = true;
        transformDragMode = -1;
        updateTransformPreview();
        return true;
    }

    void endTransform(bool bake)
    {
        if (!transforming)
            return;
        if (bake && transformLayer >= 0
                && transformLayer < document.layerCount()) {
            Layer &layer = document.layers[transformLayer];
            if (layer.isText) {
                layer.textRect = QRectF(
                            transformCenter.x() - transformSize.width() / 2.0,
                            transformCenter.y() - transformSize.height() / 2.0,
                            transformSize.width(), transformSize.height());
                layer.textRotation = transformAngle;
                if (transformTextBaseSize.height() > 0
                        && transformTextBaseFontPx > 0) {
                    const qreal ratio = transformSize.height()
                            / transformTextBaseSize.height();
                    layer.font.setPixelSize(qMax(1, qRound(
                            transformTextBaseFontPx * ratio)));
                }
                renderTextLayer(layer, document.canvasSize());
            } else {
                layer.image = transformPreview;
            }
        }
        transforming = false;
        transformLayer = -1;
        transformDragMode = -1;
        transformContent = QImage();
        transformPreview = QImage();
        canvas->m_transformPreview = nullptr;
        canvas->m_transformLayer = -1;
        if (transformDialog) {
            transformDialog->close();
            transformDialog->deleteLater();
            transformDialog = nullptr;
        }
        canvas->update();
    }

    void drawTransform(QPainter &painter)
    {
        if (!transforming)
            return;
        const qreal tol = 8.0 / qMax(0.05f, scale);
        QPolygonF box;
        for (int h : {0, 2, 4, 6})
            box << transformHandlePos(h);
        const QRectF canvasRect(QPointF(0, 0), document.canvasSize());
        bool outside = false;
        for (const QPointF &pt : box)
            outside = outside || !canvasRect.contains(pt);
        QPen pen(outside ? Qt::red : QColor(0, 120, 215),
                 qMax(1.0, 1.5 / qMax(0.05f, scale)));
        painter.setPen(pen);
        painter.setBrush(Qt::NoBrush);
        painter.drawPolygon(box);
        painter.setBrush(Qt::white);
        for (int h = 0; h < 8; ++h) {
            const QPointF c = transformHandlePos(h);
            painter.drawRect(QRectF(c.x() - tol / 2, c.y() - tol / 2, tol, tol));
        }
        // Circular-arrow rotate symbols outside each corner, joined to
        // the corner by a short stem.
        const qreal r = 9.0 / qMax(0.05f, scale);
        for (int corner = 0; corner < 4; ++corner) {
            const QPointF c = transformRotateHandlePos(corner);
            painter.setBrush(Qt::NoBrush);
            painter.drawLine(transformHandlePos(corner * 2), c);
            painter.setBrush(Qt::white);
            painter.drawEllipse(c, r, r);
            painter.setBrush(Qt::NoBrush);
            const QRectF arc(c.x() - r * 0.55, c.y() - r * 0.55,
                             r * 1.1, r * 1.1);
            painter.drawArc(arc, 40 * 16, 280 * 16);
            painter.setBrush(pen.color());
            const QPointF tip = c + QPointF(r * 0.42, -r * 0.42);
            painter.drawPolygon(QPolygonF(
                {tip, tip + QPointF(-r * 0.55, -r * 0.05),
                 tip + QPointF(-r * 0.08, r * 0.55)}));
            painter.setBrush(Qt::white);
        }
    }

    // Returns true when the event was consumed by the transform.
    bool transformMousePress(QGraphicsSceneMouseEvent *event)
    {
        const QPointF pos = event->scenePos();
        const qreal tol = 10.0 / qMax(0.05f, scale);
        transformDragStart = pos;
        transformStartCenter = transformCenter;
        transformStartSize = transformSize;
        transformStartAngle = transformAngle;
        for (int corner = 0; corner < 4; ++corner) {
            if (QLineF(pos, transformRotateHandlePos(corner)).length()
                    <= tol * 1.4) {
                transformDragMode = 9;
                transformStartPointerAngle = qRadiansToDegrees(
                            qAtan2(pos.y() - transformCenter.y(),
                                   pos.x() - transformCenter.x()));
                return true;
            }
        }
        for (int h = 0; h < 8; ++h) {
            if (QLineF(pos, transformHandlePos(h)).length() <= tol) {
                transformDragMode = h;
                return true;
            }
        }
        // Inside the (rotated) box: move. Outside: rotate.
        const QPointF local = transformMatrix().inverted().map(pos);
        if (qAbs(local.x()) <= transformSize.width() / 2.0
                && qAbs(local.y()) <= transformSize.height() / 2.0) {
            transformDragMode = 8;
        } else {
            transformDragMode = 9;
            transformStartPointerAngle = qRadiansToDegrees(
                        qAtan2(pos.y() - transformCenter.y(),
                               pos.x() - transformCenter.x()));
        }
        return true;
    }

    bool transformMouseMove(QGraphicsSceneMouseEvent *event)
    {
        if (transformDragMode < 0)
            return true;
        const QPointF pos = event->scenePos();
        if (transformDragMode == 8) {
            transformCenter = transformStartCenter + (pos - transformDragStart);
        } else if (transformDragMode == 9) {
            const qreal pointer = qRadiansToDegrees(
                        qAtan2(pos.y() - transformCenter.y(),
                               pos.x() - transformCenter.x()));
            qreal angle = transformStartAngle
                    + (pointer - transformStartPointerAngle);
            if (event->modifiers() & Qt::ShiftModifier)
                angle = qRound(angle / 15.0) * 15.0;
            transformAngle = angle;
        } else {
            // Scale about the centre, in the box's unrotated frame.
            const QPointF local = transformMatrix().inverted().map(pos);
            const int h = transformDragMode;
            qreal w = transformStartSize.width();
            qreal hh = transformStartSize.height();
            if (h == 0 || h == 2 || h == 4 || h == 6 || h == 3 || h == 7)
                w = qMax(1.0, qAbs(local.x()) * 2.0);
            if (h == 0 || h == 2 || h == 4 || h == 6 || h == 1 || h == 5)
                hh = qMax(1.0, qAbs(local.y()) * 2.0);
            const bool corner = (h % 2 == 0);
            const bool lockAspect = !(event->modifiers() & Qt::AltModifier);
            if (corner && lockAspect
                    && transformStartSize.width() > 0
                    && transformStartSize.height() > 0) {
                const qreal ratio = transformStartSize.width()
                        / transformStartSize.height();
                if (w / ratio > hh)
                    hh = w / ratio;
                else
                    w = hh * ratio;
            }
            transformSize = QSizeF(w, hh);
        }
        updateTransformPreview();
        return true;
    }

    void mousePressEvent(QGraphicsSceneMouseEvent *event)
    {
        if (transforming) {
            transformMousePress(event);
            event->accept();
            return;
        }
        if (hotspotVisible) {
            hotspotVisible = false;
            updateImageCanvas();
        }
        if (currentTool && (document.activeLayer().locked
                            || document.activeLayer().isText)) {
            // Text layers are parameterised: painting tools would be
            // overwritten by the next re-render, so only non-painting
            // tools act (merge/flatten first to rasterise).
            // Locked layer: only non-painting tools may act.
            const QString toolClass =
                    QString::fromLatin1(currentTool->metaObject()->className());
            if (toolClass != QStringLiteral("MagicWandTool")
                    && toolClass != QStringLiteral("PointerTool")
                    && toolClass != QStringLiteral("ColorPickerTool")) {
                event->accept();
                return;
            }
        }
        if (currentTool)
        {
            // Set current image to the tool when we start painting.
            currentTool->setPaintDevice(&document.activeImage());
            imageChanged = false;
            // Snapshot the image before the stroke so we can mask tool painting
            // to the active selection on every subsequent paint event.
            if (!selection.isEmpty())
                preStrokeSnapshot = document.activeImage();
            else
                preStrokeSnapshot = QImage();
            currentTool->onMousePress(scenePosToPixel(event->scenePos()), event->button());
        }
    }

    void mouseMoveEvent(QGraphicsSceneMouseEvent *event)
    {
        if (transforming) {
            if (event->buttons() & Qt::LeftButton) {
                transformMouseMove(event);
                if (transformDragMode == 9)
                    q->viewport()->setCursor(rotateCursor());
                else if (transformDragMode == 8)
                    q->viewport()->setCursor(Qt::ClosedHandCursor);
            } else {
                const QPointF pos = event->scenePos();
                const qreal tol = 10.0 / qMax(0.05f, scale);
                Qt::CursorShape shape = Qt::ArrowCursor;
                bool rotate = false;
                for (int corner = 0; corner < 4 && !rotate; ++corner)
                    rotate = QLineF(pos, transformRotateHandlePos(corner))
                                 .length() <= tol * 1.4;
                if (rotate) {
                    q->viewport()->setCursor(rotateCursor());
                    event->accept();
                    return;
                }
                int hoverHandle = -1;
                for (int h = 0; h < 8; ++h)
                    if (QLineF(pos, transformHandlePos(h)).length() <= tol)
                        hoverHandle = h;
                if (hoverHandle >= 0) {
                    // Pick the resize cursor nearest the handle direction
                    // in screen space (accounts for box rotation).
                    const QPointF d = transformHandlePos(hoverHandle)
                            - transformCenter;
                    qreal deg = qRadiansToDegrees(qAtan2(d.y(), d.x()));
                    if (deg < 0) deg += 180.0;
                    if (deg < 22.5 || deg >= 157.5)
                        shape = Qt::SizeHorCursor;
                    else if (deg < 67.5)
                        shape = Qt::SizeFDiagCursor;
                    else if (deg < 112.5)
                        shape = Qt::SizeVerCursor;
                    else
                        shape = Qt::SizeBDiagCursor;
                } else {
                    const QPointF local = transformMatrix().inverted().map(pos);
                    shape = (qAbs(local.x()) <= transformSize.width() / 2.0
                             && qAbs(local.y()) <= transformSize.height() / 2.0)
                            ? Qt::SizeAllCursor : Qt::ArrowCursor;
                    if (shape == Qt::ArrowCursor) {
                        q->viewport()->setCursor(rotateCursor());
                        event->accept();
                        return;
                    }
                }
                q->viewport()->setCursor(shape);
            }
            event->accept();
            return;
        }
        if (currentTool)
        {
            const QPoint pos = scenePosToPixel(event->scenePos());
            if(event->buttons() != Qt::LeftButton && event->buttons() != Qt::RightButton)
            {
                currentTool->onHover(pos);
                return;
            }
            currentTool->onMouseMove(pos);
        }
    }

    void mouseReleaseEvent(QGraphicsSceneMouseEvent *event)
    {
        if (transforming) {
            transformDragMode = -1;
            event->accept();
            return;
        }
        if (currentTool)
        {
            currentTool->onMouseRelease(scenePosToPixel(event->scenePos()));
            // The history entry must hold the masked result, so don't wait for
            // the update timer.
            applySelectionMask();
            // Masking detaches the image even if it reverted every change (e.g.
            // painting entirely outside the selection).
            if (!preStrokeSnapshot.isNull() && document.activeImage() == preStrokeSnapshot)
                document.activeImage() = preStrokeSnapshot;
            // Guard against tools that emit painted() without actually modifying
            // pixels (e.g. PointerTool selection/resize/move operations).
            // QImage::cacheKey() is O(1): it changes only when the image data is
            // detached, which happens when a QPainter begins on it. Pure signal
            // emissions without an open QPainter leave the key unchanged.
            const bool pixelsActuallyChanged = q->historyList.isEmpty() ||
                !PaintWidget::statesEqual(q->currentState(), q->historyList.at(q->historyIndex));
            if(imageChanged && pixelsActuallyChanged)
            {
                q->onContentChanged();
                q->contentChanged();
            }
        }
    }

    void keyPressEvent(QKeyEvent * keyEvent)
    {
        if (transforming) {
            if (keyEvent->key() == Qt::Key_Return
                    || keyEvent->key() == Qt::Key_Enter)
                q->confirmFreeTransform();
            else if (keyEvent->key() == Qt::Key_Escape)
                q->cancelFreeTransform();
            keyEvent->accept();
            return;
        }
        if (currentTool)
            currentTool->onKeyPressed(keyEvent);
    }

    void keyReleaseEvent(QKeyEvent * keyEvent)
    {
        if (currentTool)
            currentTool->onKeyReleased(keyEvent);
    }

    void showGrid(int width)
    {
        if(showGridEnabled)
        {
            for (int i=0; i<lines.length(); i++)
            {
                q->scene()->removeItem(lines[i]);
            }
            lines.clear();
            showGridEnabled = false;
        }
        else if(width > 0)
        {
            gridWidth = width;
            // Costmetic pen ensures the line width stays consistent regardless of zoom level and device pixel ratio
            QPen pen(Qt::gray);
            pen.setCosmetic(true);
            for (int x=0; x<=document.activeImage().width(); x+=width)
            {
                xline = q->scene()->addLine(x,0,x,document.activeImage().height(), pen);
                lines.append(xline);
            }

            for (int y=0; y<=document.activeImage().height(); y+=width)
            {
                yline = q->scene()->addLine(0,y,document.activeImage().width(),y, pen);
                lines.append(yline);
            }
            showGridEnabled = true;
        }
    }

    QString imagePath;
    QByteArray exifBlob;    // raw EXIF profile bytes preserved for save
    QString exifString;     // parsed EXIF key=value pairs for display
    QLabel *imageLabel;
    // Layer stack; tools paint on the active layer's image.
    Document document{QImage()};
    Tool *currentTool;
    QMetaObject::Connection lastConnection;
    QMetaObject::Connection lastOverlayConnection;
    QMetaObject::Connection cursorConnection;
    QMetaObject::Connection selectionConnection;
    ImageCanvasItem *canvas;
    float scale;
    bool imageChanged;
    QPolygon selection;
    bool isSelectionVisible;
    bool hotspotVisible;
    bool showGridEnabled = false;
    int gridWidth = 1;
    QGraphicsLineItem *xline;
    QGraphicsLineItem *yline;
    QVector<QGraphicsLineItem*> lines;
    QTimer *updateTimer;
    bool pendingCanvasUpdate = false;
    bool pendingOverlayUpdate = false;
    bool pendingSelectionMask = false;
    // Union of dirty rects painted since the mask last ran.
    QRect pendingMaskRect;
    bool pendingMaskFull = true; // a paint reported no dirty rect
    QImage pendingOverlayImage;
    QPainter::CompositionMode pendingOverlayMode = QPainter::CompositionMode_SourceOver;
    QRect pendingDirtyRect;
    // Snapshot taken at the start of each stroke when a selection is active.
    // Used to confine tool changes to the selected region.
    QImage preStrokeSnapshot;

    // Middle-mouse-button pan state
    bool isPanning = false;
    QPoint panLastPos;

    PaintWidget *q;
};

PaintWidget::PaintWidget(const QString &imagePath, QWidget *parent)
    : QGraphicsView(parent)
    , d(new PaintWidgetPrivate(this))
    , progressIndicator(nullptr)
{
    // QFileInfo::suffix() copes with dots in directory names and in the
    // base name ("/a.b/photo.v2.CR2"); split(".")[1] did not, and read
    // out of range for a path with no dot at all.
    const QString fileNameNoExt = QFileInfo(imagePath).suffix();

     QString rawExtensions[] = {
         "ARW",
         "BAY",
         "CR2",
         "DCS",
         "MOS",
         "NEF",
         "RAW"
    };
    bool exists = std::find(std::begin(rawExtensions), std::end(rawExtensions), fileNameNoExt.toUpper()) != std::end(rawExtensions);

    // Bake EXIF orientation into the pixels; the preserved EXIF blob is
    // patched below so saving does not rotate the image a second time.
    bool loadedViaReader = false;
    if(exists)
    {
        QImageReader reader(imagePath);
        reader.setAutoTransform(true);
        // Keep the reader's native size: subtracting 1 from each dimension
        // shrank every RAW image by a row and a column for no documented
        // reason. setScaledSize() itself is kept (same decode path as
        // before), but only with a valid size -- an invalid size (-1x-1)
        // previously became -2x-2.
        const QSize size = reader.size();
        if (size.isValid())
            reader.setScaledSize(size);
        QImage raw = reader.read();
        loadedViaReader = !raw.isNull();
        d->initialize(raw);
    }
    else
    {
        QImageReader reader(imagePath);
        reader.setAutoTransform(true);
        QImage image = reader.read();
        loadedViaReader = !image.isNull();
        if (image.isNull())
            image = QImage(imagePath);
        d->initialize(image);
    }
    d->imagePath = imagePath;

    // Read and store EXIF data from the original file so it can be preserved on save.
    try {
        // ping() reads the header/profiles only; constructing from the
        // path decoded every pixel again just to fetch EXIF.
        Magick::Image gmImage;
        gmImage.ping(imagePath.toStdString());
        Magick::Blob exifProfile = gmImage.profile("EXIF");
        if (exifProfile.length() > 0) {
            d->exifBlob = QByteArray(static_cast<const char *>(exifProfile.data()),
                                     static_cast<int>(exifProfile.length()));
            // Only when autoTransform actually ran: if loading fell back to
            // an untransformed image, the original tag must stay as-is.
            if (loadedViaReader)
                resetExifOrientation(d->exifBlob);
        }
        std::string exifAttr = gmImage.attribute("EXIF:*");
        if (!exifAttr.empty()) {
            d->exifString = QString::fromStdString(exifAttr);
        }
    } catch (Magick::Exception &) {
        // File format may not support EXIF — silently ignore
    }

    this->init();
}

PaintWidget::PaintWidget(const QString &imagePath, const QImage &image, const QByteArray &exif, QWidget *parent)
    : QGraphicsView(parent)
    , d(new PaintWidgetPrivate(this))
    , progressIndicator(nullptr)
{
    d->initialize(image);
    d->imagePath = imagePath;
    d->exifBlob = exif;

    if (!exif.isEmpty()) {
        try {
            // GraphicsMagick may not read the source format, so list the tags from a placeholder.
            Magick::Image probe(Magick::Geometry(1, 1), Magick::Color("white"));
            probe.profile("EXIF", Magick::Blob(exif.constData(), static_cast<size_t>(exif.size())));
            d->exifString = QString::fromStdString(probe.attribute("EXIF:*"));
        } catch (Magick::Exception &) {
            // Unparseable EXIF is still preserved on save
        }
    }

    this->init();
}

PaintWidget::PaintWidget(const QSize &imageSize, const QColor &bgcolor, QWidget *parent)
    : QGraphicsView(parent)
    , d(new PaintWidgetPrivate(this))
    , progressIndicator(nullptr)
{
    QImage image(imageSize, bgcolor.alpha() < 255 ? QImage::Format_ARGB32_Premultiplied : QImage::Format_RGB32);
    image.fill(bgcolor);

    d->initialize(image);
    this->init();
}

void PaintWidget::init()
{
    historyIndex = 0;
    historyList.clear();
    historyList.append(currentState());
    viewport()->setMouseTracking(true);

    // Create ruler widgets and corner square
    m_rulerCorner = new QWidget(this);
    m_rulerCorner->setStyleSheet("background-color: rgb(210,210,210);");

    m_hRuler = new RulerWidget(RulerWidget::Orientation::Horizontal, this);
    m_vRuler = new RulerWidget(RulerWidget::Orientation::Vertical, this);

    // Sync unit changes between the two rulers
    connect(m_hRuler, &RulerWidget::unitChanged, m_vRuler, &RulerWidget::setUnit);
    connect(m_vRuler, &RulerWidget::unitChanged, m_hRuler, &RulerWidget::setUnit);

    // Update DPI from image metadata (dotsPerMeterX/Y → DPI)
    float dpiX = d->document.activeImage().dotsPerMeterX() * 0.0254f;
    float dpiY = d->document.activeImage().dotsPerMeterY() * 0.0254f;
    if (dpiX > 0.0f) m_hRuler->setDpi(dpiX);
    if (dpiY > 0.0f) m_vRuler->setDpi(dpiY);

    setViewportMargins(RulerWidget::THICKNESS, RulerWidget::THICKNESS, 0, 0);
    updateRulers();
}

PaintWidget::~PaintWidget()
{
    if (d->currentTool) {
        // Tools are singletons; their paint device points into this
        // widget's document. Clear it before the document dies so a
        // later tool action (e.g. after closing the last image and
        // opening a new blank one) cannot paint into freed memory.
        if (d->currentTool->paintDevice() == &d->document.activeImage())
            d->currentTool->setPaintDevice(nullptr);
        d->disconnectLastTool();
    }
    delete d;
}

void PaintWidget::drawForeground(QPainter *painter, const QRectF &rect)
{
    // Lightweight method to draw a border around the image to visually separate it from the workspace
    Q_UNUSED(rect)
    QGraphicsView::drawForeground(painter, rect);
    painter->save();
    painter->resetTransform();
    QRect borderRect = mapFromScene(sceneRect()).boundingRect().adjusted(-1, -1, 0, 0);
    painter->setPen(QPen(QColor(80, 80, 80, 160), 1));
    painter->setBrush(Qt::NoBrush);
    painter->drawRect(borderRect);
    painter->restore();
}

void PaintWidget::setPaintTool(Tool *tool)
{
    if (d->currentTool)
    {
        // If we have a pending change we apply it before changing tools
        d->currentTool->onDeactivated();
        d->disconnectLastTool();
    }

    d->currentTool = tool;

    if (d->currentTool)
    {
        // Tools are singletons shared across all tabs. Disconnect these widget-facing signals
        // from whichever widget they were previously connected to before wiring up this one.
        disconnect(d->currentTool, &Tool::painted,          nullptr, nullptr);
        disconnect(d->currentTool, &Tool::overlaid,         nullptr, nullptr);
        disconnect(d->currentTool, &Tool::cursorChanged,    nullptr, nullptr);
        disconnect(d->currentTool, &Tool::selectionChanged, nullptr, nullptr);

        d->lastConnection = connect(d->currentTool, &Tool::painted, [this] (QPaintDevice *paintDevice, QRect dirtyRect) {
            if (&d->document.activeImage() == paintDevice)
            {
                // Mark that selection masking is needed.  The actual image
                // modification happens in flushPendingUpdate() (timer callback)
                // so that no tool QPainter is still open on d->document.activeImage() when we
                // do the assignment — modifying an image under an active
                // QPainter is undefined behaviour and causes crashes.
                if (!d->selection.isEmpty() && !d->preStrokeSnapshot.isNull()) {
                    if (!d->pendingSelectionMask) {
                        d->pendingMaskRect = QRect();
                        d->pendingMaskFull = false;
                    }
                    d->pendingSelectionMask = true;
                    if (dirtyRect.isNull())
                        d->pendingMaskFull = true;
                    else if (!d->pendingMaskFull)
                        d->pendingMaskRect = d->pendingMaskRect.isNull()
                                ? dirtyRect
                                : d->pendingMaskRect.united(dirtyRect);
                }
                d->scheduleCanvasUpdate(dirtyRect);
                d->imageChanged = true;
            }
        });
        d->lastOverlayConnection = connect(d->currentTool, &Tool::overlaid, [this] (QPaintDevice *paintDevice, const QImage &overlayImage, QPainter::CompositionMode mode, QRect dirtyRect) {
            if (&d->document.activeImage() == paintDevice)
            {
                d->scheduleOverlayUpdate(overlayImage, mode, dirtyRect);
            }
        });

        d->cursorConnection = connect(d->currentTool, &Tool::cursorChanged, this, &PaintWidget::onCursorChanged);
        d->selectionConnection = connect(d->currentTool, &Tool::selectionChanged, this, &PaintWidget::onSelectionChanged);

        d->currentTool->setScale(d->scale);
        d->currentTool->setPaintDevice(&d->document.activeImage());
        d->updateImageCanvas();
    }
}

void PaintWidget::setImage(const QImage &image)
{
    if (image.isNull() || activeLayerLocked())
        return;
    const bool selectionCleared = d->setImage(image);
    updateRulers();
    onContentChanged(); // also bumps the image generation
    if (selectionCleared)
        emit selectionChanged(false);
    emit layersChanged();
    this->contentChanged();
}

void PaintWidget::setImageOriginal(const QImage &image)
{
    if (image.isNull())
        return;
    // Replace the image without creating any undo steps
    const bool selectionCleared = d->setImage(image);
    ++m_imageGeneration;
    updateRulers();
    if (selectionCleared)
        emit selectionChanged(false);
    emit layersChanged();
}

quint64 PaintWidget::imageGeneration() const
{
    return m_imageGeneration;
}

bool PaintWidget::isRectSelection(const QPolygon &selection)
{
    if (selection.size() < 4)
        return false;
    const QRect bounds = selection.boundingRect();
    if (bounds.isEmpty())
        return false;
    // Every point on the bounding-rect perimeter and all four corners
    // present: a rectangle, whatever order the corners were recorded in
    // (rotation changes the starting corner). A triangle/diamond lasso or
    // an ellipse fails this even when it has four points.
    bool corners[4] = {false, false, false, false};
    for (const QPoint &pt : selection) {
        const bool onPerimeter = pt.x() == bounds.left() || pt.x() == bounds.right()
                              || pt.y() == bounds.top() || pt.y() == bounds.bottom();
        if (!onPerimeter || !bounds.contains(pt))
            return false;
        if (pt == bounds.topLeft())     corners[0] = true;
        if (pt == bounds.topRight())    corners[1] = true;
        if (pt == bounds.bottomRight()) corners[2] = true;
        if (pt == bounds.bottomLeft())  corners[3] = true;
    }
    return corners[0] && corners[1] && corners[2] && corners[3];
}

QPainterPath PaintWidget::selectionClipPath(const QPolygon &selection)
{
    QPainterPath path;
    if (selection.isEmpty())
        return path;
    if (isRectSelection(selection)) {
        // boundingRect() width is right-left+1, so this rect spans
        // [left, left+width) and includes the right/bottom pixel.
        path.addRect(QRectF(selection.boundingRect()));
        return path;
    }
    // Non-rectangle: vertices are pixel coordinates, expand each 0.5px
    // away from the centroid so boundary pixels on the right/bottom are
    // not clipped in half. Ignore a duplicated closing point.
    int count = selection.size();
    if (count > 1 && selection.first() == selection.last())
        --count;
    QPointF centroid(0, 0);
    for (int i = 0; i < count; ++i)
        centroid += QPointF(selection.at(i));
    centroid /= count;
    QPolygonF expanded;
    expanded.reserve(count);
    for (int i = 0; i < count; ++i) {
        const QPointF pt(selection.at(i));
        QPointF offset = pt - centroid;
        const double length = qSqrt(offset.x() * offset.x() + offset.y() * offset.y());
        if (length > 0)
            offset *= 0.5 / length;
        expanded << (pt + offset);
    }
    path.addPolygon(expanded);
    path.closeSubpath();
    return path;
}

QImage PaintWidget::image() const
{
    return d->document.activeImage();
}

QImage PaintWidget::compositeImage() const
{
    return d->document.composite();
}

void PaintWidget::resizeDocument(const QSize &newSize)
{
    if (newSize.isEmpty() || newSize == d->document.canvasSize())
        return;
    const QSize oldSize = d->document.canvasSize();
    for (Layer &layer : d->document.layers) {
        layer.image = layer.image.scaled(newSize, Qt::IgnoreAspectRatio,
                                         Qt::SmoothTransformation);
        if (layer.isText && oldSize.width() > 0 && oldSize.height() > 0) {
            const qreal sx = qreal(newSize.width()) / oldSize.width();
            const qreal sy = qreal(newSize.height()) / oldSize.height();
            layer.textRect = QRectF(layer.textRect.x() * sx,
                                    layer.textRect.y() * sy,
                                    layer.textRect.width() * sx,
                                    layer.textRect.height() * sy);
            if (layer.font.pixelSize() > 0)
                layer.font.setPixelSize(qMax(1, qRound(
                        layer.font.pixelSize() * sy)));
            renderTextLayer(layer, newSize);
        }
    }
    setSceneRect(QRect(QPoint(0, 0), newSize));
    if (!d->selection.isEmpty()) {
        d->selection.clear();
        emit selectionChanged(false);
    }
    if (d->showGridEnabled) {
        const int width = d->gridWidth;
        d->showGrid(width);
        d->showGrid(width);
    }
    if (d->currentTool)
        d->currentTool->setPaintDevice(&d->document.activeImage());
    d->updateImageCanvas();
    updateRulers();
    pushHistory();
    emit layersChanged();
    this->contentChanged();
}

// ---------------------------------------------------------------------------
// Layers. Every mutating operation is one undo step and refuses to run
// while the canvas is disabled (an async filter/fill owns the pixels).
// ---------------------------------------------------------------------------

void PaintWidget::commitLayerChange()
{
    d->preStrokeSnapshot = QImage();
    if (d->currentTool)
        d->currentTool->setPaintDevice(&d->document.activeImage());
    d->updateImageCanvas();
    pushHistory();
    emit layersChanged();
    this->contentChanged();
}

int PaintWidget::layerCount() const
{
    return d->document.layerCount();
}

int PaintWidget::activeLayerIndex() const
{
    return d->document.activeIndex();
}

QString PaintWidget::layerName(int index) const
{
    return (index >= 0 && index < layerCount())
            ? d->document.layers.at(index).name : QString();
}

bool PaintWidget::layerVisible(int index) const
{
    return (index >= 0 && index < layerCount())
            && d->document.layers.at(index).visible;
}

qreal PaintWidget::layerOpacity(int index) const
{
    return (index >= 0 && index < layerCount())
            ? d->document.layers.at(index).opacity : 1.0;
}

QImage PaintWidget::layerThumbnail(int index, const QSize &size) const
{
    if (index < 0 || index >= layerCount() || size.isEmpty())
        return QImage();
    return d->document.layers.at(index).image.scaled(
                size, Qt::KeepAspectRatio, Qt::SmoothTransformation);
}

qint64 PaintWidget::layerImageCacheKey(int index) const
{
    return (index >= 0 && index < layerCount())
            ? d->document.layers.at(index).image.cacheKey() : 0;
}

bool PaintWidget::layerLocked(int index) const
{
    return (index >= 0 && index < layerCount())
            && d->document.layers.at(index).locked;
}

bool PaintWidget::activeLayerLocked() const
{
    return layerLocked(activeLayerIndex());
}

void PaintWidget::setLayerLocked(int index, bool locked)
{
    if (!isEnabled() || d->transforming || index < 0
            || index >= layerCount()
            || d->document.layers.at(index).locked == locked)
        return;
    d->document.layers[index].locked = locked;
    commitLayerChange();
}

QImage PaintWidget::samplingImage() const
{
    return m_sampleAllLayers ? compositeImage() : image();
}

void PaintWidget::setActiveLayer(int index)
{
    if (!isEnabled() || d->transforming || index < 0 || index >= layerCount()
            || index == activeLayerIndex())
        return;
    d->document.setActiveIndex(index);
    d->preStrokeSnapshot = QImage();
    if (d->currentTool)
        d->currentTool->setPaintDevice(&d->document.activeImage());
    // Switching layers is not an undo step by itself, but the history
    // entry must track it so undo returns to the layer you were on.
    if (!historyList.isEmpty() && historyIndex >= 0
            && historyIndex < historyList.size())
        historyList[historyIndex].activeIndex = index;
    ++m_imageGeneration;
    emit layersChanged();
}

void PaintWidget::addLayer()
{
    if (!isEnabled() || d->transforming)
        return;
    Layer layer;
    layer.name = tr("Layer %1").arg(layerCount() + 1);
    layer.image = QImage(d->document.canvasSize(),
                         QImage::Format_ARGB32_Premultiplied);
    layer.image.fill(Qt::transparent);
    const int insertAt = activeLayerIndex() + 1;
    d->document.layers.insert(insertAt, layer);
    d->document.setActiveIndex(insertAt);
    commitLayerChange();
}

void PaintWidget::duplicateLayer()
{
    if (!isEnabled() || d->transforming)
        return;
    Layer copy = d->document.activeLayer();
    copy.locked = false; // a duplicate starts editable
    copy.name = tr("%1 copy").arg(copy.name);
    if (!d->selection.isEmpty()) {
        // Ctrl+Shift+J with a selection copies just the selected pixels
        // of the active layer to the new layer (Photoshop behaviour).
        QImage masked(d->document.canvasSize(),
                      QImage::Format_ARGB32_Premultiplied);
        masked.fill(Qt::transparent);
        QPainter painter(&masked);
        painter.setClipPath(selectionClipPath(d->selection));
        painter.drawImage(0, 0, copy.image);
        painter.end();
        copy.image = masked;
        copy.isText = false; // masked pixels are no longer editable text
        copy.name = tr("Layer %1").arg(layerCount() + 1);
    } else if (copy.isText) {
        // Offset the copy so it does not hide exactly under the original.
        copy.textRect.translate(10, 10);
        renderTextLayer(copy, d->document.canvasSize());
    }
    const int insertAt = activeLayerIndex() + 1;
    d->document.layers.insert(insertAt, copy);
    d->document.setActiveIndex(insertAt);
    commitLayerChange();
}

void PaintWidget::deleteLayer()
{
    if (!isEnabled() || d->transforming || layerCount() <= 1
            || activeLayerLocked())
        return;
    const int index = activeLayerIndex();
    d->document.layers.removeAt(index);
    d->document.setActiveIndex(qMin(index, layerCount() - 1));
    commitLayerChange();
}

void PaintWidget::moveLayerUp()
{
    const int index = activeLayerIndex();
    if (!isEnabled() || d->transforming || index >= layerCount() - 1)
        return;
    d->document.layers.swapItemsAt(index, index + 1);
    d->document.setActiveIndex(index + 1);
    commitLayerChange();
}

void PaintWidget::moveLayerDown()
{
    const int index = activeLayerIndex();
    if (!isEnabled() || d->transforming || index <= 0)
        return;
    d->document.layers.swapItemsAt(index, index - 1);
    d->document.setActiveIndex(index - 1);
    commitLayerChange();
}

void PaintWidget::reorderLayers(const QList<int> &orderBottomToTop)
{
    const int count = layerCount();
    if (!isEnabled() || d->transforming
            || orderBottomToTop.size() != count)
        return;
    QList<int> sorted = orderBottomToTop;
    std::sort(sorted.begin(), sorted.end());
    for (int i = 0; i < count; ++i)
        if (sorted.at(i) != i)
            return; // not a permutation: refuse rather than lose a layer
    bool unchanged = true;
    for (int i = 0; i < count; ++i)
        unchanged = unchanged && (orderBottomToTop.at(i) == i);
    if (unchanged)
        return;
    const int oldActive = activeLayerIndex();
    QVector<Layer> reordered;
    for (int index : orderBottomToTop)
        reordered.append(d->document.layers.at(index));
    d->document.layers = reordered;
    d->document.setActiveIndex(orderBottomToTop.indexOf(oldActive));
    commitLayerChange();
}

void PaintWidget::setLayerVisible(int index, bool visible)
{
    if (!isEnabled() || d->transforming || index < 0 || index >= layerCount()
            || d->document.layers.at(index).visible == visible)
        return;
    d->document.layers[index].visible = visible;
    commitLayerChange();
}

void PaintWidget::previewLayerOpacity(int index, qreal opacity)
{
    if (index < 0 || index >= layerCount() || layerLocked(index))
        return;
    d->document.layers[index].opacity = qBound(0.0, opacity, 1.0);
    d->updateImageCanvas();
}

void PaintWidget::commitLayerOpacity()
{
    if (!historyList.isEmpty() && historyIndex >= 0
            && historyIndex < historyList.size()
            && statesEqual(currentState(), historyList.at(historyIndex)))
        return;
    commitLayerChange();
}

void PaintWidget::renameLayer(int index, const QString &name)
{
    if (!isEnabled() || d->transforming || index < 0 || index >= layerCount()
            || name.trimmed().isEmpty()
            || d->document.layers.at(index).name == name)
        return;
    d->document.layers[index].name = name;
    commitLayerChange();
}


QPainter::CompositionMode PaintWidget::layerBlendMode(int index) const
{
    return (index >= 0 && index < layerCount())
            ? d->document.layers.at(index).blendMode
            : QPainter::CompositionMode_SourceOver;
}

void PaintWidget::setLayerBlendMode(int index,
                                    QPainter::CompositionMode mode)
{
    if (!isEnabled() || d->transforming || index < 0
            || index >= layerCount() || layerLocked(index)
            || d->document.layers.at(index).blendMode == mode)
        return;
    d->document.layers[index].blendMode = mode;
    commitLayerChange();
}

void PaintWidget::mergeLayerDown()
{
    const int index = activeLayerIndex();
    if (!isEnabled() || d->transforming || index <= 0
            || layerLocked(index) || layerLocked(index - 1))
        return;
    const Layer upper = d->document.layers.at(index);
    Layer &lower = d->document.layers[index - 1];
    QImage merged = lower.image.convertToFormat(
                QImage::Format_ARGB32_Premultiplied);
    if (upper.visible && upper.opacity > 0.0) {
        QPainter painter(&merged);
        painter.setOpacity(upper.opacity);
        painter.setCompositionMode(upper.blendMode);
        painter.drawImage(0, 0, upper.image);
        painter.end();
    }
    lower.image = merged;
    lower.isText = false; // merged pixels are no longer editable text
    lower.visible = true;
    lower.opacity = 1.0;
    lower.blendMode = QPainter::CompositionMode_SourceOver;
    d->document.layers.removeAt(index);
    d->document.setActiveIndex(index - 1);
    commitLayerChange();
}

bool PaintWidget::hasHiddenLayers() const
{
    for (const Layer &layer : d->document.layers)
        if (!layer.visible)
            return true;
    return false;
}

void PaintWidget::flattenVisibleLayers()
{
    if (!isEnabled() || d->transforming || layerCount() <= 1)
        return;
    for (const Layer &layer : d->document.layers)
        if (layer.locked)
            return; // flatten would destroy a locked layer
    Layer flat;
    flat.name = tr("Background");
    flat.image = d->document.composite().convertToFormat(
                QImage::Format_ARGB32_Premultiplied);
    d->document.layers = QVector<Layer>{flat};
    d->document.setActiveIndex(0);
    commitLayerChange();
}

void PaintWidget::pasteImageAsLayer(const QImage &image)
{
    if (!isEnabled() || d->transforming || image.isNull())
        return;
    const QSize canvas = d->document.canvasSize();
    QImage content = image.convertToFormat(
                QImage::Format_ARGB32_Premultiplied);
    if (content.width() > canvas.width()
            || content.height() > canvas.height())
        content = content.scaled(canvas, Qt::KeepAspectRatio,
                                 Qt::SmoothTransformation);
    Layer layer;
    layer.name = tr("Pasted Layer");
    layer.image = QImage(canvas, QImage::Format_ARGB32_Premultiplied);
    layer.image.fill(Qt::transparent);
    QPainter painter(&layer.image);
    painter.drawImage((canvas.width() - content.width()) / 2,
                      (canvas.height() - content.height()) / 2, content);
    painter.end();
    const int insertAt = activeLayerIndex() + 1;
    d->document.layers.insert(insertAt, layer);
    d->document.setActiveIndex(insertAt);
    commitLayerChange();
}


namespace {
int alignmentFromPosition(const QString &position)
{
    if (position == QStringLiteral("center"))
        return Qt::AlignHCenter;
    if (position == QStringLiteral("right"))
        return Qt::AlignRight;
    return Qt::AlignLeft;
}
QString positionFromAlignment(int alignment)
{
    if (alignment == Qt::AlignHCenter)
        return QStringLiteral("center");
    if (alignment == Qt::AlignRight)
        return QStringLiteral("right");
    return QStringLiteral("left");
}
QString textLayerName(const QString &text)
{
    QString first = text.section(QLatin1Char('\n'), 0, 0).trimmed();
    if (first.size() > 24)
        first = first.left(24) + QStringLiteral("…");
    return first.isEmpty() ? QStringLiteral("Text") : first;
}
} // namespace

bool PaintWidget::layerIsText(int index) const
{
    return index >= 0 && index < layerCount()
            && d->document.layers.at(index).isText;
}

void PaintWidget::addTextLayer(const QString &text, const QFont &font,
                               const QColor &color, bool antialias,
                               const QString &position)
{
    if (!isEnabled() || d->transforming || text.trimmed().isEmpty())
        return;
    const QSize canvas = d->document.canvasSize();
    Layer layer;
    layer.isText = true;
    layer.text = text;
    layer.font = font;
    if (layer.font.pixelSize() <= 0)
        layer.font.setPixelSize(24);
    layer.color = color;
    layer.textAntialias = antialias;
    layer.textAlignment = alignmentFromPosition(position);
    const QSizeF size = measureText(text, layer.font);
    QRectF rect(QPointF(0, 0), size);
    if (position == QStringLiteral("center"))
        rect.moveCenter(QPointF(canvas.width() / 2.0, canvas.height() / 2.0));
    else if (position == QStringLiteral("right"))
        rect.moveCenter(QPointF(canvas.width() - size.width() / 2.0,
                                canvas.height() / 2.0));
    else
        rect.moveTo(QPointF(0, canvas.height() / 2.0 - size.height() / 2.0));
    layer.textRect = rect;
    layer.name = textLayerName(text);
    renderTextLayer(layer, canvas);
    const int insertAt = activeLayerIndex() + 1;
    d->document.layers.insert(insertAt, layer);
    d->document.setActiveIndex(insertAt);
    commitLayerChange();
}

bool PaintWidget::textLayerParams(int index, QString *text, QFont *font,
                                  QColor *color, bool *antialias,
                                  QString *position) const
{
    if (!layerIsText(index))
        return false;
    const Layer &layer = d->document.layers.at(index);
    if (text) *text = layer.text;
    if (font) *font = layer.font;
    if (color) *color = layer.color;
    if (antialias) *antialias = layer.textAntialias;
    if (position) *position = positionFromAlignment(layer.textAlignment);
    return true;
}

void PaintWidget::updateTextLayer(int index, const QString &text,
                                  const QFont &font, const QColor &color,
                                  bool antialias, const QString &position)
{
    if (!isEnabled() || d->transforming || !layerIsText(index)
            || text.trimmed().isEmpty() || layerLocked(index))
        return;
    Layer &layer = d->document.layers[index];
    const QPointF centre = layer.textRect.center();
    layer.text = text;
    layer.font = font;
    if (layer.font.pixelSize() <= 0)
        layer.font.setPixelSize(24);
    layer.color = color;
    layer.textAntialias = antialias;
    layer.textAlignment = alignmentFromPosition(position);
    // Keep centre and rotation; box resizes to the edited text so a
    // longer line is not clipped by the old box.
    QRectF rect(QPointF(0, 0), measureText(text, layer.font));
    rect.moveCenter(centre);
    layer.textRect = rect;
    layer.name = textLayerName(text);
    renderTextLayer(layer, d->document.canvasSize());
    d->document.setActiveIndex(index);
    commitLayerChange();
}

void PaintWidget::mouseDoubleClickEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton && !d->transforming) {
        const QPointF pos = mapToScene(event->pos());
        // Topmost visible text layer whose (rotated) box holds the point.
        for (int i = layerCount() - 1; i >= 0; --i) {
            const Layer &layer = d->document.layers.at(i);
            if (!layer.isText || !layer.visible)
                continue;
            QTransform t;
            t.translate(layer.textRect.center().x(),
                        layer.textRect.center().y());
            t.rotate(layer.textRotation);
            const QPointF local = t.inverted().map(pos);
            if (qAbs(local.x()) <= layer.textRect.width() / 2.0
                    && qAbs(local.y()) <= layer.textRect.height() / 2.0) {
                setActiveLayer(i);
                emit textLayerDoubleClicked(i);
                event->accept();
                return;
            }
        }
    }
    QGraphicsView::mouseDoubleClickEvent(event);
}

bool PaintWidget::isTransforming() const
{
    return d->transforming;
}

bool PaintWidget::startFreeTransform()
{
    if (activeLayerLocked())
        return false;
    if (!isEnabled() || d->transforming)
        return d->transforming;
    if (!d->beginTransform())
        return false;
    // Numeric entry for precise placement; dragging updates the fields.
    auto *dialog = new QDialog(this);
    dialog->setWindowTitle(tr("Free Transform"));
    dialog->setModal(false);
    auto *form = new QFormLayout(dialog);
    auto makeSpin = [dialog](double min, double max, const QString &suffix) {
        auto *spin = new QDoubleSpinBox(dialog);
        spin->setRange(min, max);
        spin->setDecimals(1);
        spin->setSuffix(suffix);
        return spin;
    };
    d->transformXSpin = makeSpin(-100000, 100000, QStringLiteral(" px"));
    d->transformYSpin = makeSpin(-100000, 100000, QStringLiteral(" px"));
    d->transformWSpin = makeSpin(1, 100000, QStringLiteral(" px"));
    d->transformHSpin = makeSpin(1, 100000, QStringLiteral(" px"));
    d->transformAngleSpin = makeSpin(-360, 360, QStringLiteral(" °"));
    form->addRow(tr("X:"), d->transformXSpin);
    form->addRow(tr("Y:"), d->transformYSpin);
    form->addRow(tr("Width:"), d->transformWSpin);
    form->addRow(tr("Height:"), d->transformHSpin);
    form->addRow(tr("Angle:"), d->transformAngleSpin);
    auto *buttons = new QDialogButtonBox(
                QDialogButtonBox::Ok | QDialogButtonBox::Cancel, dialog);
    form->addRow(buttons);
    connect(buttons, &QDialogButtonBox::accepted,
            this, &PaintWidget::confirmFreeTransform);
    connect(buttons, &QDialogButtonBox::rejected,
            this, &PaintWidget::cancelFreeTransform);
    for (QDoubleSpinBox *spin : {d->transformXSpin, d->transformYSpin,
                                 d->transformWSpin, d->transformHSpin,
                                 d->transformAngleSpin})
        connect(spin, &QDoubleSpinBox::valueChanged, this,
                [this](double) { d->applyTransformDialogValues(); });
    d->transformDialog = dialog;
    d->syncTransformDialog();
    dialog->show();
    setFocus();
    emit layersChanged(); // panel disables itself while transforming
    return true;
}

void PaintWidget::confirmFreeTransform()
{
    if (!d->transforming)
        return;
    d->endTransform(true);
    commitLayerChange();
}

void PaintWidget::cancelFreeTransform()
{
    if (!d->transforming)
        return;
    d->endTransform(false);
    d->updateImageCanvas();
    emit layersChanged();
}

Document PaintWidget::document() const
{
    return d->document;
}

void PaintWidget::setDocument(const Document &document)
{
    if (document.layers.isEmpty())
        return;
    d->resetPendingUpdates();
    d->document = document;
    d->canvas->m_document = &d->document;
    d->selection.clear();
    setSceneRect(QRect(QPoint(0, 0), document.canvasSize()));
    if (d->currentTool)
        d->currentTool->setPaintDevice(&d->document.activeImage());
    d->updateImageCanvas();
    updateRulers();
    emit layersChanged();
}

void PaintWidget::onCursorChanged(QCursor cursor)
{
    viewport()->setCursor(cursor);
}

void PaintWidget::mousePressEvent(QMouseEvent *event)
{
    if (event->button() == Qt::MiddleButton) {
        d->isPanning = true;
        d->panLastPos = event->pos();
        viewport()->setCursor(Qt::ClosedHandCursor);
        event->accept();
        return;
    }
    QGraphicsView::mousePressEvent(event);
}

void PaintWidget::mouseReleaseEvent(QMouseEvent *event)
{
    if (event->button() == Qt::MiddleButton && d->isPanning) {
        d->isPanning = false;
        if (d->currentTool)
            viewport()->setCursor(d->currentTool->getCursor());
        else
            viewport()->unsetCursor();
        event->accept();
        return;
    }
    QGraphicsView::mouseReleaseEvent(event);
}

void PaintWidget::mouseMoveEvent(QMouseEvent *event)
{
    if (d->isPanning) {
        const QPoint delta = event->pos() - d->panLastPos;
        d->panLastPos = event->pos();
        horizontalScrollBar()->setValue(horizontalScrollBar()->value() - delta.x());
        verticalScrollBar()->setValue(verticalScrollBar()->value() - delta.y());
        // Keep the ruler indicators tracking during a middle-button pan;
        // the early return below otherwise froze them until release.
        if (m_hRuler && m_hRuler->isVisible())
            m_hRuler->setMousePos(event->pos().x());
        if (m_vRuler && m_vRuler->isVisible())
            m_vRuler->setMousePos(event->pos().y());
        event->accept();
        return;
    }
    QGraphicsView::mouseMoveEvent(event);
    if (d->currentTool) {
        if (sceneRect().contains(mapToScene(event->pos())))
            viewport()->setCursor(d->currentTool->getCursor());
        else
            viewport()->unsetCursor();
    }
    if (m_hRuler && m_hRuler->isVisible())
        m_hRuler->setMousePos(event->pos().x());
    if (m_vRuler && m_vRuler->isVisible())
        m_vRuler->setMousePos(event->pos().y());
}

void PaintWidget::leaveEvent(QEvent *event)
{
    QGraphicsView::leaveEvent(event);
    viewport()->unsetCursor();
    if (m_hRuler) m_hRuler->clearMousePos();
    if (m_vRuler) m_vRuler->clearMousePos();
}

void PaintWidget::enterEvent(QEnterEvent *event)
{
    QGraphicsView::enterEvent(event);
    if (d->currentTool)
        viewport()->setCursor(d->currentTool->getCursor());
}

void PaintWidget::resizeEvent(QResizeEvent *event)
{
    QGraphicsView::resizeEvent(event);
    updateRulers();
}

void PaintWidget::scrollContentsBy(int dx, int dy)
{
    QGraphicsView::scrollContentsBy(dx, dy);
    updateRulers();
}

void PaintWidget::updateRulers()
{
    if (!m_hRuler || !m_vRuler || !m_rulerCorner)
        return;

    const int t = RulerWidget::THICKNESS;
    // Position corner square, horizontal ruler, and vertical ruler inside
    // the QAbstractScrollArea frame (outside the viewport). The viewport
    // itself starts at frameWidth() + viewport-margin, so the rulers must
    // be offset by frameWidth() too; placing them at (0,0)/(t,0)/(0,t)
    // shifted every tick and the mouse indicator by the frame width
    // relative to the canvas. With this geometry, ruler-local coordinates
    // equal viewport coordinates, which is what setMousePos() is fed.
    // isHidden() (not isVisible()) so this also works before the widget
    // is first shown, when isVisible() is false for every child.
    const int f = frameWidth();
    const int margin = m_hRuler->isHidden() ? 0 : t;
    // Ruler lengths equal the viewport size, computed rather than read
    // from viewport() so they are already correct in the same call that
    // toggles the rulers (before the scroll-area layout has run).
    const int vScrollW = verticalScrollBar()->isHidden() ? 0 : verticalScrollBar()->width();
    const int hScrollH = horizontalScrollBar()->isHidden() ? 0 : horizontalScrollBar()->height();
    m_rulerCorner->setGeometry(f, f, t, t);
    m_hRuler->setGeometry(f + margin, f, qMax(0, width() - 2 * f - margin - vScrollW), t);
    m_vRuler->setGeometry(f, f + margin, t, qMax(0, height() - 2 * f - margin - hScrollH));

    // Compute the scene coordinate visible at screen position 0
    QPointF topLeft = mapToScene(QPoint(0, 0));
    m_hRuler->setOrigin(static_cast<float>(topLeft.x()));
    m_vRuler->setOrigin(static_cast<float>(topLeft.y()));
    m_hRuler->setScale(d->scale);
    m_vRuler->setScale(d->scale);
}

void PaintWidget::showRulers(bool visible)
{
    if (m_hRuler)     m_hRuler->setVisible(visible);
    if (m_vRuler)     m_vRuler->setVisible(visible);
    if (m_rulerCorner) m_rulerCorner->setVisible(visible);
    setViewportMargins(visible ? RulerWidget::THICKNESS : 0,
                       visible ? RulerWidget::THICKNESS : 0, 0, 0);
    updateRulers();
}

bool PaintWidget::isRulersVisible() const
{
    return m_hRuler && m_hRuler->isVisible();
}

void PaintWidget::setRulerUnit(RulerWidget::Unit unit)
{
    if (m_hRuler) m_hRuler->setUnit(unit);
    if (m_vRuler) m_vRuler->setUnit(unit);
}

void PaintWidget::onSelectionChanged(QPolygon poly)
{
    d->selection = poly;
    if(!d->selection.isEmpty())
    {
        setSelectionVisible(true);
    }
}

void PaintWidget::setImagePath(QString path)
{
    d->imagePath = path;
}

QString PaintWidget::imagePath() const
{
    return d->imagePath;
}

QByteArray PaintWidget::exifBlob() const
{
    return d->exifBlob;
}

QString PaintWidget::exifString() const
{
    return d->exifString;
}

void PaintWidget::autoScale()
{
    // Scale paint area to fit the viewport (not geometry(), which also
    // counts the ruler margins, frame and scroll bars, so the image
    // overflowed by that much), never enlarging past 100%.
    if (image().isNull() || viewport()->width() <= 0 || viewport()->height() <= 0)
        return;
    float scaleX = (float)viewport()->width() / (float)image().width();
    float scaleY = (float)viewport()->height() / (float)image().height();
    float scaleFactor = scaleX < scaleY ? scaleX : scaleY;

    // Always apply, even when the fit factor is >= 1: previously a view
    // zoomed to e.g. 200% (or left at 50%) stayed there when Auto Zoom
    // was chosen for an image that fits at 100%.
    d->scale = qMin(scaleFactor, 1.0f);
    resetTransform();
    scale(d->scale, d->scale);

    emit zoomChanged(d->scale);

    if(d->currentTool)
        d->currentTool->setScale(d->scale);

    updateRulers();
}

void PaintWidget::setScale(const QString &rate)
{
    bool ok = false;
    const float percent = (rate.mid(0,rate.lastIndexOf("%"))).toFloat(&ok);
    // An empty/unparseable rate (e.g. a separator entry in the zoom
    // combo) used to produce scale 0, a singular transform. Keep the
    // current zoom instead, and clamp to the same 10%-800% range the
    // zoom combo and wheel use.
    if (!ok || percent <= 0.0f)
        return;
    resetTransform();
    d->scale = qBound(0.1f, percent / 100.0f, 8.0f);
    scale(d->scale, d->scale);

    if(d->currentTool)
        d->currentTool->setScale(d->scale);

    updateRulers();
}

float PaintWidget::getScale()
{
    return d->scale;
}

void PaintWidget::showProgressIndicator(bool visible)
{
    if(visible)
    {
        progressIndicator = new QProgressIndicator;
        progressIndicator->setSize(QSize(d->document.activeImage().width()/4,d->document.activeImage().height()/4));
        progressIndicator->setVisible(true);
        progressIndicator->startAnimation();
        QGraphicsProxyWidget *progressIndicatorProxy = scene()->addWidget(progressIndicator);
        progressIndicatorProxy->setPos(3*d->document.activeImage().width()/8, 3*d->document.activeImage().height()/8);
    }
    else
    {
        if(progressIndicator)
        {
            progressIndicator->stopAnimation();
            progressIndicator->setVisible(false);
        }
    }
}

void PaintWidget::wheelEvent(QWheelEvent *event)
{
    // Horizontal-only wheel / trackpad events have angleDelta().y() == 0
    // and previously still zoomed one step (direction depending on the
    // zoom-direction preference).
    if (event->angleDelta().y() == 0)
        return;
    event->accept();
    const QPointF p0scene = mapToScene(QPoint(event->position().x(), event->position().y()));
    float scaleFactor = 1.1f;
    bool zoomDirection;

    // Zoom in or out depending on user preference
    if(SETTINGS->getZoomDirection()=="0")
    {
        zoomDirection = event->angleDelta().y() > 0;
    }
    else
    {
        zoomDirection = event->angleDelta().y() < 0;
    }

    if(zoomDirection)
    {
       // The 10% floor must not yank an auto-fitted view (which may be
       // below 10% for a very large image) back up to 10% on zoom-out.
       const float floorScale = qMin(0.1f, d->scale);
       d->scale = qMax(d->scale / scaleFactor, floorScale);
    }
    else
    {
       d->scale = d->scale * scaleFactor;
       d->scale = (d->scale > 8) ? 8 : d->scale;
    }

    resetTransform();
    scale(d->scale, d->scale);
    emit zoomChanged(d->scale);

    if(d->currentTool)
        d->currentTool->setScale(d->scale);

    const QPointF p1mouse = mapFromScene(p0scene);
    const QPointF move = p1mouse - event->position();
    horizontalScrollBar()->setValue(move.x() + horizontalScrollBar()->value());
    verticalScrollBar()->setValue(move.y() + verticalScrollBar()->value());
    updateRulers();
}

PaintWidget::DocState PaintWidget::currentState() const
{
    DocState state;
    state.layers = d->document.layers;
    state.activeIndex = d->document.activeIndex();
    return state;
}

bool PaintWidget::statesEqual(const DocState &a, const DocState &b)
{
    if (a.activeIndex != b.activeIndex || a.layers.size() != b.layers.size())
        return false;
    for (int i = 0; i < a.layers.size(); ++i) {
        const Layer &la = a.layers.at(i);
        const Layer &lb = b.layers.at(i);
        // cacheKey() is O(1) and changes exactly when the pixel backing
        // store is detached, which is the same criterion strokes use.
        if (la.image.cacheKey() != lb.image.cacheKey()
                || la.visible != lb.visible
                || la.opacity != lb.opacity
                || la.blendMode != lb.blendMode
                || la.locked != lb.locked
                || la.isText != lb.isText
                || la.text != lb.text
                || la.textRect != lb.textRect
                || la.textRotation != lb.textRotation
                || la.name != lb.name)
            return false;
    }
    return true;
}

void PaintWidget::pushHistory()
{
    ++m_imageGeneration;
    for (int i = historyList.size() - 1; i > historyIndex; i--)
        historyList.removeAt(i);

    historyList.append(currentState());
    historyIndex++;

    const int historyLimit = qMax(1, SETTINGS->getHistoryLimit().toInt());
    // while, not if: lowering the limit in Preferences can leave the
    // history far over the new limit, and one removal per edit would
    // take as many edits to converge.
    while (historyIndex > historyLimit)
    {
        historyList.removeFirst();
        historyIndex--;
    }
    // Memory cap: full-size layers make step count a poor proxy.
    // Estimate unique pixel bytes (COW-shared images counted once via
    // cacheKey) and drop the oldest snapshots past ~1 GiB, always
    // keeping the current state and at least one undo step.
    const qint64 kHistoryByteCap = qint64(1024) * 1024 * 1024;
    auto historyBytes = [this]() {
        QSet<qint64> seen;
        qint64 total = 0;
        for (const DocState &state : historyList)
            for (const Layer &layer : state.layers) {
                const qint64 key = layer.image.cacheKey();
                if (!seen.contains(key)) {
                    seen.insert(key);
                    total += layer.image.sizeInBytes();
                }
            }
        return total;
    };
    while (historyIndex > 1 && historyBytes() > kHistoryByteCap)
    {
        historyList.removeFirst();
        historyIndex--;
    }
}

void PaintWidget::restoreState(const DocState &state)
{
    d->resetPendingUpdates();
    const QSize oldSize = d->document.canvasSize();
    d->document.layers = state.layers;
    d->document.setActiveIndex(state.activeIndex);
    d->preStrokeSnapshot = QImage();
    const bool sizeChanged = (oldSize != d->document.canvasSize());
    bool selectionCleared = false;
    if (sizeChanged) {
        setSceneRect(QRect(QPoint(0, 0), d->document.canvasSize()));
        if (!d->selection.isEmpty()) {
            d->selection.clear();
            selectionCleared = true;
        }
        if (d->showGridEnabled) {
            const int width = d->gridWidth;
            d->showGrid(width); // toggles off
            d->showGrid(width); // back on at the new size
        }
    }
    if (d->currentTool)
        d->currentTool->setPaintDevice(&d->document.activeImage());
    d->updateImageCanvas();
    ++m_imageGeneration;
    updateRulers();
    if (selectionCleared)
        emit selectionChanged(false);
    emit layersChanged();
    this->contentChanged();
}

void PaintWidget::onContentChanged()
{
    // Same document state as the current history entry means nothing
    // actually changed (e.g. setImage() with the image already shown);
    // don't add a duplicate undo step. Redo entries are left intact,
    // matching the existing no-change path.
    if (!historyList.isEmpty() && historyIndex >= 0 && historyIndex < historyList.size()
            && statesEqual(currentState(), historyList.at(historyIndex)))
        return;

    pushHistory();
}

void PaintWidget::revert()
{
    if (historyList.isEmpty())
        return;
    historyIndex = 0;
    restoreState(historyList.at(historyIndex));
}

void PaintWidget::undo()
{
    if (isUndoEnabled())
    {
        historyIndex--;
        restoreState(historyList.at(historyIndex));
    }
}

void PaintWidget::redo()
{
    if (isRedoEnabled())
    {
        historyIndex++;
        restoreState(historyList.at(historyIndex));
    }
}

bool PaintWidget::isUndoEnabled()
{
    return (historyIndex > 0);
}

bool PaintWidget::isRedoEnabled()
{
    return (historyIndex < historyList.size() - 1);
}

int PaintWidget::undoCount()
{
    return historyIndex;
}

void PaintWidget::clearUndoHistory()
{
    historyIndex = 0;
    historyList.clear();
    historyList.append(currentState());
}

void PaintWidget::setSelectionVisible(bool visible)
{
    d->isSelectionVisible = visible;
    d->updateImageCanvas();
    emit selectionChanged(visible);
}

QPolygon PaintWidget::selection()
{
    return d->selection;
}

bool PaintWidget::isSelectionVisible()
{
    return d->isSelectionVisible;
}

void PaintWidget::setHotspotVisble(bool visible)
{
    if (d->hotspotVisible != visible) {
        d->hotspotVisible = visible;
        d->updateImageCanvas();
    }
}

void PaintWidget::clearStrokeSnapshot()
{
    d->preStrokeSnapshot = QImage();
}

void PaintWidget::selectAll()
{
    d->selection = d->document.activeImage().rect();
    d->updateImageCanvas();
    emit selectionChanged(true);
}



void PaintWidget::showGrid(int width)
{
    d->showGrid(width);
}

bool PaintWidget::isGridEnabled()
{
    return d->showGridEnabled;
}

int PaintWidget::gridWidth() const
{
    return d->gridWidth;
}
