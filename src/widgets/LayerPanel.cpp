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

#include <QCheckBox>
#include <QEvent>
#include <QComboBox>
#include <QHBoxLayout>
#include <QMessageBox>
#include <QIcon>
#include <QLabel>
#include <QListWidget>
#include <QPixmap>
#include <QPushButton>
#include <QSlider>
#include <QSpinBox>
#include <QVBoxLayout>
#include <QAbstractItemModel>

namespace {
constexpr int kThumbnailSize = 40;
// Blend-mode names in combo order, shared by construction and
// retranslateUi() so a runtime language switch renames them too.
const char *const kBlendModeNames[] = {
    QT_TRANSLATE_NOOP("LayerPanel", "Normal"),
    QT_TRANSLATE_NOOP("LayerPanel", "Multiply"),
    QT_TRANSLATE_NOOP("LayerPanel", "Screen"),
    QT_TRANSLATE_NOOP("LayerPanel", "Overlay"),
    QT_TRANSLATE_NOOP("LayerPanel", "Darken"),
    QT_TRANSLATE_NOOP("LayerPanel", "Lighten"),
    QT_TRANSLATE_NOOP("LayerPanel", "Color Dodge"),
    QT_TRANSLATE_NOOP("LayerPanel", "Color Burn"),
    QT_TRANSLATE_NOOP("LayerPanel", "Hard Light"),
    QT_TRANSLATE_NOOP("LayerPanel", "Soft Light"),
    QT_TRANSLATE_NOOP("LayerPanel", "Difference"),
    QT_TRANSLATE_NOOP("LayerPanel", "Exclusion"),
};
}

