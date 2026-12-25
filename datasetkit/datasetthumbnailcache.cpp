#include "datasetthumbnailcache.h"

#include "task_runner.h"
#include "imageio.h"

#include <QImageReader>
#include <QMetaObject>
#include <QPointer>

namespace datasetkit {

namespace {

QString cacheKey(const QString& path, int size)
{
    return path + QLatin1Char('|') + QString::number(size);
}

QImage decodeThumbnail(const QString& path, int size)
{
    QImageReader reader(path);
    imageio::configureReader(reader, path);
    reader.setAutoTransform(true);
    const QSize original = reader.size();
    if (original.isValid() && (original.width() > size || original.height() > size)) {
        QSize scaled = original.scaled(size, size, Qt::KeepAspectRatio);
        if (scaled.isEmpty())
            scaled = QSize(1, 1);
        reader.setScaledSize(scaled);
    }
    QImage image = reader.read();
    if (image.isNull())
        return QImage();
    if (image.width() > size || image.height() > size)
        image = image.scaled(size, size, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    return image;
}

} // namespace

DatasetThumbnailCache::DatasetThumbnailCache(QObject* parent)
    : QObject(parent)
{
    m_cache.setMaxCost(64 * 1024);         // cost is KB
}

DatasetThumbnailCache::~DatasetThumbnailCache() = default;

void DatasetThumbnailCache::setCacheLimitMb(int megabytes)
{
    m_cache.setMaxCost(qMax(1, megabytes) * 1024);
}

void DatasetThumbnailCache::clear()
{
    m_cache.clear();
    // Bump the generation: completions already in flight belong to the old set.
    ++m_generation;
    m_pending.clear();
    m_failed.clear();
}

QImage DatasetThumbnailCache::thumbnail(const QString& path, int size)
{
    const QString key = cacheKey(path, size);
    if (QImage* cached = m_cache.object(key))
        return *cached;
    if (m_failed.contains(key))
        return QImage();
    if (!m_pending.contains(key))
        request(path, size);
    return QImage();
}

void DatasetThumbnailCache::request(const QString& path, int size)
{
    const QString key = cacheKey(path, size);
    const quint64 generation = ++m_generation;
    m_pending.insert(key, generation);

    QPointer<DatasetThumbnailCache> self(this);
    teDetachTask("dataset-thumbnail", [self, path, size, key, generation]() {
        const QImage image = decodeThumbnail(path, size);
        if (!self)
            return;
        QMetaObject::invokeMethod(self, [self, path, size, key, generation, image]() {
            if (!self)
                return;
            const auto it = self->m_pending.constFind(key);
            if (it == self->m_pending.constEnd() || it.value() != generation)
                return;                    // cleared or superseded
            self->m_pending.remove(key);
            if (image.isNull())
                self->m_failed.insert(key);
            else
                self->m_cache.insert(key, new QImage(image),
                                     qMax(1, int(image.sizeInBytes() / 1024)));
            emit self->ready(path, size);
        }, Qt::QueuedConnection);
    });
}

} // namespace datasetkit
