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

#ifndef PAINTWIDGET_H
#define PAINTWIDGET_H

#include <QGraphicsView>

#include "RulerWidget.h"
#include "../document/Document.h"

class PaintWidgetPrivate;
class QPainterPath;
class QProgressIndicator;
class Tool;

class PaintWidget : public QGraphicsView
{
    friend class PaintWidgetPrivate;
    Q_OBJECT

public:
    /*!
     * Constructs the widget that contains an image loaded from imagePath
     */
    PaintWidget(const QString &imagePath, QWidget *parent = nullptr);
    /*!
     * Constructs the widget from an image the caller has already decoded from imagePath
     */
    PaintWidget(const QString &imagePath, const QImage &image, const QByteArray &exif, QWidget *parent = nullptr);
    /*!
     * Constructs the widget that contains an empty image with passed size
     */
    PaintWidget(const QSize &imageSize, const QColor &bgcolor, QWidget *parent = nullptr);
    ~PaintWidget();

    void setPaintTool(Tool *tool);
    void setImageOriginal(const QImage &image);
    void setImage(const QImage &image);
    // The active layer's pixels: what tools and filters operate on.
    QImage image() const;
    // Flattened visible layers: what save/copy/colour-picking see.
    QImage compositeImage() const;
    // Scale every layer to the new canvas size (one undo step).
    void resizeDocument(const QSize &newSize);

    // Layer stack access for the layer panel. Index 0 = bottom layer.
    int layerCount() const;
    int activeLayerIndex() const;
    QString layerName(int index) const;
    bool layerVisible(int index) const;
    qreal layerOpacity(int index) const;
    QImage layerThumbnail(int index, const QSize &size) const;
    qint64 layerImageCacheKey(int index) const;
    bool layerLocked(int index) const;
    void setLayerLocked(int index, bool locked);
    bool activeLayerLocked() const;
    // Sample-all-layers: wand/bucket judge tolerance on the composite
    // instead of the active layer (fill still lands on the active layer).
    bool sampleAllLayers() const { return m_sampleAllLayers; }
    void setSampleAllLayers(bool on) { m_sampleAllLayers = on; }
    QImage samplingImage() const;
    void setActiveLayer(int index);
    void addLayer();
    void duplicateLayer();
    void deleteLayer();
    void moveLayerUp();
    void moveLayerDown();
    // Drag-and-drop reorder: permutation of layer indices, bottom first.
    void reorderLayers(const QList<int> &orderBottomToTop);
    void setLayerVisible(int index, bool visible);
    // Live preview while dragging the opacity slider: no undo step.
    void previewLayerOpacity(int index, qreal opacity);
    // Commit the previewed opacity as one undo step (no-op if unchanged).
    void commitLayerOpacity();
    void renameLayer(int index, const QString &name);
    QPainter::CompositionMode layerBlendMode(int index) const;
    void setLayerBlendMode(int index, QPainter::CompositionMode mode);
    // Merge active layer into the one below (its opacity/blend apply).
    void mergeLayerDown();
    // Collapse visible layers into one; hidden layers are discarded.
    void flattenVisibleLayers();
    bool hasHiddenLayers() const;
    // Paste as a new centred layer above the active one (scaled to fit
    // when larger than the canvas, so nothing is silently cropped).
    void pasteImageAsLayer(const QImage &image);
    // Text layers: every Add Text creates a NEW layer above the active
    // one, so ten text groups are ten layers that can each be moved,
    // rotated and scaled (free transform) and re-edited.
    bool layerIsText(int index) const;
    void addTextLayer(const QString &text, const QFont &font,
                      const QColor &color, bool antialias,
                      const QString &position);
    // Read/update a text layer's parameters (double-click re-edit).
    // Update keeps the box centre and rotation, resizing the box to
    // the new text; one undo step.
    bool textLayerParams(int index, QString *text, QFont *font,
                         QColor *color, bool *antialias,
                         QString *position) const;
    void updateTextLayer(int index, const QString &text,
                         const QFont &font, const QColor &color,
                         bool antialias, const QString &position);
    // Free transform of the active layer's non-transparent content:
    // drag handles / rotate / numeric dialog, bake on confirm only.
    bool startFreeTransform();
    bool isTransforming() const;
    void confirmFreeTransform();
    void cancelFreeTransform();
    // Whole-document access for .pfl save/load.
    Document document() const;
    void setDocument(const Document &document);
    void onCursorChanged(QCursor cursor);
    void onSelectionChanged(QPolygon poly);
    void setImagePath(QString path);
    QString imagePath() const;
    QByteArray exifBlob() const;
    QString exifString() const;
    void autoScale();
    void setScale(const QString &scale);
    float getScale();
    void undo();
    void redo();
    void revert();
    int undoCount();
    bool isUndoEnabled();
    bool isRedoEnabled();
    void clearUndoHistory();
    void setSelectionVisible(bool visible);
    QPolygon selection();
    // True when the polygon is exactly the four corners of its bounding
    // rect (any starting corner / closing point), i.e. a plain rectangle
    // selection rather than a lasso/ellipse/wand shape.
    static bool isRectSelection(const QPolygon &selection);
    // Clip path covering the selected pixels. Selection vertices are pixel
    // coordinates, so a path through the vertices alone would cut off the
    // right column and bottom row; rectangles use x+w/y+h bounds and other
    // shapes are expanded 0.5px outward.
    static QPainterPath selectionClipPath(const QPolygon &selection);
    // Bumped whenever the image content changes; async workers capture it
    // and discard their result if the canvas moved on meanwhile.
    quint64 imageGeneration() const;
    bool isSelectionVisible();
    void setHotspotVisble(bool visible);
    void clearStrokeSnapshot();
    void selectAll();
    void showProgressIndicator(bool visible);
    void showGrid(int width);
    bool isGridEnabled();
    int gridWidth() const;
    void showRulers(bool visible);
    bool isRulersVisible() const;
    void setRulerUnit(RulerWidget::Unit unit);
signals:
    // Temporary signal to inform UI that user painted something.
    void contentChanged();