LayerPanel::LayerPanel(QWidget *parent)
    : QWidget(parent)
{
    // Compact: the right column is the 160px tool-options column, so
    // the panel must fit it instead of stretching the whole column.
    setMinimumWidth(152);
    setStyleSheet(QStringLiteral(
        "QPushButton { padding: 2px 4px; }"));
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 4, 4, 4);
    layout->setSpacing(4);

    // Active-layer blend mode.
    auto *blendRow = new QHBoxLayout();
    m_blendLabel = new QLabel(tr("Blend:"), this);
    blendRow->addWidget(m_blendLabel);
    m_blendCombo = new QComboBox(this);
    m_blendCombo->setSizeAdjustPolicy(
                QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_blendCombo->setMinimumContentsLength(8);
    const struct { const char *name; QPainter::CompositionMode mode; } modes[] = {
        {QT_TR_NOOP("Normal"), QPainter::CompositionMode_SourceOver},
        {QT_TR_NOOP("Multiply"), QPainter::CompositionMode_Multiply},
        {QT_TR_NOOP("Screen"), QPainter::CompositionMode_Screen},
        {QT_TR_NOOP("Overlay"), QPainter::CompositionMode_Overlay},
        {QT_TR_NOOP("Darken"), QPainter::CompositionMode_Darken},
        {QT_TR_NOOP("Lighten"), QPainter::CompositionMode_Lighten},
        {QT_TR_NOOP("Color Dodge"), QPainter::CompositionMode_ColorDodge},
        {QT_TR_NOOP("Color Burn"), QPainter::CompositionMode_ColorBurn},
        {QT_TR_NOOP("Hard Light"), QPainter::CompositionMode_HardLight},
        {QT_TR_NOOP("Soft Light"), QPainter::CompositionMode_SoftLight},
        {QT_TR_NOOP("Difference"), QPainter::CompositionMode_Difference},
        {QT_TR_NOOP("Exclusion"), QPainter::CompositionMode_Exclusion},
    };
    for (const auto &entry : modes)
        m_blendCombo->addItem(tr(entry.name), int(entry.mode));
    blendRow->addWidget(m_blendCombo, 1);
    layout->addLayout(blendRow);
    connect(m_blendCombo, &QComboBox::currentIndexChanged, this,
            [this](int index) {
        if (m_refreshing || !m_widget || index < 0)
            return;
        m_widget->setLayerBlendMode(
                    m_widget->activeLayerIndex(),
                    QPainter::CompositionMode(
                        m_blendCombo->itemData(index).toInt()));
    });

    // Active-layer opacity: drag previews live, release commits one
    // undo step (PaintWidget::commitLayerOpacity).
    auto *opacityRow = new QHBoxLayout();
    m_opacityLabel = new QLabel(tr("Opacity:"), this);
    opacityRow->addWidget(m_opacityLabel);
    m_opacitySlider = new QSlider(Qt::Horizontal, this);
    m_opacitySlider->setRange(0, 100);
    m_opacitySlider->setValue(100);
    opacityRow->addWidget(m_opacitySlider, 1);
    m_opacitySpin = new QSpinBox(this);
    m_opacitySpin->setRange(0, 100);
    m_opacitySpin->setSuffix(QStringLiteral("%"));
    m_opacitySpin->setValue(100);
    m_opacitySpin->setFixedWidth(52);
    opacityRow->addWidget(m_opacitySpin);
    layout->addLayout(opacityRow);

    m_list = new QListWidget(this);
    m_list->setIconSize(QSize(kThumbnailSize, kThumbnailSize));
    m_list->setSelectionMode(QAbstractItemView::SingleSelection);
    // Drag a row directly to reorder the stack (up/down buttons stay).
    m_list->setDragDropMode(QAbstractItemView::InternalMove);
    m_list->setDefaultDropAction(Qt::MoveAction);
    // Reorder only: dropping ON a row must insert between rows, never
    // overwrite the row under the cursor (see item flags in refresh()).
    m_list->setDragDropOverwriteMode(false);
    m_list->setDragEnabled(true);
    m_list->setAcceptDrops(true);
    m_list->setDropIndicatorShown(true);
    m_list->setToolTip(tr("Drag layers to reorder; double-click a text layer to edit it"));
    layout->addWidget(m_list);

    auto *buttonRow = new QHBoxLayout();
    m_addButton = new QPushButton(tr("New"), this);
    m_duplicateButton = new QPushButton(tr("Duplicate"), this);
    m_deleteButton = new QPushButton(tr("Delete"), this);
    m_upButton = new QPushButton(QStringLiteral("▲"), this);
    m_downButton = new QPushButton(QStringLiteral("▼"), this);
    m_upButton->setToolTip(tr("Move layer up"));
    m_downButton->setToolTip(tr("Move layer down"));
    buttonRow->addWidget(m_addButton, 1);
    buttonRow->addWidget(m_duplicateButton, 1);
    layout->addLayout(buttonRow);
    auto *buttonRow2 = new QHBoxLayout();
    buttonRow2->addWidget(m_deleteButton, 1);
    buttonRow2->addWidget(m_upButton);
    buttonRow2->addWidget(m_downButton);
    layout->addLayout(buttonRow2);

    auto *mergeRow = new QHBoxLayout();
    m_mergeButton = new QPushButton(tr("Merge Down"), this);
    m_flattenButton = new QPushButton(tr("Flatten"), this);
    mergeRow->addWidget(m_mergeButton);
    mergeRow->addWidget(m_flattenButton);
    layout->addLayout(mergeRow);
    connect(m_mergeButton, &QPushButton::clicked, this, [this]() {
        if (m_widget)
            m_widget->mergeLayerDown();
    });
    connect(m_flattenButton, &QPushButton::clicked, this, [this]() {
        if (!m_widget)
            return;
        if (m_widget->hasHiddenLayers()
                && QMessageBox::question(
                    this, tr("Flatten"),
                    tr("Hidden layers will be discarded. Continue?"))
                    != QMessageBox::Yes)
            return;
        m_widget->flattenVisibleLayers();
    });

    auto *lockRow = new QHBoxLayout();
    m_lockButton = new QPushButton(tr("Lock layer"), this);
    m_lockButton->setCheckable(true);
    m_lockButton->setToolTip(
                tr("Locked layers cannot be painted, filtered, "
                   "transformed, merged or deleted"));
    lockRow->addWidget(m_lockButton, 1);
    m_sampleAllCheck = new QCheckBox(tr("Sample all layers"), this);
    m_sampleAllCheck->setToolTip(
                tr("Magic wand and paint bucket judge colour on the "
                   "flattened image instead of the active layer"));
    layout->addLayout(lockRow);
    layout->addWidget(m_sampleAllCheck);
    connect(m_lockButton, &QPushButton::toggled, this, [this](bool on) {
        if (m_refreshing || !m_widget)
            return;
        m_widget->setLayerLocked(m_widget->activeLayerIndex(), on);
    });
    connect(m_sampleAllCheck, &QCheckBox::toggled, this, [this](bool on) {
        if (m_widget)
            m_widget->setSampleAllLayers(on);
    });

    connect(m_list, &QListWidget::currentRowChanged, this, [this](int row) {
        if (m_refreshing || !m_widget || row < 0)
            return;
        // Suppress the full refresh setActiveLayer would trigger: it
        // rebuilds the list and would destroy the item under the mouse,
        // making drag-to-reorder impossible to start.
        m_suppressRefresh = true;
        m_widget->setActiveLayer(rowToLayerIndex(row));
        m_suppressRefresh = false;
        updateActiveControls();
    });
    connect(m_list->model(), &QAbstractItemModel::rowsMoved, this,
            [this]() {
        if (m_refreshing || !m_widget)
            return;
        // Rows are top-layer-first and carry their document index;
        // hand PaintWidget the new bottom-to-top order (one undo step).
        QList<int> orderBottomToTop;
        for (int row = m_list->count() - 1; row >= 0; --row)
            orderBottomToTop.append(
                        m_list->item(row)->data(Qt::UserRole).toInt());
        m_widget->reorderLayers(orderBottomToTop);
    });
    connect(m_list, &QListWidget::itemChanged, this, [this](QListWidgetItem *item) {
        if (m_refreshing || !m_widget)
            return;
        const int index = rowToLayerIndex(m_list->row(item));
        const bool visible = (item->checkState() == Qt::Checked);
        if (visible != m_widget->layerVisible(index))
            m_widget->setLayerVisible(index, visible);
        else {
            QString text = item->text();
            const QString prefix = QStringLiteral("\U0001F512 ");
            if (text.startsWith(prefix))
                text = text.mid(prefix.size());
            if (m_widget->layerIsText(index)
                    && text.startsWith(QStringLiteral("T  ")))
                text = text.mid(3);
            if (text != m_widget->layerName(index))
                m_widget->renameLayer(index, text);
        }
    });

    connect(m_list, &QListWidget::itemDoubleClicked, this,
            [this](QListWidgetItem *item) {
        if (!m_widget || !item)
            return;
        const int index = rowToLayerIndex(m_list->row(item));
        if (m_widget->layerIsText(index)) {
            // Text layers re-edit on double-click instead of renaming;
            // the inline editor QListWidget just opened is closed by
            // refreshing the list.
            m_widget->setActiveLayer(index);
            emit editTextLayerRequested(index);
            refresh();
        }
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
    if (m_suppressRefresh)
        return;
    m_refreshing = true;
    m_list->clear();

    const bool hasWidget = (m_widget != nullptr);
    if (hasWidget) {
        for (int index = m_widget->layerCount() - 1; index >= 0; --index) {
            auto *item = new QListWidgetItem(m_widget->layerName(index), m_list);
            // No ItemIsDropEnabled: with it, dropping a layer onto
            // another row replaces that row's text/data in the list
            // (the covered layer vanishes from the panel and gets
            // renamed to the dragged layer) instead of reordering.
            // Without it the drop indicator only lands between rows.
            item->setFlags((item->flags() | Qt::ItemIsUserCheckable
                            | Qt::ItemIsEditable | Qt::ItemIsDragEnabled)
                           & ~Qt::ItemIsDropEnabled);
            item->setData(Qt::UserRole, index);
            item->setCheckState(m_widget->layerVisible(index)
                                    ? Qt::Checked : Qt::Unchecked);
            if (m_widget->layerIsText(index)) {
                item->setText(QStringLiteral("T  ")
                              + m_widget->layerName(index));
                item->setToolTip(tr("Text layer — double-click to edit"));
            }
            if (m_widget->layerLocked(index))
                item->setText(QStringLiteral("\U0001F512 ")
                              + item->text());
            const qint64 key = m_widget->layerImageCacheKey(index);
            auto cached = m_thumbCache.constFind(key);
            if (cached != m_thumbCache.constEnd()) {
                item->setIcon(cached.value());
            } else {
                const QImage thumb = m_widget->layerThumbnail(
                            index, QSize(kThumbnailSize, kThumbnailSize));
                if (!thumb.isNull()) {
                    const QIcon icon(QPixmap::fromImage(thumb));
                    if (m_thumbCache.size() > 512)
                        m_thumbCache.clear();
                    m_thumbCache.insert(key, icon);
                    item->setIcon(icon);
                }
            }
        }
        m_list->setCurrentRow(layerIndexToRow(m_widget->activeLayerIndex()));
        const int opacity = qRound(
                    m_widget->layerOpacity(m_widget->activeLayerIndex()) * 100.0);
        m_opacitySlider->setValue(opacity);
        m_opacitySpin->setValue(opacity);
        const int blendIndex = m_blendCombo->findData(
                    int(m_widget->layerBlendMode(
                            m_widget->activeLayerIndex())));
        m_blendCombo->setCurrentIndex(qMax(0, blendIndex));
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
    m_blendCombo->setEnabled(hasWidget);
    m_mergeButton->setEnabled(hasWidget && active > 0);
    m_flattenButton->setEnabled(count > 1);
    m_lockButton->setEnabled(hasWidget);
    m_sampleAllCheck->setEnabled(hasWidget);
    if (hasWidget) {
        m_lockButton->setChecked(m_widget->layerLocked(active));
        m_sampleAllCheck->setChecked(m_widget->sampleAllLayers());
        if (m_widget->layerLocked(active)) {
            m_opacitySlider->setEnabled(false);
            m_opacitySpin->setEnabled(false);
            m_blendCombo->setEnabled(false);
            m_deleteButton->setEnabled(false);
            m_mergeButton->setEnabled(false);
        }
    }
    if (hasWidget && m_widget->isTransforming()) {
        // Free transform owns the active layer until confirmed/cancelled.
        m_list->setEnabled(false);
        m_opacitySlider->setEnabled(false);
        m_opacitySpin->setEnabled(false);
        m_blendCombo->setEnabled(false);
        m_addButton->setEnabled(false);
        m_duplicateButton->setEnabled(false);
        m_deleteButton->setEnabled(false);
        m_upButton->setEnabled(false);
        m_downButton->setEnabled(false);
        m_mergeButton->setEnabled(false);
        m_flattenButton->setEnabled(false);
        m_lockButton->setEnabled(false);
    }
    m_refreshing = false;
}

void LayerPanel::updateActiveControls()
{
    if (!m_widget)
        return;
    m_refreshing = true;
    const int active = m_widget->activeLayerIndex();
    const int count = m_widget->layerCount();
    const int opacity = qRound(m_widget->layerOpacity(active) * 100.0);
    m_opacitySlider->setValue(opacity);
    m_opacitySpin->setValue(opacity);
    m_blendCombo->setCurrentIndex(qMax(0, m_blendCombo->findData(
                int(m_widget->layerBlendMode(active)))));
    m_deleteButton->setEnabled(count > 1);
    m_upButton->setEnabled(active < count - 1);
    m_downButton->setEnabled(active > 0);
    m_mergeButton->setEnabled(active > 0);
    m_flattenButton->setEnabled(count > 1);
    m_lockButton->setChecked(m_widget->layerLocked(active));
    m_sampleAllCheck->setChecked(m_widget->sampleAllLayers());
    m_refreshing = false;
}

void LayerPanel::retranslateUi()
{
    m_blendLabel->setText(tr("Blend:"));
    m_opacityLabel->setText(tr("Opacity:"));
    for (int i = 0; i < m_blendCombo->count()
             && i < int(sizeof(kBlendModeNames) / sizeof(kBlendModeNames[0])); ++i)
        m_blendCombo->setItemText(i, tr(kBlendModeNames[i]));
    m_list->setToolTip(tr("Drag layers to reorder; double-click a text layer to edit it"));
    m_addButton->setText(tr("New"));
    m_duplicateButton->setText(tr("Duplicate"));
    m_deleteButton->setText(tr("Delete"));
    m_upButton->setToolTip(tr("Move layer up"));
    m_downButton->setToolTip(tr("Move layer down"));
    m_mergeButton->setText(tr("Merge Down"));
    m_flattenButton->setText(tr("Flatten"));
    m_lockButton->setText(tr("Lock layer"));
    m_lockButton->setToolTip(
                tr("Locked layers cannot be painted, filtered, "
                   "transformed, merged or deleted"));
    m_sampleAllCheck->setText(tr("Sample all layers"));
    m_sampleAllCheck->setToolTip(
                tr("Magic wand and paint bucket judge colour on the "
                   "flattened image instead of the active layer"));
}

void LayerPanel::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    if (event->type() == QEvent::LanguageChange)
        retranslateUi();
}
