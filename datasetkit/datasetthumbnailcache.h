#ifndef DATASETTHUMBNAILCACHE_H
#define DATASETTHUMBNAILCACHE_H

/**
 * @file datasetthumbnailcache.h
 * @brief Asynchronous grid thumbnails (DS-03) with a bounded memory cache.
 *
 * Decoding runs on the shared task pool; `thumbnail()` never blocks. The first
 * call for a picture returns a null image and schedules a decode; `ready()` is
 * emitted on the GUI thread afterwards, and the model repaints that one row.
 *
 * The cache key contains the requested size: changing the size slider starts
 * with a cold cache (a 64px thumbnail upscaled to 320px would look broken), and
 * old entries are evicted by cost instead of by image count.
 */

// tqe's pch defines `new` as DEBUG_NEW for leak tracking; QCache uses placement
// new internally and the macro turns it into a syntax error. Same rule as
// deduppch.h (see TASKS 17).
#ifdef new
#  undef new
#endif

#include <QCache>
#include <QHash>
#include <QImage>
#include <QObject>
#include <QSet>
#include <QString>

namespace datasetkit {

class DatasetThumbnailCache : public QObject
{
    Q_OBJECT
public:
    explicit DatasetThumbnailCache(QObject* parent = nullptr);
    ~DatasetThumbnailCache() override;

    /// Cached thumbnail, or a null image while the decode is queued/running.
    QImage thumbnail(const QString& path, int size);

    void setCacheLimitMb(int megabytes);
    void clear();
    /// Test hook: how many decodes are still queued.
    int pendingCount() const { return m_pending.size(); }

signals:
    /// One thumbnail finished (or failed); `path`/`size` identify the request.
    void ready(const QString& path, int size);

private:
    void request(const QString& path, int size);

    QCache<QString, QImage> m_cache;
    /// cache key -> generation; a stale completion must not win.
    QHash<QString, quint64> m_pending;
    /// Keys that failed to decode; retrying them on every paint is pointless.
    QSet<QString> m_failed;
    quint64 m_generation = 0;
};

} // namespace datasetkit

#endif // DATASETTHUMBNAILCACHE_H
