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

/*
  Filter manager class.

  Some of the filters are implemented by ImageMagick through the Magick++ API.
  Others use Qt QGraphics methods.
*/

//#include <QDebug>

#include <QApplication>
#include <Magick++.h>
#include <QBuffer>
#include <QImageWriter>
#include <QPainter>
#include <QGraphicsScene>
#include <QGraphicsPixmapItem>
#include <QColorSpace>
#include <QHash>
#include <QVector>
#include <climits>
#include <utility>

#include <array>
#include <cmath>

//#include <QElapsedTimer>

#include "FilterManager.h"

namespace {

// Canonical canvas format for filter results. PaintWidget::setImage() stores
// the image as-is, and its painting/eraser logic distinguishes opaque
// (Format_RGB32) from alpha images, so a filter must not hand back whatever
// format the PNG round-trip through GraphicsMagick happened to produce
// (bilevel/grayscale results can come back as Mono/Grayscale8, with no
// alpha channel at all). Fully opaque results become RGB32;
// results with any non-opaque pixel become ARGB32_Premultiplied, matching
// the format the canvas itself uses for alpha images.
QImage canonicalFormat(const QImage &image)
{
    if (image.isNull() || image.format() == QImage::Format_RGB32)
        return image;

    QImage result = image;
    if (result.format() != QImage::Format_ARGB32 &&
        result.format() != QImage::Format_ARGB32_Premultiplied)
        result = result.convertToFormat(QImage::Format_ARGB32_Premultiplied);

    bool hasNonOpaque = false;
    for (int y = 0; y < result.height() && !hasNonOpaque; ++y) {
        const QRgb *line = reinterpret_cast<const QRgb *>(result.constScanLine(y));
        for (int x = 0; x < result.width(); ++x) {
            if (qAlpha(line[x]) < 255) {
                hasNonOpaque = true;
                break;
            }
        }
    }

    if (!hasNonOpaque)
        return result.convertToFormat(QImage::Format_RGB32);
    if (result.format() == QImage::Format_ARGB32_Premultiplied)
        return result;
    return result.convertToFormat(QImage::Format_ARGB32_Premultiplied);
}

// True if any pixel is not fully opaque. The image must already be in a
// 32-bit ARGB layout (Format_ARGB32 or Format_ARGB32_Premultiplied).
bool hasNonOpaqueAlpha(const QImage &argb32)
{
    for (int y = 0; y < argb32.height(); ++y) {
        const QRgb *line = reinterpret_cast<const QRgb *>(argb32.constScanLine(y));
        for (int x = 0; x < argb32.width(); ++x) {
            if (qAlpha(line[x]) < 255)
                return true;
        }
    }
    return false;
}

// Re-apply the original alpha channel to a same-size filtered image.
//
// For colour/point filters (blackwhite, grayscale, brightness, ...) the
// alpha channel is semantically unchanged by the filter, but the
// GraphicsMagick round-trip may drop it: type conversions such as
// BilevelType or a saturation-0 modulate can make the PNG encoder write a
// bilevel/grayscale image with no alpha at all, turning transparent pixels
// opaque black/white. Restoring the alpha is a no-op when GraphicsMagick
// preserved it, and corrective when it did not. Do NOT use this for filters
// that legitimately move or reshape alpha (swirl, wave, blur, drop shadow,
// frames, trim, ...).
QImage restoreAlpha(const QImage &original, const QImage &filtered)
{
    if (filtered.isNull())
        return original;
    if (original.isNull() || original.size() != filtered.size())
        return canonicalFormat(filtered);

    QImage result = filtered.format() == QImage::Format_ARGB32
            ? filtered : filtered.convertToFormat(QImage::Format_ARGB32);
    const QImage orig = (original.format() == QImage::Format_ARGB32
            || original.format() == QImage::Format_ARGB32_Premultiplied
            || original.format() == QImage::Format_RGB32)
            ? original : original.convertToFormat(QImage::Format_ARGB32);
    for (int y = 0; y < result.height(); ++y) {
        QRgb *line = reinterpret_cast<QRgb *>(result.scanLine(y));
        const QRgb *origLine = reinterpret_cast<const QRgb *>(orig.constScanLine(y));
        for (int x = 0; x < result.width(); ++x) {
            line[x] = qRgba(qRed(line[x]), qGreen(line[x]), qBlue(line[x]),
                            qAlpha(origLine[x]));
        }
    }
    return canonicalFormat(result);
}

// Per-channel value maps for the alpha-aware equalize/normalize below.
using ChannelMaps = std::array<std::array<quint8, 256>, 3>;
using Histograms = std::array<std::array<qint64, 256>, 3>;

// Histograms weighted by alpha: fully transparent pixels contribute
// nothing (their RGB is meaningless -- in premultiplied form it is always
// black, which otherwise drags every statistic towards black), and
// semi-transparent pixels contribute in proportion to their coverage.
Histograms alphaWeightedHistograms(const QImage &argb32)
{
    Histograms hist{};
    for (int y = 0; y < argb32.height(); ++y) {
        const QRgb *line = reinterpret_cast<const QRgb *>(argb32.constScanLine(y));
        for (int x = 0; x < argb32.width(); ++x) {
            const int weight = qAlpha(line[x]);
            if (weight == 0)
                continue;
            hist[0][qRed(line[x])] += weight;
            hist[1][qGreen(line[x])] += weight;
            hist[2][qBlue(line[x])] += weight;
        }
    }
    return hist;
}

ChannelMaps equalizeMaps(const Histograms &hist)
{
    ChannelMaps maps{};
    for (int c = 0; c < 3; ++c) {
        qint64 cdf[256];
        qint64 running = 0;
        qint64 cdfMin = 0;
        for (int v = 0; v < 256; ++v) {
            running += hist[c][v];
            cdf[v] = running;
            if (cdfMin == 0 && hist[c][v] > 0)
                cdfMin = running;
        }
        const qint64 total = running;
        for (int v = 0; v < 256; ++v) {
            if (total <= cdfMin) {
                maps[c][v] = static_cast<quint8>(v); // single value: identity
            } else {
                const double scaled = 255.0 * double(cdf[v] - cdfMin) / double(total - cdfMin);
                maps[c][v] = static_cast<quint8>(qBound(0, qRound(scaled), 255));
            }
        }
    }
    return maps;
}

ChannelMaps normalizeMaps(const Histograms &hist)
{
    ChannelMaps maps{};
    for (int c = 0; c < 3; ++c) {
        qint64 total = 0;
        for (int v = 0; v < 256; ++v)
            total += hist[c][v];

        // Clip the extreme 0.1% at each end so a handful of outlier pixels
        // do not decide the stretch.
        int low = 0;
        int high = 255;
        if (total > 0) {
            qint64 running = 0;
            for (int v = 0; v < 256; ++v) {
                running += hist[c][v];
                if (running > total / 1000) { low = v; break; }
            }
            running = 0;
            for (int v = 0; v < 256; ++v) {
                running += hist[c][v];
                if (running >= total - total / 1000) { high = v; break; }
            }
        }

        for (int v = 0; v < 256; ++v) {
            if (high <= low) {
                maps[c][v] = static_cast<quint8>(v); // flat channel: identity
            } else {
                const double scaled = double(v - low) * 255.0 / double(high - low);
                maps[c][v] = static_cast<quint8>(qBound(0, qRound(scaled), 255));
            }
        }
    }
    return maps;
}

// Apply per-channel maps to the RGB of non-transparent pixels; alpha and
// the (invisible) RGB of fully transparent pixels are left untouched.
QImage applyChannelMaps(const QImage &argb32, const ChannelMaps &maps)
{
    QImage result = argb32;
    for (int y = 0; y < result.height(); ++y) {
        QRgb *line = reinterpret_cast<QRgb *>(result.scanLine(y));
        for (int x = 0; x < result.width(); ++x) {
            if (qAlpha(line[x]) == 0)
                continue;
            line[x] = qRgba(maps[0][qRed(line[x])],
                            maps[1][qGreen(line[x])],
                            maps[2][qBlue(line[x])],
                            qAlpha(line[x]));
        }
    }
    return result;
}

} // namespace

