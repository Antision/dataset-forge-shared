#include "heifplugin.h"
#include "heifimage.h"

#include <QIODevice>

namespace {

bool isHeifFormatName(const QByteArray &format)
{
    const QByteArray f = format.toLower();
    return f == "heic" || f == "heif";
}

} // namespace

HeifImageIOHandler::HeifImageIOHandler(QIODevice *device)
{
    setDevice(device);
}

QByteArray HeifImageIOHandler::deviceData() const
{
    if (!m_data.isEmpty()) return m_data;
    QIODevice *dev = device();
    if (!dev) return QByteArray();
    if (dev->isSequential()) {
        m_data = dev->readAll();
    } else {
        if (dev->pos() != 0 && !dev->seek(0)) return QByteArray();
        m_data = dev->readAll();
    }
    return m_data;
}

bool HeifImageIOHandler::canRead() const
{
    QIODevice *dev = device();
    if (!dev) return false;
    QByteArray head;
    if (dev->isSequential()) {
        head = dev->peek(64);
    } else {
        const qint64 pos = dev->pos();
        if (!dev->seek(0)) return false;
        head = dev->read(64);
        dev->seek(pos);
    }
    return imageio::isHeifHeader(head);
}

bool HeifImageIOHandler::read(QImage *image)
{
    if (!image) return false;
    const QImage img = imageio::decodeHeif(deviceData(), m_scaledSize);
    if (img.isNull()) return false;
    *image = img;
    return true;
}

bool HeifImageIOHandler::supportsOption(ImageOption option) const
{
    return option == Size || option == ScaledSize || option == ImageTransformation;
}

QVariant HeifImageIOHandler::option(ImageOption option) const
{
    switch (option) {
    case Size:
        if (!m_sizeResolved) {
            m_size = imageio::heifImageSize(deviceData());
            m_sizeResolved = true;
        }
        return m_size;
    case ScaledSize:
        return m_scaledSize;
    case ImageTransformation:
        // libheif already applies irot/imir/clap to the decoded pixels, so
        // there is no additional transformation for QImageReader to apply.
        return QVariant::fromValue(int(QImageIOHandler::TransformationNone));
    default:
        return QVariant();
    }
}

void HeifImageIOHandler::setOption(ImageOption option, const QVariant &value)
{
    if (option == ScaledSize)
        m_scaledSize = value.toSize();
}

QStringList HeifImagePlugin::keys()
{
    return { QStringLiteral("heic"), QStringLiteral("heif") };
}

HeifImagePlugin::Capabilities HeifImagePlugin::capabilities(QIODevice *device,
                                                            const QByteArray &format) const
{
    // An explicit format (configureReader / file extension) is validated by
    // the handler's canRead(); probing here would read the device twice.
    if (!format.isEmpty())
        return isHeifFormatName(format) ? Capability::CanRead : Capabilities();
    if (!device || !device->isReadable()) return Capabilities();
    QByteArray head;
    if (device->isSequential()) {
        head = device->peek(64);
    } else {
        const qint64 pos = device->pos();
        if (!device->seek(0)) return Capabilities();
        head = device->read(64);
        device->seek(pos);
    }
    return imageio::isHeifHeader(head) ? Capability::CanRead : Capabilities();
}

QImageIOHandler *HeifImagePlugin::create(QIODevice *device, const QByteArray &format) const
{
    if (!format.isEmpty() && !isHeifFormatName(format))
        return nullptr;
    return new HeifImageIOHandler(device);
}
