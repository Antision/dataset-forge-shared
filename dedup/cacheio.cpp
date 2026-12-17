#include "cacheio.h"
#include "dedupenv.h"

#include <QDataStream>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QFileInfo>

using namespace cacheio;

namespace {

constexpr quint32 kMagic     = 0x54534331; // 'TSC1'
/*
 * v4: ORB is changed to "long side 1024 / 800 features / with key point coordinates", and additional key points are saved.
 * The criterion was also changed from "descriptor hit rate" to "number of geometric check points", and the features must be recalculated.
 * Therefore, the records of v1~v3 will not be recognized (if the version does not match, the cache will be empty and rewritten by scanning).
 *
 * v5 (obsolete): Two more double (visualDetail / noise) were written at the end of each record.
 * 792/792 entries in the measured inventory cache are all -1 - these two values ​​are never calculated during the scanning phase, and the sidebar is calculated
 * The result is not written back and is equal to a pure 16-byte dead weight. Overall removal: write-back fixed v4,
 * Only those 16 bytes are skipped when reading, so there is no need to rescan the v5 cache.
 */
constexpr quint16 kVersion   = 4;
/*
 * The oldest version that can be read. v4 has exactly the same characteristics as ORB of v5. The only difference is the discarded tail section.
 * So v5 is still "readable" - otherwise all upgraded directories will have to be scanned again.
 */
constexpr quint16 kOldestReadableVersion = 4;
/* The upper version limit of the record with a 16-byte discarded trailer at the end (only skipped, not parsed) */
constexpr quint16 kSkipTailVersion = 5;

/* Partial results log */
constexpr quint32 kPartMagic   = 0x54535031; // 'TSP1'
constexpr quint16 kPartVersion = 3;          // v3: payload is isomorphic to tscch v4
/* The upper limit of a single payload: it only protects against bad files. A normal record does not exceed a few hundred KB. */
constexpr quint32 kMaxPartPayload = 128u * 1024u * 1024u;

/*
 * Temporary cache directory (partial results + incomplete mark).
 * The main window will use the temp path in the settings to adjust setWorkCacheDir(); if not, use <program directory>/cache/scan.
 * It is only written once by the UI thread when starting/changing settings, and read-only by the scanning thread - use mutex to cover the situation where these two opportunities overlap.
 */
QString        g_workCacheDir;
QMutex         g_workCacheDirMutex;

QString resolveWorkCacheDir(const QString &preferredTempDir)
{
    return dedupenv::cacheSubDir(preferredTempDir, QStringLiteral("scan"));
}

inline QString normalizedRelativePath(const QString &rootFolder, const QString &filePath)
{
    QDir root(rootFolder);
    QString rel = root.relativeFilePath(filePath);
    rel.replace('\\', '/');
    rel = QDir::cleanPath(rel);
    if (rel.isEmpty() || rel == QLatin1String("."))
        rel = QFileInfo(filePath).fileName();
    if (!rel.startsWith(QLatin1String("./")) && !rel.startsWith(QLatin1String("../")))
        rel.prepend(QLatin1String("./"));
    return rel;
}

inline QString resolveRelativePath(const QString &rootFolder, const QString &rel)
{
    QString cleaned = rel;
    cleaned.replace('\\', '/');
    while (cleaned.startsWith(QLatin1String("./")))
        cleaned.remove(0, 2);
    if (cleaned.isEmpty())
        return QString();
    return QDir::cleanPath(QDir(rootFolder).absoluteFilePath(cleaned));
}

/* Write 0/0/0 for an empty matrix; otherwise write rows/cols/type + row-by-row raw bytes */
bool writeMatBlock(QDataStream &out, const cv::Mat &m)
{
    if (m.empty()) {
        out << static_cast<quint32>(0) << static_cast<quint32>(0)
            << static_cast<quint32>(0);
        return true;
    }
    const quint32 rows = static_cast<quint32>(m.rows);
    const quint32 cols = static_cast<quint32>(m.cols);
    const quint32 type = static_cast<quint32>(m.type());
    out << rows << cols << type;

    /*
     * You cannot use m.isContinuous() to directly write the whole block: cv::Mat. It may be ROI cut out by others.
     * Line-by-line writing is always correct, and is strictly symmetrical with the line-by-line reading below.
     */
    const int rowBytes = m.cols * static_cast<int>(m.elemSize());
    for (quint32 r = 0; r < rows; ++r) {
        const uchar *rowPtr = m.ptr<uchar>(static_cast<int>(r));
        if (out.writeRawData(reinterpret_cast<const char*>(rowPtr), rowBytes) != rowBytes)
            return false;
    }
    return true;
}

/* Symmetrical to writeMatBlock. Deliberately do not trust the size in the file, first do the upper limit check and then allocate. */
bool readMatBlock(QDataStream &in, cv::Mat &m)
{
    quint32 rows = 0, cols = 0, type = 0;
    in >> rows >> cols >> type;
    if (in.status() != QDataStream::Ok) return false;

    constexpr quint32 kMaxDim = 100000u;
    if (rows == 0 || cols == 0) { m = cv::Mat(); return true; }
    if (rows > kMaxDim || cols > kMaxDim || type > 0xFFFFu) return false;

    cv::Mat out(static_cast<int>(rows), static_cast<int>(cols), static_cast<int>(type));
    if (out.empty()) return false;

    const int rowBytes = out.cols * static_cast<int>(out.elemSize());
    for (quint32 r = 0; r < rows; ++r) {
        const int got = in.readRawData(reinterpret_cast<char*>(out.ptr<uchar>(static_cast<int>(r))),
                                       rowBytes);
        if (got != rowBytes) return false;
    }
    m = out;
    return true;
}

bool writeRecord(QDataStream &out, const FileEntry &fe, const QString &rootFolder)
{
    out << normalizedRelativePath(rootFolder, fe.currentPath)
        << static_cast<quint64>(fe.filesize)
        << static_cast<qint64>(fe.modTime)
        << static_cast<quint32>(std::max(0, fe.size.width()))
        << static_cast<quint32>(std::max(0, fe.size.height()))
        << fe.format
        << static_cast<qint32>(fe.quality)
        << static_cast<quint64>(fe.pHash)
        << static_cast<quint64>(fe.dHash)
        << static_cast<qint32>(fe.orbKeypoints);
    out.writeRawData(fe.SHA256, 32);

    // ===== ORB descriptor + key point coordinates (used for geometric verification, must be saved in pairs) =====
    if (!writeMatBlock(out, fe.orbDescriptors))
        return false;
    if (!writeMatBlock(out, fe.orbPoints))
        return false;

    /* There are still 16 bytes at the end of the record of v5 (two double, always -1), which will no longer be output when writing. */
    return out.status() == QDataStream::Ok;
}

/*
 * Skip the 16 bytes of discarded data at the end of the v5 record.
 *
 * This is the **only** tscch version compatible branch in the entire project, and there is only one reason for its existence:
 * Don't let the catalog that has been upgraded to v5 be invalidated and rescanned because v4 is returned.
 * When reading the v4 record, there is no such paragraph and it returns directly.
 */
bool skipRecordTail(QDataStream &in, quint16 version)
{
    if (version < kSkipTailVersion)
        return true;
    return in.skipRawData(16) == 16;
}

bool readRecord(QDataStream &in, const QString &rootFolder, FileEntry &fe, quint16 version)
{
    QString rel;
    quint64 filesize = 0;
    qint64 modTime = 0;
    quint32 w = 0, h = 0;
    QString format;
    qint32 quality = 0;
    quint64 pHash = 0, dHash = 0;
    qint32 orbKeypoints = 0;
    char sha[32]{};

    in >> rel >> filesize >> modTime >> w >> h >> format >> quality >> pHash >> dHash >> orbKeypoints;
    if (in.status() != QDataStream::Ok) return false;
    if (in.readRawData(sha, 32) != 32) return false;

    cv::Mat descriptors, points;
    if (!readMatBlock(in, descriptors)) return false;
    if (!readMatBlock(in, points)) return false;
    if (!skipRecordTail(in, version)) return false;

    // If the type is incorrect, just assume it does not exist: verifyOrbPair will be rejected accordingly, and the wrong data will not be used for matching.
    if (!descriptors.empty() && descriptors.type() != CV_8U) descriptors = cv::Mat();
    if (!points.empty() && points.type() != CV_32F) points = cv::Mat();
    // If the number of lines does not match, it means that the record is broken (or the version should not come in). The coordinates and descriptors cannot correspond one to one, so they are discarded together.
    if (!descriptors.empty() && !points.empty() && points.rows != descriptors.rows) {
        descriptors = cv::Mat();
        points = cv::Mat();
    }

    fe = FileEntry();
    fe.currentPath    = resolveRelativePath(rootFolder, rel);
    if (fe.currentPath.isEmpty()) return false;
    fe.originalPath   = fe.currentPath;
    fe.rootInputFolder = rootFolder;
    fe.filesize       = filesize;
    fe.modTime        = modTime;
    fe.size           = QSize(static_cast<int>(std::min<quint32>(w, 1000000u)),
                              static_cast<int>(std::min<quint32>(h, 1000000u)));
    fe.format         = format;
    fe.quality        = static_cast<int>(quality);
    fe.pHash          = pHash;
    fe.dHash          = dHash;
    fe.orbKeypoints   = static_cast<int>(orbKeypoints);
    fe.orbDescriptors = descriptors;
    fe.orbPoints      = points;
    std::memcpy(fe.SHA256, sha, sizeof(fe.SHA256));
    fe.filename = QFileInfo(fe.currentPath).fileName();
    fe.folder   = QFileInfo(fe.currentPath).absolutePath();
    fe.inDuplicate = false;
    return true;
}

/* Press "Absolute path -> FileEntry" to include the entry into map.
 * Only accept records [located under the directory where tscch is located]: This is exactly the constraint of "do not pollute other people's caches".
 * And it is more accurate than the original judgment of rootInputFolder - when scanning ./b/, the previous layer tscch is written back,
 * The rootInputFolder of those entries is ./b/ rather than the upper directory, but the path is indeed under the upper directory and should be preserved. */
void collectCacheable(const QVector<FileEntry> &entries, const QString &folder,
                      QHash<QString, FileEntry> &inout)
{
    for (const FileEntry &fe : entries) {
        if (fe.currentPath.isEmpty()) continue;
        if (!dedup::isUnderOrEqual(fe.currentPath, folder)) continue;
        FileEntry copy = fe;
        copy.currentPath = QDir::cleanPath(copy.currentPath);
        inout.insert(copy.currentPath, copy);
    }
}

} // namespace

