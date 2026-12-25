#include "imageio.h"
#include "heifimage.h"

#include <QFile>

namespace imageio {

void configureReader(QImageReader &reader, const QString &path)
{
    const QByteArray current = reader.format().toLower();
    if (current == "heic" || current == "heif")
        return;   // caller already selected the HEIF plugin

    QByteArray head;
    QFile f(path);
    if (f.open(QIODevice::ReadOnly)) {
        head = f.read(64);
        f.close();
    }
    if (isHeifHeader(head))
        reader.setFormat(QByteArrayLiteral("heic"));
}

QImage readImage(const QString &path, const QSize &scaledSize)
{
    QImageReader reader(path);
    configureReader(reader, path);
    reader.setAutoTransform(true);
    if (scaledSize.isValid() && scaledSize.width() > 0 && scaledSize.height() > 0) {
        const QSize orig = reader.size();
        if (orig.isValid() && (orig.width() > scaledSize.width() || orig.height() > scaledSize.height())) {
            QSize target = orig;
            target.scale(scaledSize, Qt::KeepAspectRatio);
            reader.setScaledSize(target);
        }
    }
    return reader.read();
}

} // namespace imageio
