#ifndef IMAGEIO_IMAGEIO_H
#define IMAGEIO_IMAGEIO_H

#include <QImage>
#include <QImageReader>
#include <QSize>
#include <QString>

/*
 * Content-aware QImageReader helper.
 *
 * Qt selects an image plugin by file extension, so HEIC bytes saved under a
 * .jpg name (common with Xiaohongshu / iPhone exports) are handed to qjpeg and
 * fail. configureReader() peeks at the ISO-BMFF header and forces the "heic"
 * format on an already-constructed reader whenever the content is HEIC,
 * regardless of the extension. Non-HEIC files are left untouched.
 */
namespace imageio {

void configureReader(QImageReader &reader, const QString &path);
QImage readImage(const QString &path, const QSize &scaledSize = QSize());

} // namespace imageio

#endif // IMAGEIO_IMAGEIO_H