QString cacheio::cacheFilePathForFolder(const QString &folder)
{
    return QDir(folder).filePath(kCacheFileName);
}

QVector<FileEntry> cacheio::loadFileEntryCache(const QString &tscchPath, QString *outError,
                                               CacheMeta *outMeta)
{
    QVector<FileEntry> result;
    if (outMeta) *outMeta = CacheMeta();

    const QFileInfo info(tscchPath);
    if (!info.exists()) {
        if (outError) *outError = QStringLiteral("cache file not found: %1").arg(tscchPath);
        return result;
    }
    if (outMeta) outMeta->exists = true;

    const QString rootFolder = info.absolutePath();

    QFile f(tscchPath);
    if (!f.open(QIODevice::ReadOnly)) {
        if (outError) *outError = QStringLiteral("cannot open cache file: %1").arg(tscchPath);
        return result;
    }

    QDataStream in(&f);
    in.setVersion(QDataStream::Qt_6_0);

    quint32 magic = 0;
    quint16 version = 0;
    quint32 flags = 0;
    quint64 savedAt = 0;
    quint32 count = 0;
    in >> magic >> version >> flags >> savedAt >> count;

    if (in.status() != QDataStream::Ok || magic != kMagic) {
        if (outError) *outError = QStringLiteral("bad cache header: %1").arg(tscchPath);
        return result;
    }
    /*
     * The magic number matches but the version is outside the readable range = Confirm that it is our own file and can be overwritten directly
     * (readable=true is the "allow rewriting" switch. If it is not set, this file will be permanently treated as "unreadable".
     * and never be covered again). None of the records themselves are parsed - other versions of the ORB feature are incompatible with the current criteria.
     *
     * The upper limit is kSkipTailVersion instead of kVersion:v5. There is only one more abandoned tail section.
     * Just skip it, there is no need to rescan the inventory cache.
     */
    if (version < kOldestReadableVersion || version > kSkipTailVersion) {
        if (outError) *outError = QStringLiteral("cache version %1 not in [%2,%3], will be rewritten: %4")
                                      .arg(version).arg(kOldestReadableVersion).arg(kSkipTailVersion).arg(tscchPath);
        if (outMeta) outMeta->savedAt = savedAt;
        if (outMeta) outMeta->readable = true;
        return result;
    }

    if (outMeta) outMeta->savedAt = savedAt;
    if (outMeta) outMeta->readable = true;   // If the header passes the verification, this file can be safely overwritten.

    result.reserve(static_cast<int>(std::min<quint32>(count, 1000000u)));
    QSet<QString> seen;

    for (quint32 i = 0; i < count; ++i) {
        FileEntry fe;
        if (!readRecord(in, rootFolder, fe, version)) {
            if (outError) *outError = QStringLiteral("truncated cache file (record %1/%2): %3")
                                          .arg(i).arg(count).arg(tscchPath);
            break;
        }
        if (seen.contains(fe.currentPath)) continue; // Deduplication (only the first one of the same path is retained)
        seen.insert(fe.currentPath);
        result.push_back(std::move(fe));
    }

    // Update schedule for top-level subdirectories
    if (outMeta) {
        quint32 subCount = 0;
        in >> subCount;
        if (in.status() == QDataStream::Ok && subCount < 1000000u) {
            for (quint32 i = 0; i < subCount; ++i) {
                QString name;
                quint64 ts = 0;
                in >> name >> ts;
                if (in.status() != QDataStream::Ok) break;
                outMeta->subDirUpdatedAt.insert(name, ts);
            }
        }
    }

    f.close();
    return result;
}