class FilterManagerPrivate
{
public:
    Magick::Image* fromQtImage(const QImage &image) const
    {
        // TODO: May need to convert images pixel by pixel.
        // Also need to take into account whether the image has an alpha channel or not.
        QByteArray byteArray;
        QBuffer buffer(&byteArray);
        buffer.open(QIODevice::WriteOnly);

        // Strip the Qt color space profile before saving to PNG. Qt 6 embeds an
        // sRGB ICC chunk which causes GraphicsMagick to read the image as
        // sRGBColorspace. Multi-step filters like charcoal then attempt an
        // internal colorspace conversion that fails with the prebuilt lib.
        // With no profile, GraphicsMagick reads the PNG as plain RGBColorspace.
        // Convert to sRGB first so wide-gamut images keep their colours
        // once the profile is stripped below.
        QImage stripped = image;
        stripped.convertToColorSpace(QColorSpace(QColorSpace::SRgb));
        stripped.setColorSpace(QColorSpace());

        // Stored PNG: this buffer is a same-process transfer to
        // GraphicsMagick, not a file. Default compression made every
        // GM filter pay a full PNG encode of the whole image.
        QImageWriter writer(&buffer, "PNG");
        writer.setCompression(0);
        if (!writer.write(stripped))
            return nullptr;

        Magick::Blob blob(byteArray.data(), byteArray.length());
        return new Magick::Image(blob);
    }

    QImage toQtImage(Magick::Image *image)
    {
        if (!image)
            return QImage();

        Magick::Blob blob;
        // Same transfer in reverse: stored PNG, no compression work.
        image->magick("PNG");
        image->defineValue("png", "compression-level", "0");
        image->write(&blob);

        QByteArray arr((char *)blob.data(), blob.length());
        QImage img;
        if (!img.loadFromData(arr))
            return QImage();

        // Never hand back the raw PNG-decoded format (Mono/Grayscale8/
        // straight-alpha ARGB32 depending on the filter); see
        // canonicalFormat().
        return canonicalFormat(img);
    }

    // Some Magick filters (charcoal, edge, adaptiveThreshold, grayscale
    // type conversion) drop or invert the alpha channel. Save a copy of
    // the image beforehand and copy its opacity back afterwards.
    // Returns nullptr when the source has no alpha to preserve.
    Magick::Image *saveAlpha(Magick::Image *image, const QImage &original) const
    {
        if (!image || !original.hasAlphaChannel())
            return nullptr;
        return new Magick::Image(*image);
    }

    void restoreSavedAlpha(Magick::Image *image, Magick::Image *savedAlpha) const
    {
        if (!image || !savedAlpha)
            return;
        image->matte(true);
        image->composite(*savedAlpha, 0, 0, Magick::CopyOpacityCompositeOp);
    }

    // Histogram equalization. Opaque images keep the GraphicsMagick path
    // unchanged. When the image has non-opaque pixels, GraphicsMagick's
    // histogram includes the RGB of transparent pixels (black in
    // premultiplied form), skewing the mapping by however much of the
    // canvas is transparent; use alpha-weighted statistics instead and
    // leave the alpha channel untouched.
    QImage equalize(const QImage &image)
    {
        const QImage argb = image.convertToFormat(QImage::Format_ARGB32);
        if (hasNonOpaqueAlpha(argb))
            return canonicalFormat(applyChannelMaps(argb, equalizeMaps(alphaWeightedHistograms(argb))));

        Magick::Image *magickImage = fromQtImage(image);
        if (!magickImage)
            return image;
        magickImage->equalize();
        QImage modifiedImage = restoreAlpha(image, toQtImage(magickImage));
        delete magickImage;
        return modifiedImage;
    }

    // Contrast normalization; same alpha-statistics reasoning as equalize().
    QImage normalize(const QImage &image)
    {
        const QImage argb = image.convertToFormat(QImage::Format_ARGB32);
        if (hasNonOpaqueAlpha(argb))
            return canonicalFormat(applyChannelMaps(argb, normalizeMaps(alphaWeightedHistograms(argb))));

        Magick::Image *magickImage = fromQtImage(image);
        if (!magickImage)
            return image;
        magickImage->normalize();
        QImage modifiedImage = restoreAlpha(image, toQtImage(magickImage));
        delete magickImage;
        return modifiedImage;
    }

    // Colour threshold. A window the size of the whole image makes
    // adaptiveThreshold a global threshold; use a small local window
    // instead. Transparent (black in premultiplied form) pixels would
    // drag that local mean down, so with non-opaque pixels present,
    // threshold against the alpha-weighted mean luminance of the same
    // local window instead, leaving the alpha channel untouched.
    QImage colourThreshold(const QImage &image)
    {
        const int window = qMin(15, qMin(image.width(), image.height()));
        const QImage argb = image.convertToFormat(QImage::Format_ARGB32);
        if (hasNonOpaqueAlpha(argb)) {
            const int w = argb.width();
            const int h = argb.height();

            // Integral images of alpha-weighted luminance and of alpha,
            // so each pixel's local mean is O(1) at any window size.
            QVector<qint64> weightedSum(qsizetype(w + 1) * (h + 1), 0);
            QVector<qint64> weight(qsizetype(w + 1) * (h + 1), 0);
            auto cell = [w](QVector<qint64> &table, int x, int y) -> qint64 & {
                return table[qsizetype(y) * (w + 1) + x];
            };
            for (int y = 0; y < h; ++y) {
                const QRgb *line = reinterpret_cast<const QRgb *>(argb.constScanLine(y));
                for (int x = 0; x < w; ++x) {
                    const qint64 a = qAlpha(line[x]);
                    cell(weightedSum, x + 1, y + 1) = qGray(line[x]) * a
                        + cell(weightedSum, x, y + 1) + cell(weightedSum, x + 1, y)
                        - cell(weightedSum, x, y);
                    cell(weight, x + 1, y + 1) = a
                        + cell(weight, x, y + 1) + cell(weight, x + 1, y)
                        - cell(weight, x, y);
                }
            }
            auto rectSum = [&cell](QVector<qint64> &table, int x0, int y0, int x1, int y1) {
                return cell(table, x1, y1) - cell(table, x0, y1)
                     - cell(table, x1, y0) + cell(table, x0, y0);
            };

            QImage result = argb;
            const int half = window / 2;
            for (int y = 0; y < h; ++y) {
                QRgb *line = reinterpret_cast<QRgb *>(result.scanLine(y));
                const int y0 = qMax(0, y - half);
                const int y1 = qMin(h, y - half + window);
                for (int x = 0; x < w; ++x) {
                    if (qAlpha(line[x]) == 0)
                        continue;
                    const int x0 = qMax(0, x - half);
                    const int x1 = qMin(w, x - half + window);
                    const qint64 totalWeight = rectSum(weight, x0, y0, x1, y1);
                    // totalWeight > 0: this pixel is in its own window.
                    const int v = qint64(qGray(line[x])) * totalWeight
                                      > rectSum(weightedSum, x0, y0, x1, y1)
                                  ? 255 : 0;
                    line[x] = qRgba(v, v, v, qAlpha(line[x]));
                }
            }
            return canonicalFormat(result);
        }

        Magick::Image *magickImage = fromQtImage(image);
        if (!magickImage)
            return image;
        magickImage->adaptiveThreshold(window, window);
        QImage modifiedImage = restoreAlpha(image, toQtImage(magickImage));
        delete magickImage;
        return modifiedImage;
    }
};

FilterManager::~FilterManager()
{
    delete d;
}

FilterManager *FilterManager::instance()
{
    // Function-local static: initialisation is thread-safe in C++11 and
    // later, which matters because FilterWorker/FilterWorkerMP/
    // BatchProcessWorker call instance() from worker threads (the old
    // unsynchronised lazy pointer could be constructed twice, or read
    // half-constructed, on a first concurrent call). Note the
    // constructor still runs on whichever thread calls first; it calls
    // Magick::InitializeMagick, so first use on the GUI thread remains
    // preferable -- this only removes the data race.
    static FilterManager instance;
    return &instance;
}

int FilterManager::changeBrightness( int value, int brightness) {
    return qBound<int>(0, value + brightness * 255 / 100, 255);
}

