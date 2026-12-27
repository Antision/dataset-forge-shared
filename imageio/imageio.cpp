#include "imageio.h"
#include "heifimage.h"

#include <QFile>

namespace imageio {

void configureReader(QImageReader &reader, const QString &path)
{
    /*
     * 放开 Qt 的像素分配上限(默认 256 MiB,按 4 字节/像素估算原始尺寸)。
     * 高分辨率扫描/拼图(例如 9921x14031 的灰度 PNG)仅估算值就 ~557 MiB,
     * 会在 QImageReader::read() 里直接报 "Unable to read image data",
     * 即使调用方已经 setScaledSize()。本地离线图库不存在不可信输入,
     * 这里设为 0(不限制);能解码的图本来就要占这么多内存。
     */
    QImageReader::setAllocationLimit(0);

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