int cacheio::writeFileEntryCache(const QString &tscchPath,
                                 const QVector<FileEntry> &entries,
                                 const WriteOptions &options,
                                 QString *outError)
{
    if (tscchPath.isEmpty()) {
        if (outError) *outError = QStringLiteral("empty cache path");
        return -1;
    }

    const QFileInfo info(tscchPath);
    const QString rootFolder = info.absolutePath();
    if (!QDir().mkpath(rootFolder)) {
        if (outError) *outError = QStringLiteral("cannot create folder: %1").arg(rootFolder);
        return -1;
    }

    QHash<QString, FileEntry> merged;
    CacheMeta oldMeta;
    bool hadFile = false;

    // 1) Read in existing records (along with meta information to retain savedAt / subdirectory schedule)
    if (info.exists()) {
        hadFile = true;
        QString err;
        const QVector<FileEntry> old = loadFileEntryCache(tscchPath, &err, &oldMeta);
        if (!oldMeta.readable) {
            /*
             * The file exists, but cannot be read (occupied/damaged/wrong magic number/unrecognized version).
             * At this time, there is only the record of this scan in merged. Once written down, it is equivalent to erasing the entire original content:
             * - When only merging (regular filtering / partial update of upper-level directory), other people's records will be deleted;
             * - When writing authoritatively, the records of those files that "this recalculation failed" will be deleted.
             * So writing is directly rejected.
             */
            if (outError)
                *outError = QStringLiteral("The existing cache cannot be read and overwriting is refused: %1 (%2)")
                                .arg(tscchPath, err);
            return -1;
        }
        collectCacheable(old, rootFolder, merged);
        /*
         * In the existing records, SHA256 is all 0 (old version/truncated) and is directly discarded to avoid contaminating the verification.
         * Only do it on authoritative writes: the merge-only promise is to "do not touch other people's records",
         * The records of all 0 SHA will be forced to be recalculated on the multiplexing side (see scanFolders), and will eventually be overwritten by normal records and will not always be bad.
         */
        if (!options.mergeOnly) {
            for (auto it = merged.begin(); it != merged.end(); ) {
                char zero[32]{};
                if (std::memcmp(it.value().SHA256, zero, 32) == 0)
                    it = merged.erase(it);
                else
                    ++it;
            }
        }
    }

    // 2) New record coverage
    collectCacheable(entries, rootFolder, merged);

    /*
     * 2.5) The record that the caller explicitly requested to delete (the file has been moved, the old record has been claimed by the new location).
     *
     * Place it [after new record overwrite]: If there are new records on the same path this round, the new records will prevail.
     * This step is not affected by mergeOnly - the caller has passed stat and confirmed that the path no longer exists.
     * It's not "not scanned this time". If not deleted, the zombie records will remain in the cache.
     * The next scan will be treated as "lost" and claimed again.
     */
    for (const QString &p : options.dropPaths)
        merged.remove(QDir::cleanPath(p));

    // 3) Delete files that no longer exist on the disk.
    //    - Authoritative writing: The entire scope is scanned this time, and all "file no longer exists" records are cleared;
    //    - Merge only: none is moved by default (when filtering by regular rules, "not scanned" does not mean "does not exist");
    //     But if pruneWithin is given, only records that are confirmed to no longer exist will be cleared in this subtree.
    if (!options.mergeOnly) {
        for (auto it = merged.begin(); it != merged.end(); ) {
            if (!QFileInfo::exists(it.key()))
                it = merged.erase(it);
            else
                ++it;
        }
    } else if (!options.pruneWithin.isEmpty()) {
        for (auto it = merged.begin(); it != merged.end(); ) {
            if (dedup::isUnderOrEqual(it.key(), options.pruneWithin)
                && !QFileInfo::exists(it.key()))
                it = merged.erase(it);
            else
                ++it;
        }
    }

    // 4) Timestamp
    CacheMeta newMeta;
    newMeta.exists = true;
    if (options.mergeOnly) {
        // Partial update: the overall time remains unchanged; only the "piece I am responsible for" is updated
        newMeta.savedAt = hadFile ? oldMeta.savedAt : 0;
        newMeta.subDirUpdatedAt = oldMeta.subDirUpdatedAt;
    } else {
        newMeta.savedAt = static_cast<quint64>(QDateTime::currentMSecsSinceEpoch());
        newMeta.subDirUpdatedAt = oldMeta.subDirUpdatedAt;
    }
    if (!options.touchSubDir.isNull()) {
        newMeta.subDirUpdatedAt.insert(options.touchSubDir, options.touchSubDirMtime);
    }

    // 5) Write out after stable sorting
    QStringList keys = merged.keys();
    std::sort(keys.begin(), keys.end());

    QSaveFile out(tscchPath);
    if (!out.open(QIODevice::WriteOnly)) {
        if (outError) *outError = QStringLiteral("cannot write cache file: %1").arg(tscchPath);
        return -1;
    }

    QDataStream os(&out);
    os.setVersion(QDataStream::Qt_6_0);
    os << kMagic << kVersion << static_cast<quint32>(0)
       << newMeta.savedAt
       << static_cast<quint32>(keys.size());

    int written = 0;
    for (const QString &key : keys) {
        if (writeRecord(os, merged.value(key), rootFolder)) ++written;
    }

    // v3: Top-level subdirectory update schedule
    QStringList subKeys = newMeta.subDirUpdatedAt.keys();
    std::sort(subKeys.begin(), subKeys.end());
    os << static_cast<quint32>(subKeys.size());
    for (const QString &k : subKeys)
        os << k << newMeta.subDirUpdatedAt.value(k);

    if (os.status() != QDataStream::Ok || !out.commit()) {
        if (outError) *outError = QStringLiteral("failed to commit cache file: %1").arg(tscchPath);
        return -1;
    }

    return written;
}

