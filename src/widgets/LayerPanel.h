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

#ifndef LAYERPANEL_H
#define LAYERPANEL_H

#include <QWidget>
#include <QPointer>

class PaintWidget;
class QListWidget;
class QSlider;
class QSpinBox;
class QPushButton;
class QComboBox;
class QCheckBox;
class QLabel;
class QEvent;
#include <QHash>
#include <QIcon>

// Layer panel dock content: stack list (top layer first), visibility,
// thumbnails, rename, active-layer opacity and stack operations.
// It only talks to the current PaintWidget's layer API.
class LayerPanel : public QWidget
{
    Q_OBJECT

public:
    explicit LayerPanel(QWidget *parent = nullptr);

    // Point the panel at a canvas (nullptr when no image is open).
    void setPaintWidget(PaintWidget *widget);
    void refresh();
    void retranslateUi();

signals:
    // Double-click on a text layer row: re-edit its text.
    void editTextLayerRequested(int index);

protected:
    void changeEvent(QEvent *event) override;

private:
    int rowToLayerIndex(int row) const;
    int layerIndexToRow(int index) const;

    // QPointer: closing the last image deletes its PaintWidget while
    // the panel still points at it; a raw pointer then dangles and
    // the next New image crashed in setPaintWidget()->disconnect().
    QPointer<PaintWidget> m_widget;
    QLabel *m_blendLabel;
    QLabel *m_opacityLabel;
    QListWidget *m_list;
    QSlider *m_opacitySlider;
    QSpinBox *m_opacitySpin;
    QPushButton *m_addButton;
    QPushButton *m_duplicateButton;
    QPushButton *m_deleteButton;
    QPushButton *m_upButton;
    QPushButton *m_downButton;
    QComboBox *m_blendCombo;
    QPushButton *m_mergeButton;
    QPushButton *m_flattenButton;
    QPushButton *m_lockButton;
    QCheckBox *m_sampleAllCheck;
    // Thumbnail cache keyed by layer image cacheKey: refresh() runs on
    // every stroke, rescaling every layer each time is the waste.
    QHash<qint64, QIcon> m_thumbCache;
    bool m_refreshing = false;
    bool m_suppressRefresh = false;
    void updateActiveControls();
};

#endif // LAYERPANEL_H
