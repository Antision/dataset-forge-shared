#ifndef IMAGEIO_HEIFPLUGIN_H
#define IMAGEIO_HEIFPLUGIN_H

#include <QImageIOHandler>
#include <QImageIOPlugin>

/*
 * Qt image format plugin for HEIC/HEIF. Built statically into the host
 * executable via Q_IMPORT_PLUGIN(HeifImagePlugin); no separate plugin DLL or
 * system HEIF codec needs to be installed.
 */
class HeifImageIOHandler : public QImageIOHandler
{
public:
    explicit HeifImageIOHandler(QIODevice *device);

    bool canRead() const override;
    bool read(QImage *image) override;
    bool supportsOption(ImageOption option) const override;
    QVariant option(ImageOption option) const override;
    void setOption(ImageOption option, const QVariant &value) override;

private:
    QByteArray deviceData() const;
    mutable QByteArray m_data;
    mutable QSize m_size;
    mutable bool m_sizeResolved = false;
    QSize m_scaledSize;
};

class HeifImagePlugin : public QImageIOPlugin
{
    Q_OBJECT
    Q_PLUGIN_METADATA(IID QImageIOHandlerFactoryInterface_iid FILE "qheif.json")
public:
    Capabilities capabilities(QIODevice *device, const QByteArray &format) const override;
    QImageIOHandler *create(QIODevice *device,
                            const QByteArray &format = QByteArray()) const override;

    static QStringList keys();
};

#endif // IMAGEIO_HEIFPLUGIN_H
