#include "ProjectFile.h"

#include <QBuffer>
#include <QDataStream>
#include <QFile>
#include <QFileInfo>

namespace {
const quint32 kMagic = 0x50464C31; // "PFL1"
const quint32 kVersion = 2; // v2 adds text-layer parameters; v1 loads
const int kMaxLayers = 256;
const int kMaxDimension = 65536;

bool fail(QString *error, const QString &message)
{
    if (error)
        *error = message;
    return false;
}
}

bool ProjectFile::isProjectFile(const QString &fileName)
{
    return QFileInfo(fileName).suffix().compare(
                QStringLiteral("pfl"), Qt::CaseInsensitive) == 0;
}

bool ProjectFile::save(const Document &document, const QString &fileName,
                       QString *error)
{
    if (document.layers.isEmpty() || document.canvasSize().isEmpty())
        return fail(error, QStringLiteral("Nothing to save."));
    QFile file(fileName);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return fail(error, file.errorString());
    QDataStream out(&file);
    out.setVersion(QDataStream::Qt_6_0);
    out << kMagic << kVersion << document.canvasSize()
        << qint32(document.layers.size()) << qint32(document.activeIndex());
    for (const Layer &layer : document.layers) {
        QByteArray png;
        QBuffer buffer(&png);
        buffer.open(QIODevice::WriteOnly);
        QImage pixels = layer.image.convertToFormat(
                    QImage::Format_ARGB32_Premultiplied);
        if (!pixels.save(&buffer, "PNG"))
            return fail(error, QStringLiteral("Could not encode a layer."));
        out << layer.name << layer.visible << layer.opacity
            << qint32(layer.blendMode) << layer.locked << png
            << layer.isText;
        if (layer.isText)
            out << layer.text << layer.font << layer.color
                << layer.textAntialias << qint32(layer.textAlignment)
                << layer.textRect << layer.textRotation;
    }
    out << quint32(kMagic); // trailer: catches truncated writes
    file.flush();
    if (out.status() != QDataStream::Ok || file.error() != QFile::NoError)
        return fail(error, file.errorString());
    return true;
}

bool ProjectFile::load(const QString &fileName, Document *document,
                       QString *error)
{
    QFile file(fileName);
    if (!file.open(QIODevice::ReadOnly))
        return fail(error, file.errorString());
    QDataStream in(&file);
    in.setVersion(QDataStream::Qt_6_0);
    quint32 magic = 0, version = 0;
    QSize canvasSize;
    qint32 layerCount = 0, activeIndex = 0;
    in >> magic >> version >> canvasSize >> layerCount >> activeIndex;
    if (in.status() != QDataStream::Ok || magic != kMagic
            || (version != 1 && version != kVersion) || canvasSize.isEmpty()
            || canvasSize.width() > kMaxDimension
            || canvasSize.height() > kMaxDimension
            || layerCount < 1 || layerCount > kMaxLayers)
        return fail(error, QStringLiteral("Not a valid .pfl project file."));

    Document loaded;
    for (qint32 i = 0; i < layerCount; ++i) {
        Layer layer;
        qint32 blend = 0;
        QByteArray png;
        in >> layer.name >> layer.visible >> layer.opacity >> blend
           >> layer.locked >> png;
        if (in.status() != QDataStream::Ok)
            return fail(error, QStringLiteral("Truncated .pfl project file."));
        layer.opacity = qBound(0.0, layer.opacity, 1.0);
        layer.blendMode = static_cast<QPainter::CompositionMode>(
                    qBound(0, blend, int(QPainter::RasterOp_NotDestination)));
        layer.image.loadFromData(png, "PNG");
        if (layer.image.isNull() || layer.image.size() != canvasSize)
            return fail(error, QStringLiteral("Corrupt layer in .pfl file."));
        layer.image = layer.image.convertToFormat(
                    QImage::Format_ARGB32_Premultiplied);
        if (version >= 2) {
            in >> layer.isText;
            if (in.status() != QDataStream::Ok)
                return fail(error, QStringLiteral("Truncated .pfl project file."));
            if (layer.isText) {
                qint32 alignment = Qt::AlignLeft;
                in >> layer.text >> layer.font >> layer.color
                   >> layer.textAntialias >> alignment
                   >> layer.textRect >> layer.textRotation;
                if (in.status() != QDataStream::Ok)
                    return fail(error, QStringLiteral("Truncated .pfl project file."));
                layer.textAlignment = alignment;
                // Pixels in the file are the rendered result; re-render
                // anyway so parameters and pixels can never disagree.
                renderTextLayer(layer, canvasSize);
            }
        }
        loaded.layers.append(layer);
    }
    quint32 trailer = 0;
    in >> trailer;
    if (in.status() != QDataStream::Ok || trailer != kMagic)
        return fail(error, QStringLiteral("Truncated .pfl project file."));
    loaded.setActiveIndex(qBound(0, int(activeIndex), int(layerCount) - 1));
    *document = loaded;
    return true;
}
