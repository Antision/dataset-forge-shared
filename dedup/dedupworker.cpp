#include "deduputils.h"
#include "dedupworker.h"

#include <QFile>
#include "cacheio.h"

#include <QDirIterator>
#include <QDateTime>
#include <QtConcurrent/QtConcurrentMap>

using namespace dedup;


DedupWorker::DedupWorker(std::atomic<int>*currentEpoch,QObject *parent)
    : currentEpoch(currentEpoch),QObject(parent)
{
}

DedupWorker::~DedupWorker()
{
    cancel();
    if (m_thread.joinable())
        m_thread.join();
}



void DedupWorker::cancel()
{
    m_cancel = true;
    if (m_thread.joinable())
        m_thread.join();
}

/*
 * Collect images recursively.
 * regexFilter matches [the part of the file name after removing the suffix] (completeBaseName),
 * Use partial matching of "include is a hit" and ignore case; empty means no filtering.
 *
 * outCacheDirs: optional. Return the directory "image_features.tscch already exists" within the recursive scope
 * (Only directories containing matching images are counted) for nearby reuse cache.
 */
QStringList collectImageFiles(const QString &folder,
                              const QString &regexFilter,
                              QStringList *outCacheDirs,
                              const std::function<bool(const QString&)> &exclude,
                              bool recursive)
{
    QStringList out;
    if (outCacheDirs) outCacheDirs->clear();

    if (folder.isEmpty() || !QDir(folder).exists())
        return out;

    QRegularExpression rx;
    bool hasRegex = false;
    const QString rxPattern = regexFilter.trimmed();
    if (!rxPattern.isEmpty()) {
        rx = QRegularExpression(rxPattern);
        rx.setPatternOptions(QRegularExpression::CaseInsensitiveOption);
        hasRegex = rx.isValid();
    }

    QStringList exts = supportedExtensions();
    QStringList patterns;
    for (const QString &e : exts) {
        patterns << "*." + e;
        patterns << "*." + e.toUpper();
    }

    QSet<QString> seenCacheDirs;
    const QString rootClean = QDir::cleanPath(QDir::toNativeSeparators(folder));
    /*
     * "/" form of the same path (the above is the native delimiter form, used for tscch cache).
     * duplicate segment judgment must be done in the "/" form, otherwise split will never be separated by pressing '/' on Windows.
     */
    const QString rootSlash =
        QDir::cleanPath(QDir::fromNativeSeparators(folder));

    QDirIterator it(folder, patterns, QDir::Files,
                    recursive ? QDirIterator::Subdirectories
                              : QDirIterator::NoIteratorFlags);
    while (it.hasNext()) {
        const QString path = it.next();
        const QFileInfo fi(path);
        if (!fi.exists()) continue;

        // Regular filter: match file names with "remove the last suffix"
        if (hasRegex && !rx.match(fi.completeBaseName()).hasMatch())
            continue;

        // Exclusion predicate given by the caller (import sorting: files already arranged in the binary stage are no longer candidates)
        const QString absPath = fi.absoluteFilePath();
        if (exclude && exclude(absPath))
            continue;

        /*
         * The temporary storage area for decompression conflicts (<decompression root>/.temp/) will never be counted as the content of the work.
         *
         * In the normal process, it will be emptied and deleted before the decompression is completed; only "last forced end" will remain.
         * It has not yet been decided whether those files should be overwritten, skipped or renamed. Scanning/deduplicating them will only create
         * A bunch of fake duplicates, with the same name and content as the real files.
         */
        if (QDir::cleanPath(QDir::toNativeSeparators(absPath))
                .contains(QStringLiteral("/.temp/"), Qt::CaseInsensitive))
            continue;

        /*
         * duplicate/ is the isolation area of the deduplication module, not the content of the work - ordinary deduplication removes the
         * The files are moved into <original directory>/duplicate/. These files are still on the disk, but semantically they are no longer
         * Disposed of (FileEntry::inDuplicate).
         *
         * If not excluded: the next round of scanning will treat them as live files of inDuplicate=false
         * Create a pair; delete it again and move it into duplicate/duplicate/, nesting round by round, and the "field says in
         * The original place and the actual situation in the quarantine area are directly contradictory.
         * importdedupe's isSkippedDirName and dedupeResourceFiles have long been skipped
         * This directory, completes the same semantics here.
         *
         * Only the directory segment [below the root directory]: when the root directory itself is called duplicate, it cannot be
         * The entire data set is drained. The last paragraph is the file name and does not participate in the judgment.
         */
        {
            const QString fileSlash =
                QDir::cleanPath(QDir::fromNativeSeparators(absPath));
            QString relDir = fileSlash;
            /*
             * Compare by directory boundary, cannot use bare startsWith:
             * When the root is E:/data, E:/data2/x.png will be misjudged as its sub-path.
             */
            if (relDir.compare(rootSlash, Qt::CaseInsensitive) == 0) {
                relDir.clear();
            } else if (relDir.startsWith(rootSlash + QLatin1Char('/'),
                                         Qt::CaseInsensitive)) {
                relDir = relDir.mid(rootSlash.length());
            }

            const QStringList segs = relDir.split(QLatin1Char('/'), Qt::SkipEmptyParts);
            bool insideDuplicateDir = false;
            for (int si = 0; si + 1 < segs.size(); ++si) {
                if (segs.at(si).compare(QStringLiteral("duplicate"),
                                        Qt::CaseInsensitive) == 0) {
                    insideDuplicateDir = true;
                    break;
                }
            }
            if (insideDuplicateDir)
                continue;
        }

        // The real content is not a picture (for example, text disguised as .jpg) is determined by computeFileFeatures and skipped
        out << fi.absoluteFilePath();

        /*
         * By the way, record which directories contain tscch.
         * The key is to check [from the directory where the file is located all the way up to folder (inclusive)]:
         * For example, folder/sub/2024/a.jpg, the cache may be at the folder/sub level
         * (folder/sub/image_features.tscch covers folder/sub/**),
         * Just checking the directory where a.jpg is located will miss it.
         */
        if (outCacheDirs) {
            QString dir = QDir::cleanPath(QDir::toNativeSeparators(fi.absolutePath()));
            while (!dir.isEmpty()) {
                if (!seenCacheDirs.contains(dir)) {
                    seenCacheDirs.insert(dir);
                    if (QFileInfo::exists(cacheio::cacheFilePathForFolder(dir)))
                        outCacheDirs->append(dir);
                }
                if (dir.compare(rootClean, Qt::CaseInsensitive) == 0) break;   // Until folder
                const QString parent = QDir::cleanPath(QDir::toNativeSeparators(
                    QFileInfo(dir).absolutePath()));
                // Do not go past folder and continue upward (the previous layer is handled separately by scanFolders)
                if (parent.isEmpty() || parent == dir
                    || !dedup::isUnderOrEqual(parent, rootClean))
                    break;
                dir = parent;
            }
        }
    }

    out.sort(Qt::CaseInsensitive);
    return out;
}

