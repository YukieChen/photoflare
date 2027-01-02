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

#include "LayerPanel.h"
#include "PaintWidget.h"

#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QListWidget>
#include <QPixmap>
#include <QPushButton>
#include <QSlider>
#include <QSpinBox>
#include <QVBoxLayout>

namespace {
constexpr int kThumbnailSize = 40;
}

LayerPanel::LayerPanel(QWidget *parent)
    : QWidget(parent)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 4, 4, 4);
    layout->setSpacing(4);

    // Active-layer opacity: drag previews live, release commits one
    // undo step (PaintWidget::commitLayerOpacity).
    auto *opacityRow = new QHBoxLayout();
    opacityRow->addWidget(new QLabel(tr("Opacity:"), this));
    m_opacitySlider = new QSlider(Qt::Horizontal, this);
    m_opacitySlider->setRange(0, 100);
    m_opacitySlider->setValue(100);
    opacityRow->addWidget(m_opacitySlider);
    m_opacitySpin = new QSpinBox(this);
    m_opacitySpin->setRange(0, 100);
    m_opacitySpin->setSuffix(QStringLiteral("%"));
    m_opacitySpin->setValue(100);
    opacityRow->addWidget(m_opacitySpin);
    layout->addLayout(opacityRow);

    m_list = new QListWidget(this);
    m_list->setIconSize(QSize(kThumbnailSize, kThumbnailSize));
    m_list->setSelectionMode(QAbstractItemView::SingleSelection);
    layout->addWidget(m_list);

    auto *buttonRow = new QHBoxLayout();
    m_addButton = new QPushButton(tr("New"), this);
    m_duplicateButton = new QPushButton(tr("Duplicate"), this);
    m_deleteButton = new QPushButton(tr("Delete"), this);
    m_upButton = new QPushButton(QStringLiteral("▲"), this);
    m_downButton = new QPushButton(QStringLiteral("▼"), this);
    m_upButton->setToolTip(tr("Move layer up"));
    m_downButton->setToolTip(tr("Move layer down"));
    buttonRow->addWidget(m_addButton);
    buttonRow->addWidget(m_duplicateButton);
    buttonRow->addWidget(m_deleteButton);
    buttonRow->addWidget(m_upButton);
    buttonRow->addWidget(m_downButton);
    layout->addLayout(buttonRow);

    connect(m_list, &QListWidget::currentRowChanged, this, [this](int row) {
        if (m_refreshing || !m_widget || row < 0)
            return;
        m_widget->setActiveLayer(rowToLayerIndex(row));
    });
    connect(m_list, &QListWidget::itemChanged, this, [this](QListWidgetItem *item) {
        if (m_refreshing || !m_widget)
            return;
        const int index = rowToLayerIndex(m_list->row(item));
        const bool visible = (item->checkState() == Qt::Checked);
        if (visible != m_widget->layerVisible(index))
            m_widget->setLayerVisible(index, visible);
        else if (item->text() != m_widget->layerName(index))
            m_widget->renameLayer(index, item->text());
    });

    connect(m_opacitySlider, &QSlider::valueChanged, this, [this](int value) {
        if (m_refreshing || !m_widget)
            return;
        m_refreshing = true;
        m_opacitySpin->setValue(value);
        m_refreshing = false;
        m_widget->previewLayerOpacity(m_widget->activeLayerIndex(), value / 100.0);
    });
    connect(m_opacitySlider, &QSlider::sliderReleased, this, [this]() {
        if (m_widget)
            m_widget->commitLayerOpacity();
    });
    connect(m_opacitySpin, &QSpinBox::valueChanged, this, [this](int value) {
        if (m_refreshing || !m_widget)
            return;
        m_refreshing = true;
        m_opacitySlider->setValue(value);
        m_refreshing = false;
        m_widget->previewLayerOpacity(m_widget->activeLayerIndex(), value / 100.0);
    });
    connect(m_opacitySpin, &QSpinBox::editingFinished, this, [this]() {
        if (m_widget)
            m_widget->commitLayerOpacity();
    });

    connect(m_addButton, &QPushButton::clicked, this, [this]() {
        if (m_widget)
            m_widget->addLayer();
    });
    connect(m_duplicateButton, &QPushButton::clicked, this, [this]() {
        if (m_widget)
            m_widget->duplicateLayer();
    });
    connect(m_deleteButton, &QPushButton::clicked, this, [this]() {
        if (m_widget)
            m_widget->deleteLayer();
    });
    connect(m_upButton, &QPushButton::clicked, this, [this]() {
        if (m_widget)
            m_widget->moveLayerUp();
    });
    connect(m_downButton, &QPushButton::clicked, this, [this]() {
        if (m_widget)
            m_widget->moveLayerDown();
    });

    refresh();
}

int LayerPanel::rowToLayerIndex(int row) const
{
    // List shows top layer first; document index 0 is the bottom.
    return m_widget ? (m_widget->layerCount() - 1 - row) : -1;
}

int LayerPanel::layerIndexToRow(int index) const
{
    return m_widget ? (m_widget->layerCount() - 1 - index) : -1;
}

void LayerPanel::setPaintWidget(PaintWidget *widget)
{
    if (m_widget == widget) {
        refresh();
        return;
    }
    if (m_widget) {
        disconnect(m_widget, &PaintWidget::layersChanged, this, &LayerPanel::refresh);
        disconnect(m_widget, &PaintWidget::contentChanged, this, &LayerPanel::refresh);
    }
    m_widget = widget;
    if (m_widget) {
        connect(m_widget, &PaintWidget::layersChanged, this, &LayerPanel::refresh);
        // Strokes change thumbnails without changing the stack.
        connect(m_widget, &PaintWidget::contentChanged, this, &LayerPanel::refresh);
    }
    refresh();
}

void LayerPanel::refresh()
{
    m_refreshing = true;
    m_list->clear();

    const bool hasWidget = (m_widget != nullptr);
    if (hasWidget) {
        for (int index = m_widget->layerCount() - 1; index >= 0; --index) {
            auto *item = new QListWidgetItem(m_widget->layerName(index), m_list);
            item->setFlags(item->flags() | Qt::ItemIsUserCheckable
                           | Qt::ItemIsEditable);
            item->setCheckState(m_widget->layerVisible(index)
                                    ? Qt::Checked : Qt::Unchecked);
            const QImage thumb = m_widget->layerThumbnail(
                        index, QSize(kThumbnailSize, kThumbnailSize));
            if (!thumb.isNull())
                item->setIcon(QIcon(QPixmap::fromImage(thumb)));
        }
        m_list->setCurrentRow(layerIndexToRow(m_widget->activeLayerIndex()));
        const int opacity = qRound(
                    m_widget->layerOpacity(m_widget->activeLayerIndex()) * 100.0);
        m_opacitySlider->setValue(opacity);
        m_opacitySpin->setValue(opacity);
    }

    const int count = hasWidget ? m_widget->layerCount() : 0;
    const int active = hasWidget ? m_widget->activeLayerIndex() : -1;
    m_list->setEnabled(hasWidget);
    m_opacitySlider->setEnabled(hasWidget);
    m_opacitySpin->setEnabled(hasWidget);
    m_addButton->setEnabled(hasWidget);
    m_duplicateButton->setEnabled(hasWidget);
    m_deleteButton->setEnabled(count > 1);
    m_upButton->setEnabled(hasWidget && active < count - 1);
    m_downButton->setEnabled(hasWidget && active > 0);
    m_refreshing = false;
}