/* ========================= Partial result log (.part) ========================= */

void cacheio::setWorkCacheDir(const QString &preferredTempDir)
{
    const QString dir = resolveWorkCacheDir(preferredTempDir);
    QMutexLocker lock(&g_workCacheDirMutex);
    g_workCacheDir = dir;
}

QString cacheio::workCacheDir()
{
    QMutexLocker lock(&g_workCacheDirMutex);
    if (g_workCacheDir.isEmpty()) {
        /*
         * The default location is also remembered once: writableCacheDir() will actually write a temporary file detection,
         * And scanJournalPath() has to ask once every 128 pictures, so you can't check every time.
         */
        g_workCacheDir = resolveWorkCacheDir(QString());
    }
    return g_workCacheDir;
}

QString cacheio::partialCachePathFor(const QString &tscchPath)
{
    if (tscchPath.isEmpty()) return QString();
    const QString dir = workCacheDir();
    if (dir.isEmpty()) return QString();

    /*
     * All .part are piled in the same temp directory, and the targets are distinguished by name——
     * Using the SHA-1 with the absolute path of the target tscch, the same cache will be calculated the same every time, and it can be matched after restarting.
     */
    const QString key = QDir::cleanPath(QDir::toNativeSeparators(tscchPath)).toLower();
    const QString tag = QString::fromLatin1(
        QCryptographicHash::hash(key.toUtf8(), QCryptographicHash::Sha1).toHex());
    return QDir(dir).filePath(QStringLiteral("part-%1.part").arg(tag));
}