bool computeFileFeatures(FileEntry &entry, const QString &path,
                         const ScanOptions &options)
{
    /*
     * Isolate each file: a failure here must only skip this one file, never
     * abort the batch (callers treat false as "could not compute").
     */
    try {
    entry = FileEntry();

    const QFileInfo fi(path);
    if (!fi.exists() || !fi.isFile())
        return false;

    QFile file(fi.absoluteFilePath());
    if (!file.open(QIODevice::ReadOnly))
        return false;
    const QByteArray data = file.readAll();
    file.close();
    if (data.isEmpty())
        return false;

    // ===== Path field =====
    entry.originalPath = fi.absoluteFilePath();
    entry.currentPath  = entry.originalPath;
    entry.inDuplicate  = false;
    entry.folder       = fi.absolutePath();
    entry.filename     = fi.fileName();
    entry.filesize     = fi.size();
    entry.modTime      = fi.lastModified().toMSecsSinceEpoch();

    // The format is based on the file header (more reliable than the extension), and the extension will be returned if it cannot be recognized.
    const QString detected = detectImageFormat(data);
    entry.format = detected.isEmpty() ? fi.suffix().toLower() : detected;

    // ===== SHA-256: is only counted when there is an explicit requirement to write cache/ (it is meaningless to count it if tscch is not read or written) =====
    if (options.needSHA256())
        computeSHA256(data, entry.SHA256);

    // ===== Quality information: jpg is estimated according to the quantization table; png/ is lossless and webp=101; lossy webp is estimated according to VP8 quantization parameters =====
    entry.quality = estimateImageQuality(data, entry.format);

    /*
     * Here we only estimate the quality based on DQT. If you don’t understand the whole picture, recalculate DCT.
     * det/mosq requires whole image decoding + bilateral filtering (1000x1200 is about 65ms, 4000x3000 is about 300ms),
     * Putting it into the scan will make "opening a scanned directory" add tens of seconds out of thin air, which has been completely removed.
     */

    // ===== OpenCV Features =====
    cv::Mat img = readImageBGR(data);
    if (!img.empty()) {
        entry.size = QSize(img.cols, img.rows);
        try { entry.pHash = computePHash(img); } catch (...) { entry.pHash = 0; }
        try { entry.dHash = computeDHash(img); } catch (...) { entry.dHash = 0; }
        try {
            cv::Mat gray;
            if (img.channels() == 3) cv::cvtColor(img, gray, cv::COLOR_BGR2GRAY);
            else gray = img;
            if (gray.depth() != CV_8U) gray.convertTo(gray, CV_8U);

            /*
             * Shrink to the long side 1024 and mention the feature again (for parameters and reasons, see kOrbLongEdge of deduputils.h).
             * The coordinates of the feature points are [the coordinates of the zoomed picture]. Both pictures are shrunk to the same long side.
             * The rotation/cropping/scaling relationship between them is a clean similar transformation.
             */
            cv::Mat work = gray;
            const int longEdge = std::max(gray.cols, gray.rows);
            if (longEdge > dedup::kOrbLongEdge) {
                const double scale = double(dedup::kOrbLongEdge) / double(longEdge);
                cv::resize(gray, work, cv::Size(), scale, scale, cv::INTER_AREA);
            }

            cv::Ptr<cv::ORB> orb = cv::ORB::create(dedup::kOrbFeatureCount);
            std::vector<cv::KeyPoint> kps;
            cv::Mat descriptors;
            orb->detectAndCompute(work, cv::noArray(), kps, descriptors);

            entry.orbDescriptors = descriptors;
            entry.orbKeypoints = static_cast<int>(kps.size());

            /*
             * The key point coordinates must correspond one-to-one with the descriptor row, otherwise the geometric check will assign the point A to
             * At another point in B, a completely wrong transformation is calculated. detectAndCompute guarantees the same order,
             * However, the number of rows is still explicitly verified here. If there is any inconsistency, it would rather not be saved.
             */
            if (!descriptors.empty() && static_cast<int>(kps.size()) == descriptors.rows) {
                entry.orbPoints.create(descriptors.rows, 2, CV_32F);
                for (int r = 0; r < descriptors.rows; ++r) {
                    entry.orbPoints.at<float>(r, 0) = kps[static_cast<size_t>(r)].pt.x;
                    entry.orbPoints.at<float>(r, 1) = kps[static_cast<size_t>(r)].pt.y;
                }
            } else {
                entry.orbPoints = cv::Mat();
            }
        } catch (...) {
            entry.orbDescriptors = cv::Mat();
            entry.orbPoints = cv::Mat();
            entry.orbKeypoints = 0;
        }
        // Thumbnails are only generated when explicitly requested (lists are loaded lazily)
        if (options.thumbnail) {
            try {
                entry.thumbnail = makeThumbnail(img);
            } catch (...) { entry.thumbnail = QImage(); }
        }
    } else {
        entry.size = QSize(0, 0);
        entry.pHash = 0;
        entry.dHash = 0;
        entry.orbDescriptors = cv::Mat();
        entry.orbPoints = cv::Mat();
        entry.orbKeypoints = 0;
        entry.thumbnail = QImage();
    }

    return true;
    } catch (...) {
        qWarning() << "[computeFileFeatures] failed:" << path;
        entry = FileEntry();
        return false;
    }
}