QImage FilterManager::applyEffectToImage(QImage src, QGraphicsEffect *effect, int extent)
{
    if(src.isNull()) return QImage();   //No need to do anything else!
    if(!effect) return src;             //No need to do anything else!
    QGraphicsScene scene;
    QGraphicsPixmapItem item;
    item.setPixmap(QPixmap::fromImage(src));
    item.setGraphicsEffect(effect);
    scene.addItem(&item);
    QImage res(src.size()+QSize(extent*2, extent*2), QImage::Format_ARGB32);
    res.fill(Qt::transparent);
    QPainter ptr(&res);
    scene.render(&ptr, QRectF(), QRectF( -extent, -extent, src.width()+extent*2, src.height()+extent*2 ) );
    return canonicalFormat(res);
}

QImage FilterManager::colorize(const QImage &image, QColor color, double str, bool useContrast)
{
    QGraphicsColorizeEffect *e = new QGraphicsColorizeEffect;
    e->setColor(color);
    e->setStrength(str);

    QImage modifiedImage = applyEffectToImage(image, e);
    if(useContrast)
        modifiedImage = setContrast(modifiedImage,5);
    // Colorize recolours pixels; it must not change their alpha.
    return restoreAlpha(image, modifiedImage);
}

QImage FilterManager::blurImage(const QImage &image, int radius)
{
    QGraphicsBlurEffect *e = new QGraphicsBlurEffect;
    e->setBlurRadius(radius);
    // Render with an extent of one radius so the blur halo is not clipped
    // at the edges, then crop back so the filter does not resize the image.
    QImage modifiedImage = applyEffectToImage(image, e, radius);
    if (modifiedImage.size() != image.size())
        modifiedImage = modifiedImage.copy(radius, radius, image.width(), image.height());

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::setOpacity(const QImage &image, double dV)
{
    QImage result = image.convertToFormat(QImage::Format_ARGB32);
    // Scale the existing alpha instead of replacing it, so already
    // semi-transparent pixels stay proportionally more transparent.
    const double factor = qBound(0.0, dV, 1.0);
    for (int y = 0; y < result.height(); ++y) {
        QRgb *line = reinterpret_cast<QRgb *>(result.scanLine(y));
        for (int x = 0; x < result.width(); ++x) {
            const QRgb pixel = line[x];
            line[x] = qRgba(qRed(pixel), qGreen(pixel), qBlue(pixel),
                            qRound(qAlpha(pixel) * factor));
        }
    }
    return canonicalFormat(result);
}

QImage FilterManager::dropShadow(const QImage &image, int radius, int padding, QColor color, int offsetx, int offsety)
{
    QGraphicsDropShadowEffect *e = new QGraphicsDropShadowEffect;
    e->setColor(color);
    e->setOffset(offsetx,offsety);
    e->setBlurRadius(radius);
    QImage modifiedImage = applyEffectToImage(image, e, padding);

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::blackwhite(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->type(Magick::BilevelType);

    // The bilevel PNG round-trip can drop the alpha channel, which would
    // turn transparent pixels opaque; restore the original alpha.
    QImage modifiedImage = restoreAlpha(image, d->toQtImage(magickImage));
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::colourthreshold(const QImage &image)
{
    return d->colourThreshold(image);
}

QImage FilterManager::oilPaint(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->oilPaint();

    QImage modifiedImage = restoreAlpha(image, d->toQtImage(magickImage));
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::charcoal(const QImage &image)
{
    Magick::Image *magickImage = nullptr;
    try {
        magickImage = d->fromQtImage(image);
        if (!magickImage)
            return image;
        QScopedPointer<Magick::Image> savedAlpha(d->saveAlpha(magickImage, image));
        magickImage->charcoal();
        d->restoreSavedAlpha(magickImage, savedAlpha.data());
        QImage modifiedImage = d->toQtImage(magickImage);
        delete magickImage;
        return modifiedImage.isNull() ? image : modifiedImage;
    } catch (...) {
        delete magickImage;
        return image;
    }
}

QImage FilterManager::swirl(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->swirl(90);

    // Performance testing (filter speed/elapsed time)
    //QElapsedTimer timer;
    //timer.start();
    QImage modifiedImage = d->toQtImage(magickImage);
    //qDebug() << timer.elapsed();
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::solarize(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->solarize();

    QImage modifiedImage = restoreAlpha(image, d->toQtImage(magickImage));
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::wave(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->wave();

    QImage modifiedImage = d->toQtImage(magickImage);
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::implode(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->implode(0.5);

    QImage modifiedImage = d->toQtImage(magickImage);
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::soften(const QImage &image)
{
    return blurImage(image,2);
}

QImage FilterManager::blur(const QImage &image)
{
    return blurImage(image,6);
}

QImage FilterManager::sharpen(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->sharpen(0,1.0); // radius 0 = auto-size from sigma

    QImage modifiedImage = restoreAlpha(image, d->toQtImage(magickImage));
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::reinforce(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->sharpen(0,1.5); // radius 0 = auto; larger sigma than sharpen()

    QImage modifiedImage = restoreAlpha(image, d->toQtImage(magickImage));
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::grayscale(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    QScopedPointer<Magick::Image> savedAlpha(d->saveAlpha(magickImage, image));
    // Luminance-based grayscale type; modulate(100,0,0) desaturated via
    // HSL lightness, which is not perceived luminance.
    magickImage->type(image.hasAlphaChannel() ? Magick::GrayscaleMatteType
                                              : Magick::GrayscaleType);
    d->restoreSavedAlpha(magickImage, savedAlpha.data());

    QImage modifiedImage = restoreAlpha(image, d->toQtImage(magickImage));
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::oldPhoto(const QImage &image)
{
    QImage modifiedImage = grayscale(image);
    return colorize(modifiedImage,QColor(234, 227, 10),0.3, true);
}

QImage FilterManager::sepia(const QImage &image)
{
    QImage modifiedImage = grayscale(image);
    return colorize(modifiedImage,QColor(255, 170, 0),0.3, true);
}

QImage FilterManager::colorize(const QImage &image, QColor color)
{
    return colorize(image,color,0.5,false);
}

QImage FilterManager::hue(const QImage &image, int degrees)
{
    // Work in straight-alpha ARGB32 regardless of the canvas format, so
    // pixelColor/setPixelColor behave the same for every input format.
    QImage modifiedImage = image.convertToFormat(QImage::Format_ARGB32);

    for(int i=0; i<modifiedImage.width(); i++)
    {
        for(int j=0; j<modifiedImage.height(); j++)
        {
            QColor color = modifiedImage.pixelColor(i,j);
            // modify hue as you’d like and write back to the image
            color.setHsv(degrees, color.saturation(), color.value(), color.alpha());
            modifiedImage.setPixelColor(i, j, color);
        }
    }
    return modifiedImage.isNull() ? image : canonicalFormat(modifiedImage);
}

QImage FilterManager::gradient(const QImage &image, QPoint startPoint, QPoint stopPoint, QColor startColor, QColor stopColor)
{
    QImage surface = QImage(image.size(), QImage::Format_ARGB32_Premultiplied);
    surface.fill(Qt::transparent);
    QPainter painter(&surface);
    painter.drawImage(0,0,image);

    QLinearGradient brush(startPoint, stopPoint);
    brush.setColorAt(0.0, startColor);
    brush.setColorAt(1.0, stopColor);

    painter.setBrush(brush);
    painter.fillRect(surface.rect(), brush);

    return canonicalFormat(surface);
}

QImage FilterManager::fitImage(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->thumbnail(Magick::Geometry(640,400,0,0,false,false));

    QImage modifiedImage = d->toQtImage(magickImage);
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::explode(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->spread(25);

    QImage modifiedImage = d->toQtImage(magickImage);
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::skew(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->shear(1.5,20.5);

    QImage modifiedImage = d->toQtImage(magickImage);
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::advFrame(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->raise(Magick::Geometry(15,15,0,0,false,false));

    QImage modifiedImage = d->toQtImage(magickImage);
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::normalize(const QImage &image)
{
    return d->normalize(image);
}

QImage FilterManager::motionBlur(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->motionBlur(0,10.0,45.0); // radius 0 = auto, sigma 10, 45 degrees

    QImage modifiedImage = d->toQtImage(magickImage);
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::simpleFrame(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->frame(15,15,6,6);

    QImage modifiedImage = d->toQtImage(magickImage);
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::cropToCenter(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->extent(Magick::Geometry(640,400,0,0,false,false),Magick::ColorRGB(127.0/255.0,127.0/255.0,127.0/255.0),Magick::CenterGravity);

    QImage modifiedImage = d->toQtImage(magickImage);
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::equalizeColours(const QImage &image)
{
    return d->equalize(image);
}

QImage FilterManager::monoChromeEdges(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    QScopedPointer<Magick::Image> savedAlpha(d->saveAlpha(magickImage, image));
    magickImage->edge(0.1);
    d->restoreSavedAlpha(magickImage, savedAlpha.data());

    QImage modifiedImage = d->toQtImage(magickImage);
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::gaussianNoise(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->addNoise(Magick::GaussianNoise);

    QImage modifiedImage = d->toQtImage(magickImage);
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::impulseNoise(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->addNoise(Magick::ImpulseNoise);

    QImage modifiedImage = d->toQtImage(magickImage);
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::laplacianNoise(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->addNoise(Magick::LaplacianNoise);

    QImage modifiedImage = d->toQtImage(magickImage);
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::poissonNoise(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->addNoise(Magick::PoissonNoise);

    QImage modifiedImage = d->toQtImage(magickImage);
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::emboss(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->shade(30,30,true);

    QImage modifiedImage = d->toQtImage(magickImage);
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::trim(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->trim();

    QImage modifiedImage = d->toQtImage(magickImage);
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::dustreduction(const QImage &image)
{
    if (image.isNull())
        return image;

    const int w = image.width();
    const int h = image.height();

    // Auto-detect a frame added by outsideFrame() so reduceNoise() can be
    // kept off it. outsideFrame() adds a solid-colour border of equal
    // thickness on all four sides, and its dialog limits the width to the
    // QSpinBox default range (0-99). The detection therefore requires that
    // exact shape; anything else is treated as picture content and the
    // whole image is filtered. The previous version used the top-left
    // corner pixel alone as the reference, ignored alpha, and accepted any
    // four uniform borders of any thickness, so e.g. a foggy/product shot
    // with pale margins was misjudged as a frame and large areas were
    // silently excluded from filtering, with a seam where the filtered
    // content met the untouched "frame"; and because alpha was ignored,
    // the scan could also eat from a transparent margin (which reads as
    // black) straight into black content.
    const int tolerance = 10; // per channel, for slight JPEG artifacts
    const int maxFrame = 99;  // OuterFrameDialog spin box maximum
    int top = 0, bottom = 0, left = 0, right = 0;
    bool frameDetected = false;

    if (w >= 3 && h >= 3) {
        const QImage img = image.convertToFormat(QImage::Format_ARGB32);
        const QRgb corners[4] = { img.pixel(0, 0), img.pixel(w - 1, 0),
                                  img.pixel(0, h - 1), img.pixel(w - 1, h - 1) };

        // All four corners of a real frame have the same colour and alpha.
        // Averaging them also makes the reference robust against a single
        // dust/JPEG-artifact corner pixel.
        int ref[4] = {0, 0, 0, 0};
        int lo[4] = {255, 255, 255, 255};
        int hi[4] = {0, 0, 0, 0};
        for (const QRgb corner : corners) {
            const int channels[4] = { qRed(corner), qGreen(corner), qBlue(corner), qAlpha(corner) };
            for (int c = 0; c < 4; ++c) {
                ref[c] += channels[c];
                lo[c] = qMin(lo[c], channels[c]);
                hi[c] = qMax(hi[c], channels[c]);
            }
        }
        bool cornersAgree = true;
        for (int c = 0; c < 4; ++c) {
            ref[c] = (ref[c] + 2) / 4;
            if (hi[c] - lo[c] > tolerance)
                cornersAgree = false;
        }

        if (cornersAgree) {
            auto matchesFrame = [&](QRgb px) {
                return qAbs(qRed(px)   - ref[0]) <= tolerance &&
                       qAbs(qGreen(px) - ref[1]) <= tolerance &&
                       qAbs(qBlue(px)  - ref[2]) <= tolerance &&
                       qAbs(qAlpha(px) - ref[3]) <= tolerance;
            };
            auto rowUniform = [&](int y) {
                const QRgb *line = reinterpret_cast<const QRgb *>(img.constScanLine(y));
                for (int x = 0; x < w; ++x)
                    if (!matchesFrame(line[x]))
                        return false;
                return true;
            };
            auto columnUniform = [&](int x, int y0, int y1) {
                for (int y = y0; y < y1; ++y) {
                    const QRgb *line = reinterpret_cast<const QRgb *>(img.constScanLine(y));
                    if (!matchesFrame(line[x]))
                        return false;
                }
                return true;
            };

            // Scan at most maxFrame+1 lines per side: a thicker uniform
            // border cannot be an outsideFrame() frame.
            while (top <= maxFrame && top < h && rowUniform(top))
                ++top;
            while (bottom <= maxFrame && bottom < h - top && rowUniform(h - 1 - bottom))
                ++bottom;
            if (top + bottom < h) {
                while (left <= maxFrame && left < w && columnUniform(left, top, h - bottom))
                    ++left;
                while (right <= maxFrame && right < w - left && columnUniform(w - 1 - right, top, h - bottom))
                    ++right;
            }

            const int thickest = qMax(qMax(top, bottom), qMax(left, right));
            const int thinnest = qMin(qMin(top, bottom), qMin(left, right));
            // Equal thickness on all sides, allowing 2px for JPEG ringing
            // eating into the inner edge of the frame on one side. A real
            // content edge that happens to match the frame colour can then
            // be excluded by at most that margin, instead of the scan
            // eating arbitrarily far into the picture.
            frameDetected = thinnest > 0 && thickest <= maxFrame &&
                            thickest - thinnest <= 2 &&
                            w - left - right > 0 && h - top - bottom > 0;
        }
    }

    if (frameDetected) {
        // Filter only the content area; the frame is left completely untouched.
        const QImage content = image.copy(left, top, w - left - right, h - top - bottom);
        Magick::Image *magickImage = d->fromQtImage(content);
        if (!magickImage)
            return image;
        magickImage->reduceNoise();
        const QImage filteredContent = restoreAlpha(content, d->toQtImage(magickImage));
        delete magickImage;

        QImage result = image.convertToFormat(QImage::Format_ARGB32_Premultiplied);
        QPainter painter(&result);
        painter.setCompositionMode(QPainter::CompositionMode_Source);
        painter.drawImage(left, top, filteredContent);
        painter.end();
        return canonicalFormat(result);
    }

    // No frame detected — apply to the whole image.
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->reduceNoise();
    QImage modifiedImage = restoreAlpha(image, d->toQtImage(magickImage));
    delete magickImage;
    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::flipHorz(const QImage &image)
{
    return canonicalFormat(image.mirrored(true,false));
}

QImage FilterManager::flipVert(const QImage &image)
{
    return canonicalFormat(image.mirrored(false,true));
}

// Quarter turns map pixel centres exactly onto pixel centres, so
// FastTransformation (nearest neighbour) is an exact pixel permutation
// here. SmoothTransformation would only add floating-point sampling
// (cos(90deg) != 0 exactly) and risk a one-pixel size change, so the
// exactness is kept deliberately; smoothing is for free rotation below.
QImage FilterManager::rotateCCW(const QImage &image)
{
    return canonicalFormat(image.transformed(QTransform().rotate(270.0), Qt::FastTransformation));
}

QImage FilterManager::rotateCW(const QImage &image)
{
    return canonicalFormat(image.transformed(QTransform().rotate(90.0), Qt::FastTransformation));
}

QImage FilterManager::rotate(const QImage &image, double degrees)
{
    if (image.isNull())
        return image;

    double normalized = std::fmod(degrees, 360.0);
    if (normalized < 0.0)
        normalized += 360.0;

    // Exact quarter turns (the dialog allows entering 90/180/270 here too)
    // stay exact permutations, as in rotateCW()/rotateCCW() above.
    const double quarterTurns = normalized / 90.0;
    if (qAbs(quarterTurns - qRound(quarterTurns)) < 1e-9) {
        if (qRound(quarterTurns) % 4 == 0)
            return canonicalFormat(image);
        return canonicalFormat(image.transformed(QTransform().rotate(normalized),
                                                 Qt::FastTransformation));
    }

    // Free rotation: bilinear smoothing instead of the jagged
    // nearest-neighbour default. Interpolate in premultiplied space when
    // the image has alpha, so transparent (black) pixels do not darken
    // the edges of opaque content.
    const QImage src = image.hasAlphaChannel()
        ? image.convertToFormat(QImage::Format_ARGB32_Premultiplied)
        : image;
    return canonicalFormat(src.transformed(QTransform().rotate(normalized),
                                           Qt::SmoothTransformation));
}

QImage FilterManager::setBrightness(const QImage &image, int brightness)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->modulate(brightness + 100.0f, 100.0f, 100.0f);

    QImage modifiedImage = restoreAlpha(image, d->toQtImage(magickImage));
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::setSaturation(const QImage &image, int saturation)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->modulate(100.0f, saturation + 100.0f, 100.0f);

    QImage modifiedImage = restoreAlpha(image, d->toQtImage(magickImage));
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::setContrast(const QImage &image, int contrast)
{
    // contrast is a signed amount (batch slider is -100..100): 0 is a
    // no-op, positive increases, negative decreases. Magick::Image::
    // contrast() takes a bool (sharpen/soften), so repeat it in steps
    // instead of passing the amount through (a negative value would
    // wrap/behave as "sharpen" and 0 would soften).
    if (contrast == 0 || image.isNull())
        return image;
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    const int steps = qMin(10, qMax(1, qRound(qAbs(contrast) / 10.0)));
    for (int i = 0; i < steps; ++i)
        magickImage->contrast(contrast > 0);

    QImage modifiedImage = restoreAlpha(image, d->toQtImage(magickImage));
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::setGamma(const QImage &image, double gamma)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->gamma(gamma, gamma, gamma);

    QImage modifiedImage = restoreAlpha(image, d->toQtImage(magickImage));
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

FilterManager::WhiteBalanceGains
FilterManager::gainsForTemperatureTint(int temperature, int tint)
{
    // Log-space mapping with t, u in -1..1:
    //   ln R =  0.35 t + 0.175 u
    //   ln G =          - 0.35  u
    //   ln B = -0.35 t + 0.175 u
    // Warm (t > 0) raises red and lowers blue; magenta (u > 0) raises
    // red/blue and lowers green. The log gains sum to zero, so the
    // geometric mean gain is 1. At full temperature the R/B gain ratio
    // is exp(0.7) ~= 2.01; at full tint the (R,B)/G ratio is
    // exp(0.525) ~= 1.69.
    const double t = qBound(-100, temperature, 100) / 100.0;
    const double u = qBound(-100, tint, 100) / 100.0;
    WhiteBalanceGains gains;
    gains.red = std::exp(0.35 * t + 0.175 * u);
    gains.green = std::exp(-0.35 * u);
    gains.blue = std::exp(-0.35 * t + 0.175 * u);
    return gains;
}

FilterManager::WhiteBalanceGains
FilterManager::autoWhiteBalanceGains(const QImage &image)
{
    WhiteBalanceGains gains; // identity
    if (image.isNull())
        return gains;

    // Alpha-weighted channel means of the straight colours. For a
    // premultiplied channel c_p = c * a / 255, the alpha-weighted sum
    // of the straight colour is sum(a * c) = 255 * sum(c_p), so the
    // means can be accumulated straight from the premultiplied pixels
    // without unpremultiplying (and its rounding) per pixel.
    const QImage premultiplied =
        image.convertToFormat(QImage::Format_ARGB32_Premultiplied);
    double sumAlpha = 0.0;
    double sumRed = 0.0;
    double sumGreen = 0.0;
    double sumBlue = 0.0;
    for (int y = 0; y < premultiplied.height(); ++y) {
        const QRgb *line =
            reinterpret_cast<const QRgb *>(premultiplied.constScanLine(y));
        for (int x = 0; x < premultiplied.width(); ++x) {
            const int a = qAlpha(line[x]);
            if (a == 0)
                continue;
            sumAlpha += a;
            sumRed += qRed(line[x]);
            sumGreen += qGreen(line[x]);
            sumBlue += qBlue(line[x]);
        }
    }
    if (sumAlpha <= 0.0)
        return gains;

    const double meanRed = 255.0 * sumRed / sumAlpha;
    const double meanGreen = 255.0 * sumGreen / sumAlpha;
    const double meanBlue = 255.0 * sumBlue / sumAlpha;
    if (meanRed <= 0.0 || meanGreen <= 0.0 || meanBlue <= 0.0)
        return gains;

    // Gray world: drive every channel mean to the common average.
    // Clamping is applied last, so a clamped result may not be fully
    // neutral -- that is deliberate, to avoid extreme corrections on
    // strongly coloured scenes.
    const double mean = (meanRed + meanGreen + meanBlue) / 3.0;
    gains.red = qBound(0.5, mean / meanRed, 2.0);
    gains.green = qBound(0.5, mean / meanGreen, 2.0);
    gains.blue = qBound(0.5, mean / meanBlue, 2.0);
    return gains;
}

QImage FilterManager::applyWhiteBalance(const QImage &image,
                                        const WhiteBalanceGains &gains)
{
    if (image.isNull())
        return image;
    if (gains.red == 1.0 && gains.green == 1.0 && gains.blue == 1.0)
        return image; // identity: exact no-op, no rounding round-trip

    // Work on premultiplied pixels and unpremultiply by hand, so the
    // gains act on straight (unassociated) colour values and the
    // alpha channel is preserved exactly.
    QImage result = image.convertToFormat(QImage::Format_ARGB32_Premultiplied);
    for (int y = 0; y < result.height(); ++y) {
        QRgb *line = reinterpret_cast<QRgb *>(result.scanLine(y));
        for (int x = 0; x < result.width(); ++x) {
            const QRgb pixel = line[x];
            const int a = qAlpha(pixel);
            if (a == 0) {
                line[x] = qRgba(0, 0, 0, 0);
                continue;
            }
            // Unpremultiply (premultiplied channel <= alpha by format),
            // apply the gain, clamp, then repremultiply.
            const int r = qBound(0, qRound(qMin(255, (qRed(pixel) * 255 + a / 2) / a)
                                           * gains.red), 255);
            const int g = qBound(0, qRound(qMin(255, (qGreen(pixel) * 255 + a / 2) / a)
                                           * gains.green), 255);
            const int b = qBound(0, qRound(qMin(255, (qBlue(pixel) * 255 + a / 2) / a)
                                           * gains.blue), 255);
            line[x] = qRgba((r * a + 127) / 255,
                            (g * a + 127) / 255,
                            (b * a + 127) / 255, a);
        }
    }
    return result;
}

QImage FilterManager::applyWhiteBalance(const QImage &image,
                                        int temperature, int tint)
{
    return applyWhiteBalance(image, gainsForTemperatureTint(temperature, tint));
}


namespace {

// Builds one channel's 256-entry Levels lookup table:
//   t   = clamp((v - inputBlack) / (inputWhite - inputBlack), 0, 1)
//   t   = t ^ (1 / gamma)
//   out = outputBlack + t * (outputWhite - outputBlack)
void buildLevelsLut(const FilterManager::LevelsParams &params, unsigned char lut[256])
{
    const int inputBlack = qBound(0, params.inputBlack, 254);
    const int inputWhite = qBound(inputBlack + 1, params.inputWhite, 255);
    const int outputBlack = qBound(0, params.outputBlack, 255);
    const int outputWhite = qBound(0, params.outputWhite, 255);
    const double gamma = (params.gamma > 0.0) ? params.gamma : 1.0;
    const double range = static_cast<double>(inputWhite - inputBlack);

    for (int v = 0; v < 256; ++v) {
        double t = (v - inputBlack) / range;
        t = qBound(0.0, t, 1.0);
        t = std::pow(t, 1.0 / gamma);
        const double out = outputBlack + t * (outputWhite - outputBlack);
        lut[v] = static_cast<unsigned char>(qBound(0, qRound(out), 255));
    }
}

} // namespace

QImage FilterManager::applyLevels(const QImage &image, const LevelsParams params[4])
{
    if (image.isNull() || !params)
        return image;

    // Compose the RGB master table (params[0]) with each channel's own
    // table (params[1..3]): channel first passes through the master.
    unsigned char masterLut[256];
    buildLevelsLut(params[0], masterLut);
    unsigned char lut[3][256];
    for (int c = 0; c < 3; ++c) {
        unsigned char channelLut[256];
        buildLevelsLut(params[c + 1], channelLut);
        for (int v = 0; v < 256; ++v)
            lut[c][v] = channelLut[masterLut[v]];
    }

    const bool hasAlpha = image.hasAlphaChannel();
    QImage result = image.convertToFormat(QImage::Format_ARGB32_Premultiplied);

    for (int y = 0; y < result.height(); ++y) {
        QRgb *line = reinterpret_cast<QRgb *>(result.scanLine(y));
        for (int x = 0; x < result.width(); ++x) {
            const QRgb pixel = line[x];
            const int a = qAlpha(pixel);
            if (a == 0) {
                // Fully transparent: colour is undefined, keep it empty
                // and preserve the alpha exactly.
                line[x] = qRgba(0, 0, 0, 0);
                continue;
            }
            // Unpremultiply so the tables see the real colour, apply
            // them, then repremultiply. Alpha itself is untouched.
            int r = qRed(pixel);
            int g = qGreen(pixel);
            int b = qBlue(pixel);
            if (a != 255) {
                r = qMin(255, (r * 255 + a / 2) / a);
                g = qMin(255, (g * 255 + a / 2) / a);
                b = qMin(255, (b * 255 + a / 2) / a);
            }
            r = lut[0][r];
            g = lut[1][g];
            b = lut[2][b];
            if (a != 255) {
                r = (r * a + 127) / 255;
                g = (g * a + 127) / 255;
                b = (b * a + 127) / 255;
            }
            line[x] = qRgba(r, g, b, a);
        }
    }

    if (!hasAlpha)
        result = result.convertToFormat(QImage::Format_RGB32);
    return result;
}


QImage FilterManager::applyCurves(const QImage &image,
                                  const std::array<std::array<quint8, 256>, 4> &luts)
{
    if (image.isNull())
        return image;

    // Work on premultiplied pixels and unpremultiply by hand, so the
    // curves act on straight (unassociated) colour values and the
    // alpha channel is preserved exactly.
    QImage result = image.convertToFormat(QImage::Format_ARGB32_Premultiplied);
    for (int y = 0; y < result.height(); ++y) {
        QRgb *line = reinterpret_cast<QRgb *>(result.scanLine(y));
        for (int x = 0; x < result.width(); ++x) {
            const QRgb pixel = line[x];
            const int a = qAlpha(pixel);
            if (a == 0) {
                line[x] = qRgba(0, 0, 0, 0);
                continue;
            }
            // Unpremultiply (premultiplied channel <= alpha by format).
            int r = qMin(255, (qRed(pixel) * 255 + a / 2) / a);
            int g = qMin(255, (qGreen(pixel) * 255 + a / 2) / a);
            int b = qMin(255, (qBlue(pixel) * 255 + a / 2) / a);
            // Combined RGB curve first, then the per-channel curves.
            r = luts[1][luts[0][r]];
            g = luts[2][luts[0][g]];
            b = luts[3][luts[0][b]];
            // Repremultiply, keeping alpha untouched.
            line[x] = qRgba((r * a + 127) / 255,
                            (g * a + 127) / 255,
                            (b * a + 127) / 255, a);
        }
    }
    return result;
}

QImage FilterManager::outsideFrame(const QImage &image, int width, QColor color)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->borderColor(Magick::ColorRGB(color.redF(), color.greenF(), color.blueF()));
    magickImage->border(Magick::Geometry(width,width));

    QImage modifiedImage = d->toQtImage(magickImage);
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::deSpeckle(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->despeckle();

    QImage modifiedImage = restoreAlpha(image, d->toQtImage(magickImage));
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::negative(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->negate(false);

    QImage modifiedImage = restoreAlpha(image, d->toQtImage(magickImage));
    delete magickImage;

    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::autoLevels(const QImage &image)
{
    return d->equalize(image);
}

namespace {

// Separable box blur of one plane, edge-clamped, using a sliding
// window so the cost is O(width * height) regardless of radius.
// radius <= 0 leaves the plane unchanged.
void boxBlurPlane(QVector<double> &plane, int width, int height, int radius)
{
    if (radius <= 0 || width <= 0 || height <= 0)
        return;
    const double window = 2.0 * radius + 1.0;
    QVector<double> tmp(plane.size());

    // Horizontal pass.
    for (int y = 0; y < height; ++y) {
        const int row = y * width;
        double sum = 0.0;
        for (int i = -radius; i <= radius; ++i)
            sum += plane[row + qBound(0, i, width - 1)];
        for (int x = 0; x < width; ++x) {
            tmp[row + x] = sum / window;
            sum -= plane[row + qBound(0, x - radius, width - 1)];
            sum += plane[row + qBound(0, x + radius + 1, width - 1)];
        }
    }
    // Vertical pass.
    for (int x = 0; x < width; ++x) {
        double sum = 0.0;
        for (int i = -radius; i <= radius; ++i)
            sum += tmp[qBound(0, i, height - 1) * width + x];
        for (int y = 0; y < height; ++y) {
            plane[y * width + x] = sum / window;
            sum -= tmp[qBound(0, y - radius, height - 1) * width + x];
            sum += tmp[qBound(0, y + radius + 1, height - 1) * width + x];
        }
    }
}

} // namespace

QImage FilterManager::applyShadowsHighlights(const QImage &image, int shadows,
                                             int highlights, int radius)
{
    shadows = qBound(0, shadows, 100);
    highlights = qBound(0, highlights, 100);
    radius = qBound(0, radius, 100);
    if (image.isNull() || (shadows == 0 && highlights == 0))
        return image; // Identity: exact no-op, no format round-trip.

    const double shadowAmount = shadows / 100.0;
    const double highlightAmount = highlights / 100.0;
    // Maximum luminance shift at full amount. 0.30 keeps the
    // uniform-image tone curve monotonic: with the masks below the
    // curve is L + k * s * (1 - L)^3 - k * h * L^3, whose derivative
    // stays >= 1 - 3k = 0.1 for s, h <= 1.
    const double kStrength = 0.30;

    const bool hasAlpha = image.hasAlphaChannel();
    QImage result = image.convertToFormat(QImage::Format_ARGB32_Premultiplied);
    const int width = result.width();
    const int height = result.height();

    // First pass: straight (unpremultiplied) colours and tonal masks
    // from Rec. 709 luminance L in 0..1:
    //   shadow mask    = (1 - L)^2   (1 in black, 0 in white)
    //   highlight mask = L^2         (0 in black, 1 in white)
    // Masks are stored alpha-weighted so fully transparent pixels
    // (whose colour is undefined) do not leak into the blur; dividing
    // by the blurred weight below renormalises them.
    struct StraightPixel { int r, g, b, a; double luminance; };
    QVector<StraightPixel> pixels(width * height);
    QVector<double> shadowMask(width * height);
    QVector<double> highlightMask(width * height);
    QVector<double> weight(width * height);

    for (int y = 0; y < height; ++y) {
        const QRgb *line = reinterpret_cast<const QRgb *>(result.constScanLine(y));
        for (int x = 0; x < width; ++x) {
            const int index = y * width + x;
            const QRgb pixel = line[x];
            const int a = qAlpha(pixel);
            if (a == 0) {
                pixels[index] = {0, 0, 0, 0, 0.0};
                shadowMask[index] = 0.0;
                highlightMask[index] = 0.0;
                weight[index] = 0.0;
                continue;
            }
            int r = qRed(pixel);
            int g = qGreen(pixel);
            int b = qBlue(pixel);
            if (a != 255) {
                r = qMin(255, (r * 255 + a / 2) / a);
                g = qMin(255, (g * 255 + a / 2) / a);
                b = qMin(255, (b * 255 + a / 2) / a);
            }
            const double luminance =
                (0.2126 * r + 0.7152 * g + 0.0722 * b) / 255.0;
            const double w = a / 255.0;
            const double shadow = 1.0 - luminance;
            pixels[index] = {r, g, b, a, luminance};
            shadowMask[index] = shadow * shadow * w;
            highlightMask[index] = luminance * luminance * w;
            weight[index] = w;
        }
    }

    // Blur the masks so the adjustment varies smoothly across tonal
    // edges instead of switching per pixel. A larger radius softens
    // the transition further but can show a mild halo next to strong
    // edges (the usual Shadows/Highlights trade-off).
    boxBlurPlane(shadowMask, width, height, radius);
    boxBlurPlane(highlightMask, width, height, radius);
    boxBlurPlane(weight, width, height, radius);

    // Second pass: target luminance
    //   L' = clamp(L + k * s * shadowMask * (1 - L)
    //                - k * h * highlightMask * L, 0, 1)
    // applied as one scale factor (L' / L) to all three channels, so
    // channel ratios -- and therefore hue -- are preserved. The factor
    // is capped so the strongest channel cannot clip past 255, which
    // would shift hue for saturated colours. Pure black (L == 0) has
    // no detail to lift and stays black.
    for (int y = 0; y < height; ++y) {
        QRgb *line = reinterpret_cast<QRgb *>(result.scanLine(y));
        for (int x = 0; x < width; ++x) {
            const int index = y * width + x;
            const StraightPixel &p = pixels[index];
            if (p.a == 0) {
                line[x] = qRgba(0, 0, 0, 0);
                continue;
            }
            const double denom = weight[index];
            const double shadowM = denom > 1e-9 ? shadowMask[index] / denom : 0.0;
            const double highlightM = denom > 1e-9 ? highlightMask[index] / denom : 0.0;
            const double delta = kStrength * shadowAmount * shadowM * (1.0 - p.luminance)
                               - kStrength * highlightAmount * highlightM * p.luminance;
            const double target = qBound(0.0, p.luminance + delta, 1.0);

            int r = p.r;
            int g = p.g;
            int b = p.b;
            if (p.luminance > 1e-9) {
                double factor = target / p.luminance;
                const int strongest = qMax(r, qMax(g, b));
                if (factor > 1.0 && strongest > 0)
                    factor = qMin(factor, 255.0 / strongest);
                r = qBound(0, qRound(r * factor), 255);
                g = qBound(0, qRound(g * factor), 255);
                b = qBound(0, qRound(b * factor), 255);
            }
            if (p.a != 255) {
                r = (r * p.a + 127) / 255;
                g = (g * p.a + 127) / 255;
                b = (b * p.a + 127) / 255;
            }
            line[x] = qRgba(r, g, b, p.a);
        }
    }

    if (!hasAlpha)
        result = result.convertToFormat(QImage::Format_RGB32);
    return result;
}

QImage FilterManager::autoContrast(const QImage &image)
{
    return d->normalize(image);
}

// Marks the pixels of a 32-bit image which match the colour at pos, either
// everywhere in the image or only those connected to pos
static QVector<char> matchMask(const QImage &img, const QPoint &pos, int tolerance, bool everywhere)
{
    const int w = img.width();
    const int h = img.height();
    auto pixelAt = [&](int x, int y) {
        return reinterpret_cast<const QRgb *>(img.constScanLine(y))[x];
    };
    const QRgb target = pixelAt(pos.x(), pos.y());

    // Tolerance is a percentage, applied as an RGBA distance from the clicked colour
    const double maxDist = qBound(0, tolerance, 100) / 100.0 * 255.0;
    const double maxDist2 = maxDist * maxDist;
    auto matches = [&](QRgb px) {
        const int dr = qRed(px) - qRed(target);
        const int dg = qGreen(px) - qGreen(target);
        const int db = qBlue(px) - qBlue(target);
        const int da = qAlpha(px) - qAlpha(target);
        return dr * dr + dg * dg + db * db + da * da <= maxDist2;
    };

    QVector<char> mask(w * h, 0);
    if (everywhere) {
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x)
                if (matches(pixelAt(x, y)))
                    mask[y * w + x] = 1;
        }
    } else {
        QVector<int> stack;
        stack.append(pos.y() * w + pos.x());
        mask[pos.y() * w + pos.x()] = 1;
        while (!stack.isEmpty()) {
            const int idx = stack.takeLast();
            const int x = idx % w;
            const int y = idx / w;
            const int neighbours[4][2] = {{x - 1, y}, {x + 1, y}, {x, y - 1}, {x, y + 1}};
            for (const auto &n : neighbours) {
                const int nx = n[0], ny = n[1];
                if (nx < 0 || nx >= w || ny < 0 || ny >= h)
                    continue;
                const int nidx = ny * w + nx;
                if (!mask[nidx] && matches(pixelAt(nx, ny))) {
                    mask[nidx] = 1;
                    stack.append(nidx);
                }
            }
        }
    }

    return mask;
}

QImage FilterManager::floodFill(const QImage &image, const QPoint &pos, const QColor &color, int tolerance)
{
    if (image.isNull() || !image.rect().contains(pos))
        return image;

    // Premultiplied, so that all fully transparent pixels compare as equal
    const QVector<char> mask = matchMask(image.convertToFormat(QImage::Format_ARGB32_Premultiplied), pos, tolerance, false);

    QImage result = image.convertToFormat(image.hasAlphaChannel() ? QImage::Format_ARGB32 : QImage::Format_RGB32);
    const QRgb src = qPremultiply(color.rgba());
    const int inverse = 255 - qAlpha(src);
    for (int y = 0; y < result.height(); ++y) {
        QRgb *line = reinterpret_cast<QRgb *>(result.scanLine(y));
        for (int x = 0; x < result.width(); ++x) {
            if (!mask[y * result.width() + x])
                continue;
            // Blend the fill colour over the pixel according to its opacity
            const QRgb dst = qPremultiply(line[x]);
            line[x] = qUnpremultiply(qRgba(qRed(src) + (qRed(dst) * inverse + 127) / 255,
                                           qGreen(src) + (qGreen(dst) * inverse + 127) / 255,
                                           qBlue(src) + (qBlue(dst) * inverse + 127) / 255,
                                           qAlpha(src) + (qAlpha(dst) * inverse + 127) / 255));
        }
    }

    return result;
}

QPolygon FilterManager::selectArea(const QImage &image, const QPoint &pos, int tolerance, bool color)
{
    // Magic-wand selection as mask + boundary contour.
    //
    // The previous implementation flood-filled to black with ImageMagick
    // and then scanned each row for black pixels, but its `marked` flag
    // was never set, so it only ever recorded the leftmost black pixel
    // of each row (then the rightmost, bottom-up, reading one row/column
    // past the image). That outline is only the selection for row-convex
    // shapes: concave notches, holes and disjoint same-colour regions
    // were all filled in, pre-existing black pixels counted as selected,
    // and the global-colour pass matched the target colour exactly,
    // ignoring tolerance.
    //
    // This version builds an explicit pixel mask in plain QImage terms
    // (no Magick round-trip, no sentinel colour to collide with), then
    // traces the mask boundary on the pixel-corner grid, so the returned
    // polygon's interior is exactly the union of the selected pixel
    // squares. A single QPolygon is the contract every consumer uses
    // (PaintWidget outline, QPainterPath clip in copy/crop/filter/fill,
    // PointerTool::containsPoint); holes and disjoint regions therefore
    // become extra boundary loops joined to the first loop by a
    // degenerate bridge segment traversed once in each direction. Under
    // the odd-even fill rule those consumers use, the bridge cancels and
    // the filled region is still exactly the mask (verified against a
    // prototype of this algorithm on random masks); the only artifact is
    // that the dashed outline also strokes the bridge line. For the
    // common single-region, hole-free case there is no bridge at all.
    //
    // Vertices are pixel corners, so boundingRect() extends one pixel
    // past the rightmost/bottommost selected pixel, unlike the old
    // pixel-centre points; copy/crop therefore include one extra
    // transparent row/column at that edge, while clipping now covers
    // the full selected pixels instead of cutting their outer half.
    // (A plain rectangle is excepted below, using inclusive corners.)
    if (image.isNull() || !image.rect().contains(pos))
        return QPolygon();

    const QImage img = image.convertToFormat(QImage::Format_ARGB32);
    const int w = img.width();
    const int h = img.height();
    const QVector<char> mask = matchMask(img, pos, tolerance, color);

    auto selected = [&](int x, int y) {
        return x >= 0 && x < w && y >= 0 && y < h && mask[y * w + x];
    };

    // Trace the mask boundary along pixel corners, keeping the selection on the right of each edge
    const int vw = w + 1;
    QHash<int, QVector<int>> outgoing;
    QVector<int> starts;
    auto addEdge = [&](int x1, int y1, int x2, int y2) {
        const int from = y1 * vw + x1;
        outgoing[from].append(y2 * vw + x2);
        starts.append(from);
    };
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            if (!selected(x, y))
                continue;
            if (!selected(x, y - 1)) addEdge(x, y, x + 1, y);
            if (!selected(x + 1, y)) addEdge(x + 1, y, x + 1, y + 1);
            if (!selected(x, y + 1)) addEdge(x + 1, y + 1, x, y + 1);
            if (!selected(x - 1, y)) addEdge(x, y + 1, x, y);
        }
    }

    QPolygon polygon;
    int loopCount = 0;
    // Walking starts once is linear; repeatedly asking the shrinking hash for begin() is not
    for (const int start : std::as_const(starts)) {
        if (!outgoing.contains(start))
            continue;

        QPolygon loop;
        int cur = start;
        do {
            loop.append(QPoint(cur % vw, cur / vw));
            QVector<int> &edges = outgoing[cur];
            const int next = edges.takeLast();
            if (edges.isEmpty())
                outgoing.remove(cur);
            cur = next;
        } while (cur != start);

        // Drop collinear vertices
        if (loop.size() > 2) {
            QPolygon simplified;
            for (int i = 0; i < loop.size(); ++i) {
                const QPoint prev = loop[(i + loop.size() - 1) % loop.size()];
                const QPoint here = loop[i];
                const QPoint next = loop[(i + 1) % loop.size()];
                if (here - prev != next - here)
                    simplified.append(here);
            }
            if (simplified.size() >= 3)
                loop = simplified;
        }

        ++loopCount;
        if (polygon.isEmpty()) {
            polygon = loop;
        } else {
            // Join holes and separate regions with a bridge walked both ways,
            // which cancels out under the odd-even fill rule
            const QPoint anchor = polygon.first();
            int nearest = 0;
            int nearestDist = INT_MAX;
            for (int i = 0; i < loop.size(); ++i) {
                const QPoint delta = loop[i] - anchor;
                const int dist = delta.x() * delta.x() + delta.y() * delta.y();
                if (dist < nearestDist) {
                    nearestDist = dist;
                    nearest = i;
                }
            }
            polygon.append(anchor);
            for (int i = 0; i < loop.size(); ++i)
                polygon.append(loop[(nearest + i) % loop.size()]);
            polygon.append(loop[nearest]);
            polygon.append(anchor);
        }
    }

    // A plain rectangle uses the same inclusive corners as the Rectangle tool,
    // so that copy and crop take exactly the selected pixels
    if (loopCount == 1 && polygon.size() == 4) {
        const QRect bounds = polygon.boundingRect();
        return QPolygon(QRect(bounds.topLeft(), bounds.bottomRight() - QPoint(1, 1)));
    }

    return polygon;
}

QImage FilterManager::floodFillOpacity(const QImage &image, const QColor &color, int tolerance)
{
    if (image.isNull())
        return image;

    // Make every pixel whose RGB is within tolerance of the chosen
    // colour transparent. The previous Magick version seeded a flood
    // fill from every matching pixel (so the net effect was already
    // global, not one contiguous region), required an exact colour
    // match despite setting colorFuzz, and compared alpha against a
    // value the target colour never has. Matching here ignores the
    // pixel's alpha, as the seed selection should.
    QImage result = image.convertToFormat(QImage::Format_ARGB32);
    const int fuzz = qRound(qBound(0, tolerance, 100) / 100.0 * 255.0);
    const int tr = color.red(), tg = color.green(), tb = color.blue();
    for (int y = 0; y < result.height(); ++y) {
        QRgb *line = reinterpret_cast<QRgb *>(result.scanLine(y));
        for (int x = 0; x < result.width(); ++x) {
            const QRgb pixel = line[x];
            if (qAbs(qRed(pixel) - tr) <= fuzz &&
                qAbs(qGreen(pixel) - tg) <= fuzz &&
                qAbs(qBlue(pixel) - tb) <= fuzz) {
                line[x] = qRgba(qRed(pixel), qGreen(pixel), qBlue(pixel), 0);
            }
        }
    }
    return result;
}

QImage FilterManager::pixelate(const QImage &image)
{
    if (image.isNull())
        return image;
    const int blockSize = 12;
    // Smooth downscale averages each block; FastTransformation just
    // sampled one pixel per block. Upscale stays Fast so blocks are sharp.
    QImage small = image.scaled(
        qMax(1, image.width() / blockSize),
        qMax(1, image.height() / blockSize),
        Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    return canonicalFormat(small.scaled(image.width(), image.height(),
                        Qt::IgnoreAspectRatio, Qt::FastTransformation));
}

QImage FilterManager::vignette(const QImage &image)
{
    if (image.isNull())
        return image;
    QImage result = image.convertToFormat(QImage::Format_ARGB32);
    QPainter painter(&result);
    painter.setCompositionMode(QPainter::CompositionMode_SourceAtop);
    QRadialGradient gradient(QPointF(result.width() / 2.0, result.height() / 2.0),
                             qMin(result.width(), result.height()) * 0.7);
    gradient.setColorAt(0.0, QColor(0, 0, 0, 0));
    gradient.setColorAt(1.0, QColor(0, 0, 0, 200));
    painter.fillRect(result.rect(), gradient);
    return canonicalFormat(result);
}

QImage FilterManager::posterize(const QImage &image)
{
    if (image.isNull())
        return image;
    QImage result = image.convertToFormat(QImage::Format_ARGB32);
    const int levels = 4;
    const float step = 255.0f / (levels - 1);
    for (int y = 0; y < result.height(); ++y) {
        QRgb *line = reinterpret_cast<QRgb *>(result.scanLine(y));
        for (int x = 0; x < result.width(); ++x) {
            QRgb px = line[x];
            int r = qBound(0, qRound(qRound(qRed(px)   / step) * step), 255);
            int g = qBound(0, qRound(qRound(qGreen(px) / step) * step), 255);
            int b = qBound(0, qRound(qRound(qBlue(px)  / step) * step), 255);
            line[x] = qRgba(r, g, b, qAlpha(px));
        }
    }
    return canonicalFormat(result);
}

QImage FilterManager::pixelScatter(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    magickImage->spread(5);
    QImage modifiedImage = d->toQtImage(magickImage);
    delete magickImage;
    return modifiedImage.isNull() ? image : modifiedImage;
}

QImage FilterManager::sketch(const QImage &image)
{
    Magick::Image *magickImage = d->fromQtImage(image);
    if (!magickImage)
        return image;
    QScopedPointer<Magick::Image> savedAlpha(d->saveAlpha(magickImage, image));
    magickImage->edge(1.0);
    magickImage->negate();
    // negate() also inverts alpha; restore the original opacity.
    d->restoreSavedAlpha(magickImage, savedAlpha.data());
    QImage modifiedImage = d->toQtImage(magickImage);
    delete magickImage;
    return modifiedImage.isNull() ? image : modifiedImage;
}

FilterManager::FilterManager()
    : d(new FilterManagerPrivate)
{
    Magick::InitializeMagick(qApp->applicationDirPath().toLocal8Bit());
}