bool cacheio::PartialCacheLog::open(const QString &tscchPath, const QString &rootFolder,
                                    const QString &partPath, QString *outError)
{
    close();
    m_root = QDir::cleanPath(QDir::toNativeSeparators(rootFolder));

    if (partPath.isEmpty() || m_root.isEmpty()) {
        if (outError) *outError = QStringLiteral("empty partial cache path");
        return false;
    }
    if (!QDir().mkpath(QFileInfo(partPath).absolutePath())) {
        if (outError) *outError = QStringLiteral("cannot create folder for %1").arg(partPath);
        return false;
    }

    m_file.setFileName(partPath);
    if (!m_file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (outError) *outError = QStringLiteral("cannot open %1").arg(partPath);
        return false;
    }

    QDataStream os(&m_file);
    os.setVersion(QDataStream::Qt_6_0);
    os << kPartMagic << kPartVersion << m_root
       << QDir::cleanPath(QDir::toNativeSeparators(tscchPath));
    if (os.status() != QDataStream::Ok) {
        m_file.close();
        if (outError) *outError = QStringLiteral("cannot write header: %1").arg(partPath);
        return false;
    }

    m_open = true;
    return true;
}

bool cacheio::PartialCacheLog::append(const FileEntry &fe)
{
    if (!m_open) return false;

    /* A single record is serialized into the memory first: in this way, "it will crash after writing half of it" will only affect this one record and will not write the length field dirty. */
    QByteArray payload;
    {
        QDataStream ps(&payload, QIODevice::WriteOnly);
        ps.setVersion(QDataStream::Qt_6_0);
        if (!writeRecord(ps, fe, m_root))
            return false;
    }

    QDataStream os(&m_file);
    os.setVersion(QDataStream::Qt_6_0);
    os << static_cast<quint32>(payload.size());
    if (os.writeRawData(payload.constData(), payload.size()) != payload.size()) {
        m_open = false;
        return false;
    }
    return true;
}