/*
 * Note: -r"..." / -s"..." The old usage of writing in the path box has been completely removed.
 * Filtering is unified by each directory's own le_regex_x regularity (see collectImageFiles).
 */





QVector<FileEntry> DedupWorker::updateFileEntryCache(const QString &path,
                                                    bool doThumbnail,
                                                    bool doSHA256,
                                                    const std::function<void(int,int)> &progress,
                                                    const std::function<bool()> &cancelled,
                                                    QString *outError,
                                                    CacheUpdateStats *outStats)
{
    QVector<FileEntry> result;

    if (path.isEmpty()) {
        if (outError) *outError = QStringLiteral("empty path");
        return result;
    }

    const QString folder = QDir::cleanPath(QDir::toNativeSeparators(path.trimmed()));
    if (folder.isEmpty() || !QDir(folder).exists()) {
        if (outError) *outError = QStringLiteral("folder not found: %1").arg(path);
        return result;
    }

    ScanOptions options;
    options.cache      = true;      // Reuse old records + write back after updates
    options.sha256     = doSHA256;
    options.thumbnail  = doThumbnail;
    options.reuseCache = true;
    /* When canceling/crashing midway, the prompt text for next startup will be based on this to distinguish the source. */
    options.journalMode = QStringLiteral("cache");
    /*
     * Do not touch the cache of the first layer directory: the user presses the button of this directory, and there is no reason to change the tscch of its parent directory.
     * The tscch subdirectory is read and written as usual, and it is [write back nearby] - the record of each picture only falls on the one closest to it
     * In that cache, not all are merged into F (see the cache strategy of scanFolders).
     */
    options.useNestedCaches = false;

    // scanFolders internal: reuse unchanged, recalculate changed, add new, delete lost when writing back
    result = scanFolders(QStringList{folder}, options, progress, cancelled, outStats);

    if (cancelled && cancelled()) {
        /*
         * Cancellation is not successful: you must say it clearly, otherwise the caller will display "The cache has been updated, a total of 0 records".
         * But the "calculated features" are not calculated in vain - scanFolders will
         * mergeOnly writes image_features.tscch into the target directory (see the writing back section).
         */
        result.clear();
        if (outError)
            *outError = QStringLiteral("Canceled (the calculated image features have been written to image_features.tscch)");
    }

    return result;
}

int DedupWorker::cacheImageFeatures(const QString &path,
                                    bool doThumbnail,
                                    bool doSHA256,
                                    const std::function<void(int,int)> &progress,
                                    const std::function<bool()> &cancelled,
                                    QString *outError,
                                    CacheUpdateStats *outStats)
{
    const QVector<FileEntry> merged = updateFileEntryCache(
        path, doThumbnail, doSHA256, progress, cancelled, outError, outStats);

    if (outError && !outError->isEmpty())
        return -1;

    return merged.size();
}