    void zoomChanged(float scale);
    void selectionChanged(bool visible);
    // Layer stack, active layer, visibility, opacity or names changed
    // (including via undo/redo); the layer panel refreshes from this.
    void layersChanged();
    // Double-click on a text layer (canvas): re-edit it.
    void textLayerDoubleClicked(int index);

protected:
    void wheelEvent(QWheelEvent *event);
    void mousePressEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void drawForeground(QPainter *painter, const QRectF &rect) override;
    void leaveEvent(QEvent *event) override;
    void enterEvent(QEnterEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void scrollContentsBy(int dx, int dy) override;

private:
    PaintWidgetPrivate *d;
    quint64 m_imageGeneration = 0;
    bool m_sampleAllLayers = false;
    // Undo history as whole-document snapshots. QImage is copy-on-write,
    // so a snapshot only costs the layers that step actually changed.
    struct DocState {
        QVector<Layer> layers;
        int activeIndex = 0;
    };
    QList<DocState> historyList;
    int historyIndex;
    QProgressIndicator *progressIndicator;
    RulerWidget *m_hRuler  = nullptr;
    RulerWidget *m_vRuler  = nullptr;
    QWidget     *m_rulerCorner = nullptr;

    void updateRulers();
    DocState currentState() const;
    static bool statesEqual(const DocState &a, const DocState &b);
    // Append current document state as an undo step, trimming redo.
    void pushHistory();
    void restoreState(const DocState &state);
    // Common tail of layer operations: history, generation, repaint,
    // panel refresh and the modified flag.
    void commitLayerChange();

private slots:
    void onContentChanged();
    void init();
};

#endif // PAINTWIDGET_H