bool cacheio::PartialCacheLog::flush()
{
    if (!m_open) return false;
    m_file.flush();
    return true;
}

void cacheio::PartialCacheLog::close()
{
    if (m_file.isOpen()) {
        m_file.flush();
        m_file.close();
    }
    m_open = false;
}

QVector<FileEntry> cacheio::readPartialCacheLog(const QString &partPath, QString *outError,
                                               const QString &expectTscch)
{
    QVector<FileEntry> result;

    QFile f(partPath);
    if (!f.open(QIODevice::ReadOnly)) {
        if (outError) *outError = QStringLiteral("cannot open %1").arg(partPath);
        return result;
    }

    QDataStream in(&f);
    in.setVersion(QDataStream::Qt_6_0);

    quint32 magic = 0;
    quint16 version = 0;
    QString root;
    QString partTarget;
    in >> magic >> version >> root;
    if (version >= kPartVersion)
        in >> partTarget;

    /*
     * .part is just a crash checkpoint: the record structure in payload will change with the feature revision like tscch.
     * Therefore, if the version does not match, it will be treated as if it does not exist (rescan will rewrite it), and no compatibility analysis will be performed.
     */
    if (in.status() != QDataStream::Ok || magic != kPartMagic || version != kPartVersion) {
        if (outError) *outError = QStringLiteral("bad partial cache header: %1").arg(partPath);
        return result;
    }
    if (root.isEmpty() || !QDir(root).exists()) {
        if (outError) *outError = QStringLiteral("partial cache folder is gone: %1").arg(root);
        return result;
    }
    if (!expectTscch.isEmpty() && !partTarget.isEmpty()) {
        const QString a = QDir::cleanPath(QDir::toNativeSeparators(expectTscch)).toLower();
        if (a != partTarget.toLower()) {
            if (outError)
                *outError = QStringLiteral("partial cache belongs to another target: %1")
                                .arg(partTarget);
            return result;
        }
    }

    int truncated = 0;
    for (;;) {
        quint32 len = 0;
        in >> len;
        if (in.status() != QDataStream::Ok)
            break;                       // Normal ending, or only half of the last line is written
        if (len == 0 || len > kMaxPartPayload) {
            ++truncated;
            break;                       // The length field is broken and the subsequent ones cannot be aligned anymore.
        }

        QByteArray payload(static_cast<int>(len), '\0');
        if (in.readRawData(payload.data(), static_cast<int>(len)) != static_cast<int>(len)) {
            ++truncated;                 // The one I was writing when I crashed
            break;
        }

        QDataStream ps(payload);
        ps.setVersion(QDataStream::Qt_6_0);
        FileEntry fe;
        if (readRecord(ps, root, fe, version))
            result.push_back(std::move(fe));
        else
            ++truncated;                 // The single item is broken: skip it and continue reading the following.
    }

    if (truncated > 0)
        qWarning() << "[partial cache] dropped" << truncated << "incomplete record(s) in" << partPath;

    return result;
}

int cacheio::mergePartialCacheLog(const QString &tscchPath, QString *outError)
{
    const QString part = partialCachePathFor(tscchPath);
    if (part.isEmpty() || !QFileInfo::exists(part))
        return 0;

    const QVector<FileEntry> entries = readPartialCacheLog(part, outError, tscchPath);
    int written = 0;
    if (!entries.isEmpty()) {
        /*
         * Can only "merge only": This is not a complete scan, records cannot be eliminated, and savedAt cannot be updated to the current
         * (That is equivalent to claiming that "this directory has just been completely scanned", and the pictures that have not been really scanned will be skipped next time).
         */
        WriteOptions wo;
        wo.mergeOnly = true;
        written = writeFileEntryCache(tscchPath, entries, wo, outError);
        if (written < 0)
            return -1;           // Merge failed: keep .part and try again next time
    }

    QFile::remove(part);
    return written;
}

/* ========================= Incomplete scan mark (JSON) ========================= */

QString cacheio::partialCacheTarget(const QString &partPath)
{
    QFile f(partPath);
    if (!f.open(QIODevice::ReadOnly))
        return QString();

    QDataStream in(&f);
    in.setVersion(QDataStream::Qt_6_0);

    quint32 magic = 0;
    quint16 version = 0;
    QString root;
    QString target;
    in >> magic >> version >> root;
    if (version >= kPartVersion)
        in >> target;

    if (in.status() != QDataStream::Ok || magic != kPartMagic)
        return QString();
    return target;
}

int cacheio::sweepOrphanPartialCaches(const QStringList &referenced)
{
    const QString dir = workCacheDir();
    if (dir.isEmpty())
        return 0;

    QSet<QString> keep;
    for (const QString &p : referenced)
        keep.insert(QDir::cleanPath(QDir::toNativeSeparators(p)).toLower());

    int handled = 0;
    const QFileInfoList files = QDir(dir).entryInfoList(
        QStringList{QStringLiteral("part-*.part")}, QDir::Files);
    for (const QFileInfo &fi : files) {
        const QString path = QDir::cleanPath(QDir::toNativeSeparators(fi.absoluteFilePath()));
        if (keep.contains(path.toLower()))
            continue;                       // There are markers pointing to it and it’s up to the user to decide.

        const QString target = partialCacheTarget(path);
        if (target.isEmpty() || !QFileInfo::exists(QFileInfo(target).absolutePath())) {
            QFile::remove(path);            // Unable to read / The target directory is gone
            ++handled;
            continue;
        }

        QString err;
        if (mergePartialCacheLog(target, &err) >= 0)
            ++handled;
        else
            qWarning() << "[partial cache] sweep merge failed:" << target << err;
    }
    return handled;
}

QString cacheio::scanJournalPath()
{
    const QString dir = workCacheDir();
    if (dir.isEmpty())
        return QString();
    return QDir(dir).filePath(QStringLiteral("scan_in_progress.json"));
}

ScanJournal cacheio::readScanJournal()
{
    ScanJournal st;
    const QString path = scanJournalPath();
    if (path.isEmpty() || !QFileInfo::exists(path))
        return st;

    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return st;

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return st;

    const QJsonObject o = doc.object();
    st.exists    = true;
    st.folder    = o.value(QStringLiteral("folder")).toString();
    st.target    = o.value(QStringLiteral("target")).toString();
    st.mode      = o.value(QStringLiteral("mode")).toString();
    st.startedAt = static_cast<qint64>(o.value(QStringLiteral("startedAt")).toDouble());
    st.updatedAt = static_cast<qint64>(o.value(QStringLiteral("updatedAt")).toDouble());
    st.done      = o.value(QStringLiteral("done")).toInt();
    st.total     = o.value(QStringLiteral("total")).toInt();
    for (const QJsonValue &v : o.value(QStringLiteral("parts")).toArray())
        st.parts << v.toString();
    return st;
}

bool cacheio::writeScanJournal(const QString &folder, const QString &target,
                               const QString &mode, int done, int total,
                               const QStringList &parts)
{
    const QString path = scanJournalPath();
    if (path.isEmpty() || folder.isEmpty())
        return false;

    /*
     * startedAt in the existing file should be retained: a scan will be written dozens of times, and the start time cannot be reset every time
     * ("Since when" in the prompt box is meaningless).
     */
    qint64 startedAt = 0;
    {
        const ScanJournal old = readScanJournal();
        if (old.exists && old.folder.compare(folder, Qt::CaseInsensitive) == 0)
            startedAt = old.startedAt;
    }
    if (startedAt <= 0)
        startedAt = QDateTime::currentMSecsSinceEpoch();

    QJsonObject o;
    o.insert(QStringLiteral("folder"), folder);
    o.insert(QStringLiteral("target"), target);
    o.insert(QStringLiteral("mode"), mode);
    o.insert(QStringLiteral("startedAt"), static_cast<double>(startedAt));
    o.insert(QStringLiteral("updatedAt"),
             static_cast<double>(QDateTime::currentMSecsSinceEpoch()));
    o.insert(QStringLiteral("done"), done);
    o.insert(QStringLiteral("total"), total);

    QJsonArray arr;
    for (const QString &p : parts)
        arr.append(p);
    o.insert(QStringLiteral("parts"), arr);

    QSaveFile out(path);
    if (!out.open(QIODevice::WriteOnly))
        return false;
    out.write(QJsonDocument(o).toJson(QJsonDocument::Compact));
    return out.commit();
}

void cacheio::clearScanJournal()
{
    const QString path = scanJournalPath();
    if (!path.isEmpty())
        QFile::remove(path);
}
