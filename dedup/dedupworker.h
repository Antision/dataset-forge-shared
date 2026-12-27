#ifndef DEDUPWORKER_H
#define DEDUPWORKER_H

#include "deduppch.h"
#include <QElapsedTimer>
#include <functional>
#include "deduputils.h"

/*
 * "Internal deduplication" mode for a single input directory (respective cb_internal_x from each directory in MainWindow):
 * None No internal deduplication: No comparison between files in the same input directory (comparison between directories as usual)
 * AcrossTopDirs Each [top-level subdirectory] in this directory will deduplicate each other, but there will be no deduplication within a single top-level subdirectory.
 * (cb_internal_x half checked). Files placed directly in this directory count as an independent unit.
 * All All files in this directory are deduplicated (all checked)
 * The integer value must be consistent with the check status: 0=Unchecked, 1=PartiallyChecked, 2=Checked
 */
enum class InternalDedup : int {
    None         = 0,
    AcrossTopDirs = 1,
    All          = 2
};

class FileEntry {
public:
    FileEntry() = default;

    QString originalPath;   // initial scanned path
    QString currentPath;    // may change when moved to duplicate (always use currentPath for loading)
    QString rootInputFolder; // NEW: which top-level input folder this file belongs to (one of the `folders` passed to load)
    QString folder;         // folder containing the file (original folder)
    int folderPriority = 0; // smaller = higher priority (folders earlier in input)
    QString filename;
    qint64 filesize = 0;
    qint64 modTime = 0;     // The last modification time of the file (ms since epoch) is used to determine whether the cache is still valid
    QSize size{0,0};
    QString format;
    int quality=0;

    uint64_t pHash = 0;
    uint64_t dHash = 0;
    bool inDuplicate = false;

    /*
     * The internal deduplication mode of the input directory to which this file belongs (integer value of InternalDedup).
     * Only valid within this run, not written into tscch - reassigned by the scan option when reusing from cache.
     */
    int internalMode = static_cast<int>(InternalDedup::All);

    /*
     * clear file's A/B group flag: -1 = no grouping (normal deduplication/import/remove cover is all this),
     * 0 = A group (content decompressed from the compressed package), 1 = B group (scattered image).
     *
     * Only files with "the same non-negative value on both sides" are prohibited from being paired - that is, there is no comparison within the group.
     * Only A↔B is compared. This cannot be done with rootInputFolder: multiple compressed packages are decompressed to produce multiple
     * Root directories, they are different rootInputFolder, and will be compared with each other by default.
     */
    int compareSide = -1;

    QImage thumbnail;     // Thumbnail, used for fast loading of the list on the right (do not write tscch, generated at runtime)
    char SHA256[32]{};    // The SHA256 of the picture file is used to confirm the picture in image_features.tscch

    /*
     * When checking for duplication, use: various distance/similarity indicators calculated for the image.
     * Key: "pHash" -> pHash distance, "dHash" -> dHash distance,
     * "orb" -> ORB similarity (0..1, the larger the more similar), "identical" -> 1.0 means SHA256 is exactly the same.
     * Does not participate in tscch serialization.
     */
    QHash<QString, double> compare;

    /* Write an indicator */
    void setMetric(const QString &key, double v) { compare.insert(key, v); }
    /* Read a certain indicator (returns def by default) */
    double metric(const QString &key, double def = 0.0) const {
        return compare.value(key, def);
    }
    int pHashDistance() const { return static_cast<int>(metric(QStringLiteral("pHash"), -1.0)); }
    int dHashDistance() const { return static_cast<int>(metric(QStringLiteral("dHash"), -1.0)); }
    double orbSimilarity() const { return metric(QStringLiteral("orb"), 0.0); }
    bool identicalContent() const { return metric(QStringLiteral("identical"), 0.0) > 0.5; }

    /* Whether pHash/dHash has been calculated (all 0s are considered not) */
    bool hasHashes() const { return pHash != 0 || dHash != 0; }

    /* Use SHA-256 to confirm whether the two FileEntry point to the same file content. */
    bool sameContentAs(const FileEntry &other) const {
        return std::memcmp(SHA256, other.SHA256, sizeof(SHA256)) == 0;
    }

    std::mutex matMutex;
    std::atomic_bool isMatLoaded=false;
    cv::Mat m_mat;// Complete picture matrix

    cv::Mat orbDescriptors;
    /*
     * The key point coordinates (Nx2 CV_32F) correspond to the rows of orbDescriptors one-to-one.
     * The geometry check requires coordinates, so it goes into tscch together with the descriptor.
     */
    cv::Mat orbPoints;
    int orbKeypoints = 0;

    bool loadMat(){
        if(isMatLoaded) return false;

        m_mat = dedup::loadMat(dedup::readDataFromPath(currentPath));
        if(m_mat.empty()) {
            /*
             * It is a [normal situation] that the file cannot be read, and an exception must not be thrown——
             * auto remove / Import and sort will move the files into duplicate/, and the prefetch task may still have
             * The old path is used to load the file; the same applies if the file is occupied by other programs, is damaged, or is being deleted.
             *
             * This function is called in QRunnable::run() of QThreadPool:
             * Once the exception escapes run(), Qt will be called catch(...) after qTerminate() ->
             * std::terminate -> abort(). The actual measurement is here: auto remove and the next two prefetches
             * The thread cannot read the file according to the old path at the same time, and each plays "abort() has been called".
             *
             * Returning false causes ensureMatCached to fail cleanly and naturally retry the next time it is displayed.
             */
            qDebug() << "[FileEntry::loadMat] Unable to read picture (may have been moved/occupied):" << currentPath;
            return false;
        }
        isMatLoaded = true;
        return true;
    }
    bool releaseMat() {
        if(!isMatLoaded) return false;
        isMatLoaded=false;
        m_mat.release();
        return true;
    }

    // Add less than operator
    bool operator<(const FileEntry& other) const {
        // Use originalPath as the unique identifier for comparison
        return originalPath < other.originalPath;
    }

    FileEntry(const FileEntry& other)
        : originalPath(other.originalPath),
        currentPath(other.currentPath),
        rootInputFolder(other.rootInputFolder),
        folder(other.folder),
        folderPriority(other.folderPriority),
        filename(other.filename),
        filesize(other.filesize),
        modTime(other.modTime),                 // Must be copied, otherwise the cache reuse judgment will always be invalid.
        size(other.size),
        format(other.format),
        quality(other.quality),
        pHash(other.pHash),
        dHash(other.dHash),
        inDuplicate(other.inDuplicate),
        internalMode(other.internalMode),
        compareSide(other.compareSide),
        thumbnail(other.thumbnail),
        compare(other.compare),                 // Must be copied, otherwise the duplication check index will be lost
        isMatLoaded(other.isMatLoaded.load()),
        m_mat(other.m_mat.clone()),             // cv::Mat deep copy
        orbDescriptors(other.orbDescriptors.clone()), // cv::Mat deep copy
        orbPoints(other.orbPoints.clone()),           // cv::Mat deep copy
        orbKeypoints(other.orbKeypoints)
    {
        std::memcpy(SHA256, other.SHA256, sizeof(SHA256));
    }

    FileEntry& operator=(const FileEntry& other) {
        if (this == &other) {
            return *this;
        }

        // 1. Release current resources
        releaseMat();
        orbDescriptors.release();
        orbPoints.release();

        // 2. Copy ordinary members
        originalPath = other.originalPath;
        currentPath = other.currentPath;
        rootInputFolder = other.rootInputFolder;
        folder = other.folder;
        folderPriority = other.folderPriority;
        filename = other.filename;
        filesize = other.filesize;
        modTime = other.modTime;
        size = other.size;
        format = other.format;
        quality = other.quality;
        pHash = other.pHash;
        dHash = other.dHash;
        inDuplicate = other.inDuplicate;
        internalMode = other.internalMode;
        compareSide = other.compareSide;
        thumbnail = other.thumbnail;
        compare = other.compare;
        std::memcpy(SHA256, other.SHA256, sizeof(SHA256));

        // 3. mutex is not copied, and the matMutex of the current object remains unchanged.
        isMatLoaded.store(other.isMatLoaded.load());

        // 4. Deep copy cv::Mat
        m_mat = other.m_mat.clone();
        orbDescriptors = other.orbDescriptors.clone();
        orbPoints = other.orbPoints.clone();
        orbKeypoints = other.orbKeypoints;

        return *this;
    }

    FileEntry(FileEntry&& other) noexcept
        : originalPath(std::move(other.originalPath)),
        currentPath(std::move(other.currentPath)),
        rootInputFolder(std::move(other.rootInputFolder)),
        folder(std::move(other.folder)),
        folderPriority(other.folderPriority),
        filename(std::move(other.filename)),
        filesize(other.filesize),
        modTime(other.modTime),
        size(other.size),
        format(std::move(other.format)),
        quality(other.quality),
        pHash(other.pHash),
        dHash(other.dHash),
        inDuplicate(other.inDuplicate),
        internalMode(other.internalMode),
        compareSide(other.compareSide),
        thumbnail(std::move(other.thumbnail)),
        compare(std::move(other.compare)),
        // ⚠️ atomic_bool needs to copy its value
        isMatLoaded(other.isMatLoaded.load()),
        m_mat(std::move(other.m_mat)),  // cv::Mat supports mobile
        orbDescriptors(std::move(other.orbDescriptors)),
        orbPoints(std::move(other.orbPoints)),
        orbKeypoints(other.orbKeypoints)
    {
        std::memcpy(SHA256, other.SHA256, sizeof(SHA256));
        // Optional: Clear the state of the source object to prevent double release
        other.isMatLoaded.store(false);
        other.m_mat.release();
        other.orbDescriptors.release();
        other.orbPoints.release();
    }

    FileEntry& operator=(FileEntry&& other) noexcept {
        if (this != &other) {
            // 1. Release current resources
            releaseMat();
            orbDescriptors.release();
            orbPoints.release();

            // 2. Mobile basic types
            originalPath = std::move(other.originalPath);
            currentPath = std::move(other.currentPath);
            rootInputFolder = std::move(other.rootInputFolder);
            folder = std::move(other.folder);
            folderPriority = other.folderPriority;
            filename = std::move(other.filename);
            filesize = other.filesize;
            modTime = other.modTime;
            size = other.size;
            format = std::move(other.format);
            quality = other.quality;
            pHash = other.pHash;
            dHash = other.dHash;
            inDuplicate = other.inDuplicate;
            internalMode = other.internalMode;
            compareSide = other.compareSide;
            thumbnail = std::move(other.thumbnail);
            compare = std::move(other.compare);
            std::memcpy(SHA256, other.SHA256, sizeof(SHA256));
            // 3. Handle special types
            // ⚠️ mutex cannot be moved and remains as is
            isMatLoaded.store(other.isMatLoaded.load());

            // 4. Move cv::Mat (efficient!)
            m_mat = std::move(other.m_mat);

            // 5. Move the ORB descriptor
            orbDescriptors = std::move(other.orbDescriptors);
            orbPoints = std::move(other.orbPoints);
            orbKeypoints = other.orbKeypoints;

            // 6. Clean up source objects
            other.isMatLoaded.store(false);
            other.m_mat.release();
            other.orbDescriptors.release();
            other.orbPoints.release();
            other.orbKeypoints = 0;
        }
        return *this;
    }
};


Q_DECLARE_METATYPE(FileEntry)
Q_DECLARE_METATYPE(QVector<FileEntry>)

/*
 * The read and write interface of image_features.tscch.
 *
 * The statement is placed here (instead of just cacheio.h) because cacheio needs to serialize FileEntry,
 * And scanFolders calls cacheio - together there is no header file circular dependency.
 * A complete description of the file format is written in cacheio.h.
 */
namespace cacheio {

inline const QString kCacheFileName = QStringLiteral("image_features.tscch");

/* The full path of the cache file in a certain directory */
QString cacheFilePathForFolder(const QString &folder);

/* Meta information brought out when reading tscch */
struct CacheMeta {
    /* Time of last complete scan (0 = unknown) */
    quint64 savedAt = 0;
    /* Top-level subdirectory name -> mtime of the subdirectory when last updated; the empty string represents "files directly located in this directory" */
    QHash<QString, quint64> subDirUpdatedAt;
    /* Whether the file exists (distinguishes an empty cache from no cache) */
    bool exists = false;
    /*
     * Whether the header is successfully parsed and verified.
     * exists && !readable means "the file is there but cannot be read" (occupied/damaged/unknown version)——
     * Writing back is forbidden in this case; otherwise the file would be overwritten with "only this scan's records",
     * Erase other people's records entirely.
     */
    bool readable = false;
};

/*
 * Write back strategy.
 * The default (mergeOnly=false) is "authoritative writing": the records within the tscch scope are subject to this result.
 * Files that no longer exist on the disk will be deleted, and savedAt will be updated to now.
 * mergeOnly=true is "only merge without cleaning" (scan filtered by regular rules/scan that only covers part of the scope).
 */
struct WriteOptions {
    bool    mergeOnly = false;
    /* Only update the timestamp of this top-level subdirectory (empty = do not move the timestamp table) */
    QString touchSubDir;
    quint64 touchSubDirMtime = 0;
    /*
     * "Partial cleanup range" at mergeOnly: Only do "remove files if they are no longer on the disk" within this directory subtree.
     * Empty = Leave other people's records completely untouched (this is the behavior when filtering and scanning according to regular rules).
     * Rewriting an ancestor tscch while scanning ./b/ sets this to ./b/:
     * records truly deleted under b are pruned while records outside b stay untouched.
     */
    QString pruneWithin;
    /*
     * The path that must be deleted from the cache (absolute path, will be cleanPath internally).
     *
     * Unlike pruneWithin, which checks "file no longer exists" and is only used after scanning a whole subtree,
     * Dare to use it; here, the caller [confirms with his own eyes] that these paths are no longer there (see the shift identification of scanFolders).
     * these paths are deleted regardless of mergeOnly.
     *
     * Typical scenario: the file is moved elsewhere, its old records are "claimed" by the new location, and the old path must disappear.
     * Otherwise, the same file will leave a zombie record in the cache pointing to a non-existent path.
     * The next scan will be regarded as "lost" and claimed again, and the number will keep increasing.
     */
    QSet<QString> dropPaths;
};

/* ===================== Partial results of the scan (.part) ===================== */

/*
 * Additional logs that are "computed and saved" during scanning - [only used for checkpoints to prevent crashes].
 *
 * [Where does it exist] Temporary directory, not the directory being scanned——
 * scan/ subdirectory under the temp path specified by the user in the setting window
 * (temp is usually set to the memory disk, so this write does not hit the data disk);
 * Falls back to <program dir>/cache/scan when unset or not writable.
 *
 * [It is not the final product]
 * · Run normally -> Authoritatively write target tscch, then delete .part;
 * · Cancel / close the window midway -> Write the record mergeOnly in .part into tscch in the **target directory**,
 * Then delete .part (user requirement: the features calculated when canceling must be entered into the target cache, not just left in temp);
 * · Process crash/power outage -> .part remains in temp, and the beginning will be automatically merged back next time the same directory is scanned.
 * Only the final image_features.tscch will appear in the gallery catalog (plus the unfinished JSON in temp).
 *
 * File name: part-<target tscch absolute path SHA-1>.part
 * (All .part are piled in the same temp directory and must be distinguished by name;
 * rootFolder / tscchPath is also recorded in the file header. When reading it back, you can check whether it is the same copy. )
 *
 * Why append instead of rewriting tscch every 128 images:
 * tscch is completely rewritten (QSaveFile). A record with the ORB descriptor is about 16KB.
 * Ten thousand pictures = one file of 160MB. Rewrite every 128 pictures -> write a dozen GB in total,
 * And it gets slower towards the back (O(n²)). The additional log is O(1): write one after each calculation,
 * Once every 128 flush messages, a maximum of 128 messages will be lost during a crash.
 *
 * File format (QDataStream, Qt_6_0):
 *   quint32  magic    'TSP1'
 *   quint16  version  2
 * QString rootFolder The base directory of the relative path (used to restore the absolute path when read back)
 * QString tscchPath Which part of the results will be written into tscch (for verification)
 * Repeat after:
 *     quint32 payloadBytes
 * raw payload        same encoding as one tscch record (relative path + fields + descriptors)
 *
 * The last line may be half-cut when crashing - the reading end will stop when it encounters "The length cannot be read / payload is not enough".
 * The previous records can still be used (without CRC, half of the records will only be discarded and will not contaminate other records).
 */
class PartialCacheLog
{
public:
    ~PartialCacheLog() { close(); }

    /* Open (existing will be truncated: the remaining copy will be parallelized by mergePartialCacheLog first) */
    bool open(const QString &tscchPath, const QString &rootFolder,
              const QString &partPath, QString *outError = nullptr);
    /* Append one record; success only means QFile buffered it, not that it is on disk (see flush) */
    bool append(const FileEntry &fe);
    bool flush();
    void close();
    bool isOpen() const { return m_open; }

private:
    QFile   m_file;
    QString m_root;
    bool    m_open = false;
};

/* ---- Temporary cache directory (set by the temp path in the settings in the main window) ---- */

/*
 * Set the root directory where "partial results" are stored. What is passed is the temp path set by the user (not the scan directory):
 * Its scan/ subdirectory will be taken internally; when it cannot be written, it will automatically return to <program directory>/cache/scan.
 * Pass empty string = to use default location.
 */
void    setWorkCacheDir(const QString &preferredTempDir);
QString workCacheDir();

/* Target tscch -> .part path in temp (<workCacheDir>/part-<sha1>.part) */
QString partialCachePathFor(const QString &tscchPath);

/*
 * Read back all the records in .part (stop when truncation is encountered).
 * When expectTscch is not empty, check the "target tscch" recorded in the file header: it does not match this description. part
 * It is not prepared for this cache (such as path case/short path differences), just treat it as not being read, and it will never be merged into the wrong place.
 */
QVector<FileEntry> readPartialCacheLog(const QString &partPath, QString *outError = nullptr,
                                       const QString &expectTscch = QString());

/*
 * Merge the remaining .part into tscch in the same directory (only merge, not delete, and leave savedAt unchanged),
 * Delete .part after success. Returns the number of written items; if there is no .part, it returns 0; if it fails, it returns -1 (.part is reserved).
 */
int mergePartialCacheLog(const QString &tscchPath, QString *outError = nullptr);

/* Read only the file header of .part, and take out the target tscch recorded by it (returns an empty string if it cannot be read) */
QString partialCacheTarget(const QString &partPath);

/*
 * Clean up the orphan .part that "does not have a JSON tag pointing to it" (for example, the crash occurred before the first flush):
 * · The target tscch is recorded in the file header, and the directory is still there -> directly merge it back to the target cache and then delete it;
 * · Otherwise (cannot be read / directory is gone) -> delete.
 * referenced = The .part list reserved this time (the ones pointed to by the mark cannot be moved).
 * Return the number of processed items.
 */
int sweepOrphanPartialCaches(const QStringList &referenced);

/* ===================== "The last scan was not completed" mark ===================== */

/*
 * Only keep [one copy] to record the latest scan that did not end normally (process crash/power outage)——
 * It is used to describe the characteristics of whose pile .part is in temp: which directory, which tscch is written, and which picture is counted.
 *
 * Note: It [will not] pop up a window asking "Do you want to continue" when starting up. User actively cancels = does not want to count anymore,
 * At that time, the mark will be cleared immediately (see the cancel branch of scanFolders);
 * Only a real crash will remain, and the remaining .part will be automatically returned to the cache the next time you scan to the same directory.
 * No decision is required from the user.
 */
struct ScanJournal {
    bool      exists = false;
    QString   folder;          // Scanned home directory
    QString   target;          // tscch (main slot) to be written finally
    QString   mode;            // "cache" (cache button) / "dedupe" (duplication window)
    qint64    startedAt = 0;
    qint64    updatedAt = 0;
    int       done = 0;
    int       total = 0;
    QStringList parts;         // The content of .part has been written this time (all in the temp directory)
};

QString     scanJournalPath();
ScanJournal readScanJournal();
bool        writeScanJournal(const QString &folder, const QString &target,
                             const QString &mode, int done, int total,
                             const QStringList &parts);
void        clearScanJournal();

/* Read tscch; the relative path will be restored to an absolute path. If the thumbnail is not read, SHA-256 is not counted. */
QVector<FileEntry> loadFileEntryCache(const QString &tscchPath,
                                      QString *outError = nullptr,
                                      CacheMeta *outMeta = nullptr);

/* Merge entries into tscch (the directory will be created automatically if it does not exist). Returns the number of written items, -1 indicates failure. */
int writeFileEntryCache(const QString &tscchPath,
                        const QVector<FileEntry> &entries,
                        const WriteOptions &options = WriteOptions(),
                        QString *outError = nullptr);

} // namespace cacheio

/*
 * Can a cache record be reused directly? Must meet:
 * - SHA256 cannot be all 0: all 0, indicating that it was not calculated or failed to be calculated at the beginning. It is wrong to use it to judge that "the content has not changed".
 * It will cause a permanent error record of "using old features but stamping new timestamps";
 * - pHash / dHash cannot be 0: all 0 records inserted into BK-tree will contaminate the search.
 * If you are not satisfied, just take the path of recalculation. After recalculation, the bad records will be repaired.
 */
inline bool cacheRecordUsable(const FileEntry &fe)
{
    char zero[32]{};
    if (std::memcmp(fe.SHA256, zero, 32) == 0) return false;   // never counted / truncated
    /*
     * pHash / dHash If one side is 0, it is a [legal result], not a bad record.
     *
     * Typical is the pure white cover page of the scanned copy/fanfic: no gradient on the entire page -> dHash all 0,
     * pHash Only DC remains -> calculated to be 1. This type of record is legal and cannot be rejected just because one side is 0.
     * Otherwise, each scan will be recalculated and the cache will be judged as dirty and the entire cache will be rewritten to tscch.
     *
     * Only block "both hashes are 0" (equal to no features) as bad records.
     */
    if (fe.pHash == 0 && fe.dHash == 0) return false;
    return true;
}

/*
 * Scan parameters, DedupWorker/ independent cache button/training set cache read common.
 *
 * Cache update strategy (as long as reuseCache or cache is true, image_features.tscch in the same directory will be read):
 * The path remains unchanged in cache && size/modification time -> reused without any heavy work;
 * The size or modification time has changed -> Confirm by calculating SHA-256: if they are the same, they will be reused, if they are different, they will be recalculated;
 * The path is not in the cache (new file) -> Calculate features and add them;
 * It exists in the cache but is no longer in the directory -> Automatically eliminated when writing back.
 * The record in the cache is "lost", and the newly added file SHA-256 is the same as it
 * -> The same file is just shifted/renamed, and features are moved directly (see scanFolders).
 */
struct ScanOptions {
    bool cache = false;      // Update/write image_features.tscch (also decide whether to count SHA-256)
    bool sha256 = false;     // Whether to calculate SHA-256 (when cache is true, it is automatically true)
    bool thumbnail = false;  // Whether to generate thumbnails (not written to tscch, only in memory)
    bool reuseCache = false; // Allows reuse of unchanged records in tscch

    /*
     * Whether to also use tscch in the "upper level directory":
     * true = Used for deduplication scanning. In addition to tscch in this directory/subdirectory, the root of the package is also found along the parent directory;
     * The hit copy is only partially updated (mergeOnly, only the subdirectory timestamp corresponding to F is moved).
     * false = "cache image features" button / training set. Only process F and tscch in its subdirectories,
     * The superior directory of F does not participate - the user presses the button of this directory, and the cache of its parent directory should not be changed easily.
     *
     * Both modes are [Nearest Write Back]: tscch in the subdirectory is not a read-only reuse source.
     * The addition/update of a certain picture falls into the cache closest to it (see the cache strategy of scanFolders).
     */
    bool useNestedCaches = false;

    /*
     * false = Only scan files directly under each input directory, without entering subdirectories.
     *
     * Controlled by cb_recursive in the main window, it only works on "normal directory deduplication" and "normal internal deduplication":
     * · Half selection (InternalDedup::AcrossTopDirs) must be recursive - directory level determination depends on the top-level subdirectory;
     * · Import and organize / remove cover / clear file Decide for yourself, do not look at this switch.
     */
    bool recursive = true;

    /* Do you actually need to calculate the explicit requirement of SHA-256:, or write cache? */
    bool needSHA256() const { return sha256 || cache; }

    /*
     * Callback when writing tscch fails (almost always the disk is full).
     *
     * Return true = The caller has made room and retry writing back;
     * Return false = give up the placement (the characteristics are still in the memory, .part is also retained,
     * The next time the same directory is scanned it will be merged back).
     *
     * If this callback is not set, only write one qWarning. clear file Use it to achieve "even tscch"
     * Pause feature scan when no more words can be written".
     */
    std::function<bool(const QString &dir, qint64 needBytes, const QString &error)>
        onCacheWriteFailed;

    /*
     * The source written in the "Unfinished Scan Mark" is only used for the prompt copy of the next startup:
     * "cache" = Cache button / training set cache update
     * "dedupe" = Scan initiated by the deduplication window itself (default)
     */
    QString journalMode = QStringLiteral("dedupe");
};

/*
 * Scan an image file and fill in the characteristics into FileEntry. If the read fails, false is returned (entry is reset at this time).
 * options Decide whether to do those "expensive" steps:
 * - SHA-256 is only calculated when options.needSHA256() is true (it makes no sense to count it when cache is not read/written);
 * - Thumbnails are generated only if options.thumbnail is true;
 * - pHash / dHash / ORB These features necessary for duplication checking are always calculated.
 * Any place that needs to "get FileEntry from the file" should reuse this function to ensure that the feature caliber is consistent.
 */
bool computeFileFeatures(FileEntry &entry, const QString &path,
                         const ScanOptions &options);

/*
 * Recursively collect all supported images under folder (excluding non-image files such as image_features.tscch).
 * regexFilter matches [the part of the file name after removing the suffix] (use completeBaseName),
 * Use partial matching of "include is a hit" and ignore case; empty means no filtering.
 *
 * outCacheDirs: optional. Returns the list of "directories that already exist image_features.tscch within the recursive scope"
 * (Only directories containing matching images are counted), used for nearby reuse cache.
 *
 * exclude (optional): Return true to indicate that this file [does not] need to be collected.
 * For "import sorting": Files that have been determined to be duplicates/scheduled for migration in the binary stage do not need to participate anymore.
 * Visual comparison, eliminating them in advance can save their feature calculation (large picture pHash/ORB is very expensive),
 * It also makes every picture in the candidate list truly require user decision-making.
 * Note that this is an "exclusion method" rather than an explicit whitelist: the caller only needs to provide the exclusion set.
 *
 * recursive:false = Only the **direct** files of folder will be collected, and no subdirectories will be entered.
 * The "scattered image" side of clear file must have this semantics: zip The decompressed image is in
 * In folder/<subdirectory>/, recursive collection will mix them with scatter diagrams (oneself compares oneself),
 * Also writes their characteristics into the folder's own tscch.
 */
QStringList collectImageFiles(const QString &folder,
                              const QString &regexFilter = QString(),
                              QStringList *outCacheDirs = nullptr,
                              const std::function<bool(const QString&)> &exclude = {},
                              bool recursive = true);

class DedupWorker : public QObject {
    Q_OBJECT
public:
    /* Cache updated statistics once */
    struct CacheUpdateStats {
        int total = 0;       // The total number of images processed in the directory
        int reused = 0;      // Directly reuse old cache records (including moved)
        int recomputed = 0;  // Newly added/recalculated due to content changes
        /*
         * Among them, the number of "just shifting/renaming": the record lost in the cache and the newly added file this time
         * SHA-256 is the same, the features are directly moved over without re-decoding.
         * Already included in reused (not repeatedly included in total).
         */
        int moved = 0;
    };

    DedupWorker(std::atomic<int>*currentEpoch,QObject *parent=nullptr);
    ~DedupWorker();
    std::atomic<int>* currentEpoch;
    int m_epoch;
    /* Default value used for input of the form QStringList (QString without cache information) */
    void setCacheEnabled(bool on) { m_cacheEnabled = on; }
    bool cacheEnabled() const { return m_cacheEnabled; }
    // start scanning folders; returns immediately. emits signals when done/progress.
    void startScan(const auto &folders,int epoch)
    {
        cancel();
        m_epoch = epoch;
        m_cancel = false;

        m_thread = std::thread([this, folders, epoch]() {
            threadMain(folders,epoch);
        });
    }

    /*
     * Only scan the specified file list (remove cover is used: the caller has screened A/B pairs, only missing features).
     *
     * Cache: read, not write.
     *
     * This batch of files is indeed just a "temporarily selected group", but they are lying in the user's gallery directory, and there
     * image_features.tscch has long been ready-made pHash/dHash/ORB (normal deduplication is enabled by default cache).
     * If you don't want to read it, the cover + content will all be re-decoded - 32MP, a photo of nearly 1 second, a catalog of thousands of photos
     * It only takes tens of minutes, but all the user sees is "remove cover is stuck."
     *
     * Don’t write: Only a small part of the whole is scanned here. “Not scanned” does not mean “does not exist on the disk”. Writing it back will
     * Records that are not scanned are considered to be expired and deleted (mergeOnly cannot prevent semantic errors).
     * The reuse judgment is consistent with scanFolders: path hit + size/modification time unchanged + record available.
     */
    void startScanFiles(const QStringList &paths, int epoch)
    {
        cancel();
        m_epoch = epoch;
        m_cancel = false;

        m_thread = std::thread([this, paths, epoch]() {
            try {
                ScanOptions options;
                options.cache = false;
                options.sha256 = false;
                options.thumbnail = false;
                options.reuseCache = false;
                options.useNestedCaches = false;

                QVector<FileEntry> results;
                results.reserve(paths.size());
                int reused = 0;
                int computed = 0;

                /* ---------- Cache reuse: first organize "which paths are needed" into two keys ---------- */
                /*
                 * The Windows path is not case-sensitive, but tscch stores the writing method at the moment when the cache is written.
                 * The path given by the caller may also come from another enumeration. So when the precise key cannot be hit,
                 * Use the lowercase key again; when saving the result, always use [the writing method given by the caller],
                 * Prevent the same picture from appearing in two paths with different case in the list.
                 */
                QSet<QString> wantExact;
                QHash<QString, QString> wantByLower;   // lower -> How to write the calling method
                QSet<qint64> requestedSizes;           // The number of bytes in this batch of files (coarse filter for shift identification)
                wantExact.reserve(paths.size());
                wantByLower.reserve(paths.size());
                for (const QString &p : paths) {
                    const QString clean = QDir::cleanPath(QDir::toNativeSeparators(p));
                    wantExact.insert(clean);
                    wantByLower.insert(clean.toLower(), clean);
                    requestedSizes.insert(QFileInfo(p).size());
                }

                /* File directory -> the directory where the first existing tscch is located ("" = none) */
                QHash<QString, QString> cacheDirByFileDir;
                /* Loaded cache: only the records that are actually used this time are retained, and the entire large cache will not reside */
                QHash<QString, std::shared_ptr<QHash<QString, FileEntry>>> loadedCaches;

                /*
                 * ---- Index of shift identification ----
                 * It is recorded in the cache, but there is no record of this path on the disk. Press SHA-256 to record it;
                 * If there are identical contents in the files to be calculated this time, just move the records over.
                 * It is exactly the same as the rule in scanFolders:
                 * - Only recognize records with the same number of bytes (shifting does not change the file size), omitting irrelevant records stat;
                 * - The same SHA corresponds to multiple different paths = there are duplicate files -> not claimed
                 * (It is more likely that the user will delete a copy, and claiming its record will create a false record).
                 */
                QHash<QByteArray, FileEntry> movedUnique;   // SHA -> The only missing record
                QHash<QByteArray, QString>   movedShaPath;  // SHA -> Seen paths (to prevent repeated counting of the same record)
                QHash<QByteArray, int>       movedCounts;   // SHA -> Number of records
                QSet<QByteArray>             movedUsed;     // Already claimed
                QSet<qint64>                 movedSizes;    // File size with lost records
                int moved = 0;

                auto findCacheDir = [&](const QString &fileDir) -> QString {
                    const auto hit = cacheDirByFileDir.constFind(fileDir);
                    if (hit != cacheDirByFileDir.constEnd()) return hit.value();

                    /*
                     * Go all the way up to find the first existing tscch. At the end, write down the entire chain you have passed.
                     * (Not just the starting point): There are thousands of file directories under the same tree, and they are filled in after the first visit.
                     * After that, each file is just a hash search, and each directory will not be crawled to the root of the disk.
                     * If found is empty, it means that there is no cache on this chain. You can also remember it directly——
                     * This scan only reads and does not write, and no new tscch will appear out of thin air during the scan.
                     */
                    QString dir = fileDir;
                    QString found;
                    QStringList visited;
                    for (int guard = 0; !dir.isEmpty() && guard < 256; ++guard) {
                        visited << dir;
                        if (QFileInfo::exists(cacheio::cacheFilePathForFolder(dir))) {
                            found = dir;
                            break;
                        }
                        const QString up = QDir::cleanPath(
                            QDir::toNativeSeparators(QFileInfo(dir).absolutePath()));
                        if (up.isEmpty() || up.compare(dir, Qt::CaseInsensitive) == 0)
                            break;      // It’s time to take root
                        dir = up;
                    }
                    for (const QString &d : std::as_const(visited))
                        cacheDirByFileDir.insert(d, found);
                    cacheDirByFileDir.insert(fileDir, found);
                    return found;
                };

                auto loadCache = [&](const QString &cacheDir)
                    -> std::shared_ptr<QHash<QString, FileEntry>> {
                    const auto hit = loadedCaches.constFind(cacheDir);
                    if (hit != loadedCaches.constEnd()) return hit.value();

                    auto wanted = std::make_shared<QHash<QString, FileEntry>>();
                    QString err;
                    const QVector<FileEntry> all = cacheio::loadFileEntryCache(
                        cacheio::cacheFilePathForFolder(cacheDir), &err);
                    for (const FileEntry &fe : all) {
                        if (!cacheRecordUsable(fe)) continue;      // SHA/pHash Don’t want the broken one.
                        const QString key = QDir::cleanPath(
                            QDir::toNativeSeparators(fe.currentPath));

                        /* ---- Shift identification: First sort out the "records that may be used in this batch of files" ---- */
                        if (requestedSizes.contains(fe.filesize)) {
                            const QByteArray sha(reinterpret_cast<const char *>(fe.SHA256), 32);
                            // The same record may be saved by multiple levels of tscch, and only one record is counted.
                            if (movedShaPath.value(sha) != key) {
                                ++movedCounts[sha];
                                movedShaPath.insert(sha, key);
                            }
                            const bool requested = wantExact.contains(key)
                                                   || wantByLower.contains(key.toLower());
                            if (!requested && !QFileInfo::exists(key)) {
                                // The path is really gone -> it is a "lost record", which can be used as the source
                                if (!movedUnique.contains(sha))
                                    movedUnique.insert(sha, fe);
                                movedSizes.insert(fe.filesize);
                            }
                        }

                        if (wantExact.contains(key)) {
                            wanted->insert(key, fe);
                        } else {
                            const auto lower = wantByLower.constFind(key.toLower());
                            if (lower != wantByLower.constEnd())
                                wanted->insert(lower.value(), fe);
                        }
                    }
                    loadedCaches.insert(cacheDir, wanted);
                    return wanted;
                };

                /*
                 * First load all the cache (loadCache has memo inside), and then start pressing files.
                 * Otherwise, the "lost record index" will slowly grow as each file is traversed.
                 * The files at the front cannot see the records behind them, and the shift recognition is missed.
                 * There is only one more directory existence judgment (already eaten by memo), and the file is not read.
                 */
                for (const QString &p : std::as_const(paths)) {
                    const QFileInfo fi(p);
                    const QString cd = findCacheDir(
                        QDir::cleanPath(QDir::toNativeSeparators(fi.absolutePath())));
                    if (!cd.isEmpty()) loadCache(cd);
                }

                int done = 0;
                for (const QString &p : paths) {
                    if (m_cancel.load()) return;

                    const QFileInfo fi(p);
                    const QString clean = QDir::cleanPath(QDir::toNativeSeparators(p));

                    FileEntry fe;
                    bool reusedThis = false;
                    const QString fileDir = QDir::cleanPath(
                        QDir::toNativeSeparators(fi.absolutePath()));
                    const QString cacheDir = findCacheDir(fileDir);
                    if (!cacheDir.isEmpty()) {
                        const auto cache = loadCache(cacheDir);
                        const auto hit = cache->constFind(clean);
                        if (hit != cache->constEnd()) {
                            const FileEntry &ce = hit.value();
                            if (ce.filesize == fi.size()
                                && ce.modTime == fi.lastModified().toMSecsSinceEpoch()) {
                                fe = ce;          // Deep copy (orbDescriptors will clone)
                                reusedThis = true;
                            }
                        }
                    }

                    if (reusedThis) {
                        ++reused;
                    } else {
                        /*
                         * The path is not in the cache (or the size/time has changed): first check if it is "just shifted" -
                         * There is a lost record in the cache, and the content is exactly the same as it.
                         * Only files with the same number of bytes are counted as SHA. Under normal circumstances (no shifting), no more reading is required at a time.
                         */
                        bool movedThis = false;
                        if (!movedUnique.isEmpty() && movedSizes.contains(fi.size())) {
                            bool ok = false;
                            const QByteArray sha = dedup::fileSHA256(p, &ok);
                            if (ok && sha.size() == 32
                                && movedCounts.value(sha) == 1
                                && !movedUsed.contains(sha)) {
                                const auto it = movedUnique.constFind(sha);
                                if (it != movedUnique.constEnd()) {
                                    fe = it.value();          // Deep copy (orbDescriptors will clone)
                                    std::memcpy(fe.SHA256, sha.constData(), 32);
                                    fe.filesize = fi.size();
                                    fe.modTime  = fi.lastModified().toMSecsSinceEpoch();
                                    movedUsed.insert(sha);
                                    movedThis = true;
                                    ++moved;
                                    ++reused;   // Consistent with scanFolders: shifting is also considered "reuse" (no recalculation)
                                }
                            }
                        }
                        if (!movedThis) {
                            if (!computeFileFeatures(fe, p, options)) {
                                emit scanProgress(++done, paths.size());
                                continue;
                            }
                            ++computed;
                        }
                    }

                    // The path field is based on this call (the cache records the position at the moment when the cache is written)
                    fe.originalPath    = fi.absoluteFilePath();
                    fe.currentPath     = fe.originalPath;
                    fe.folder          = fi.absolutePath();
                    fe.filename        = fi.fileName();
                    fe.rootInputFolder = fi.absolutePath();
                    fe.folderPriority  = 0;
                    fe.inDuplicate     = false;
                    results.push_back(fe);

                    emit scanProgress(++done, paths.size());
                }

                if (m_cancel.load()) return;
                /*
                 * Always print one line: also print when there is no cache (0 copies are used), so "Why is it so slow this time?"
                 * and "whether the cache is used" can be read directly in the log.
                 */
                emit logMessage(QString("[%1] File list scan: %2 files (cache reuse %3 / recalculate %4, shift reuse %5, use %6 copies tscch)")
                                    .arg(QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss"))
                                    .arg(results.size()).arg(reused).arg(computed).arg(moved)
                                    .arg(loadedCaches.size()));
                emit scanFinished(results, epoch);
            } catch (const std::exception &e) {
                emit logMessage(QString("[%1] scanFiles exception: %2")
                                    .arg(QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss"))
                                    .arg(e.what()));
            } catch (...) {
                emit logMessage(QString("[%1] scanFiles unknown exception")
                                    .arg(QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss")));
            }
        });
    }

    // request cancel
    void cancel();
    void threadMain(const auto &folders,int epoch)
    {
        try {
            ScanOptions options;
            // cache is brought by each folder (see FolderAndCompareOption::cache),
            // The m_cacheEnabled here is just for the input of QStringList.
            options.cache     = m_cacheEnabled;
            options.sha256    = m_cacheEnabled;
            // Thumbnails are generated on demand: the deduplication window and the training set window are only generated when the items are actually to be displayed.
            options.thumbnail = false;
            /*
             * Reusing old records also follows the cache switch: if cache is not checked, the existing tscch will be completely ignored.
             * Recalculate it honestly (the same behavior as before adding this switch).
             */
            options.reuseCache = m_cacheEnabled;
            options.useNestedCaches = true; // Deduplication scanning: tscch in the subdirectory/upper directory will be used.

            const QVector<FileEntry> results = scanFolders(
                folders, options,
                [this](int done, int total) { emit scanProgress(done, total); },
                [this]() { return m_cancel.load(); },
                /*outStats=*/nullptr,
                [this](const QString &line) { emit logMessage(line); });

            if (m_cancel) return;

            emit scanFinished(results, epoch);
        } catch (const std::exception &e) {
            emit logMessage(QString("[%1] worker thread top-level exception: %2")
                                .arg(QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss"))
                                .arg(e.what()));
        } catch (...) {
            emit logMessage(QString("[%1] worker thread top-level unknown exception")
                                .arg(QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss")));
        }
    }

    /*
     * Core scanning implementation (does not depend on QObject, can be reused by any thread/any caller).
     *
     * folders supports two forms (adapted with if constexpr, the caller does not need to worry):
     * - QStringList / QVector<QString>: only the directory name, cache uses options.cache;
     * - QVector<FolderAndCompareOption> This type of structure: each directory comes with folder / regexFilter /
     * internal / cache (see MainWindow::on_btn_duplicate_clicked).
     *
     * Caching strategy (core, big changes, be sure to read clearly):
     * 1) A file is managed by the "nearest and existing tscch", and the candidates are:
     * - tscch in the directory where the file is located and [already existing] in its superior directories at all levels (take the latest one);
     * - This scan directory F owns tscch (if not, it will be created when cache is turned on);
     * - tscch of **any one-level superior directory** of F (search all the way from the parent directory to the packing root, see parentCacheDirs).
     * Read "from deep to shallow": the deep update will be trusted first; the deep level will not look at the shallow level.
     * **Writing back also takes the same chain, taking the nearest writable slot** - that is, writing back to the nearest location:
     * The addition/update of a certain picture only falls in the nearest tscch, F/image_features.tscch
     * No longer acts as a summary cache for the entire subtree.
     * (tscch in the subdirectory is processed as the nearest writeback, and all records are not merged into F to avoid subdirectory caching.
     * was broken into two parts. )
     * 2) There are two types of writeback for each tscch:
     * - Authoritative writing (mergeOnly=false): The directory is under F (including F itself), and there is no regular filtering this time.
     * At this time, this scan covers its entire scope, can eliminate records that no longer exist on the disk, and update savedAt.
     * - Only merge (mergeOnly=true): ① There is regular filtering (the files excluded by regular rules are "not scanned" ≠ "do not exist",
     * savedAt can neither be deleted nor moved); ② It is just the superior directory of F (only part of it is covered,
     * Therefore, only the timestamp of "F, the top-level subdirectory" is updated, and the overall savedAt) is not moved.
     * 3) The basis for deleting records is "the file no longer exists on the disk", not "it was not scanned this time" - this is a partial scan
     * Never delete someone else's records by mistake.
     * 4) When a shallow record is hit, but there is writable tscch closer, the record "sinks" to the closer one, and at the same time changes from the shallow record
     * drop is lost (see pushEntry). The historical subdirectory records in the top-level tscch will gradually converge with the scanning.
     * Do not do a one-time batch migration - if you move the wrong one, you will lose a batch of features in vain, and there is no cost in slower convergence.
     * 5) When the file is simply moved/renamed (the path in the cache is gone, and a file with exactly the same content appears elsewhere),
     * Features are directly moved over without re-decoding; duplicate files with the same content are not involved (users are more likely to remove duplicates).
     * See the "Recognizing Shift/Rename" section below for details.
     */
    static QVector<FileEntry> scanFolders(const auto &folders,
                                          const ScanOptions &options,
                                          const std::function<void(int,int)> &progress = {},
                                          const std::function<bool()> &cancelled = {},
                                          CacheUpdateStats *outStats = nullptr,
                                          /*
                                           * Optional log export.
                                           * scanFolders is a static function (does not depend on QObject),
                                           * Therefore, you cannot put emit; the caller (thread entry) by yourself
                                           * logMessage packet is passed in at one level, and the timing probe can enter
                                           * A log window visible to the user.
                                           */
                                          const std::function<void(const QString&)> &logger = {})
    {
        /* Unify two inputs into one specification */
        struct FolderSpec {
            QString folder;
            QString regexFilter;
            int     internal = static_cast<int>(InternalDedup::All);
            bool    cache = false;
            /*
             * Optional "exclude predicate" (see description of collectImageFiles).
             * It will be used only when the input structure contains the fileFilter member - ordinary caller
             * (FolderAndCompareOption of MainWindow) Without this member, the behavior is unchanged.
             */
            std::function<bool(const QString&)> fileFilter = {};
            /*
             * Read-only multiplexing image_features.tscch, no write back (separate from cache).
             *
             * This switch is for callers who "just want to get ready-made features and don't want to touch other people's cache";
             * Import finishing (importdedupe) is now open at the same time cache + reuseCache:
             * Read the ready-made pHash/dHash/ORB (if you don’t read it, you will have to re-decode tens of thousands of pictures),
             * It also counts as writing back (mergeOnly, only covering this candidate subset).
             * Earlier, it only read and did not write, because "the file will be moved after closing the window, and the record will immediately point to a non-existent path";
             * Now scanFolders can rely on SHA-256 to match the old path that has lost its record with the new file.
             * (See "Shift Multiplexing"), this reason is no longer valid.
             *
             * By default, normal deduplication of false: still only looks at cache (cb_cache).
             */
            bool    reuseCache = false;
            /* See FileEntry::compareSide (-1 = no grouping) */
            int     compareSide = -1;
            /* false = Only accept direct files (see ScanOptions::recursive) */
            bool    recursive = true;
            /* Difference set: Files in these subdirectories are not collected (users treat them as independent input directories) */
            QStringList excludeDirs;
        };
        auto toSpec = [&options](const auto &item) -> FolderSpec {
            using T = std::decay_t<decltype(item)>;
            FolderSpec spec;
            spec.recursive = options.recursive;
            if constexpr (std::is_same_v<T, QString>) {
                spec.folder   = item;
                spec.internal = static_cast<int>(InternalDedup::All);
                spec.cache    = options.cache;
            } else {
                spec.folder      = item.folder;
                spec.regexFilter = item.regexFilter;
                spec.internal    = item.internal;
                spec.cache       = item.cache || options.cache;
                if constexpr (requires { item.fileFilter; })
                    spec.fileFilter = item.fileFilter;
                if constexpr (requires { item.reuseCache; })
                    spec.reuseCache = item.reuseCache;
                if constexpr (requires { item.compareSide; })
                    spec.compareSide = item.compareSide;
                if constexpr (requires { item.recursive; })
                    spec.recursive = item.recursive;
                if constexpr (requires { item.excludeDirs; })
                    spec.excludeDirs = item.excludeDirs;
            }
            return spec;
        };

        auto isCancelled = [&cancelled]() -> bool { return cancelled && cancelled(); };

        QVector<FileEntry> results;
        CacheUpdateStats stats;
        if (outStats) *outStats = stats;

        /* One job per input directory */
        struct FolderJob {
            FolderSpec       spec;
            QString          folder;        // The absolute path after cleanPath
            QStringList      files;
            QStringList      subCacheDirs;  // There is already a directory of tscch within the recursive scope (including folder itself)
            /*
             * folder already has those of tscch in the superior directories at all levels (from nearest to far).
             *
             * The actual directory structure is often
             * D:/pics/image_features.tscch <- There is only one copy in the upper level
             * D:/pics/ AuthorA/2024/xxx/*.jpg
             * At this time, scanning D:/pics/ author A/2024 can neither hit his own tscch nor the parent directory.
             * So the entire tree is recalculated as "no cache". So I checked all the way to the root.
             */
            QStringList      parentCacheDirs;
            bool             hasRegex = false;
            /* There is an exclusion predicate: the file "is not collected" does not equal "does not exist", and the write-back cache can only be merged */
            bool             hasFileFilter = false;
            /*
             * The regular expression is written but the syntax is illegal.
             * This kind of input [cannot] be regarded as "no filtering": then the write will become an authoritative write (eliminate + update savedAt),
             * In fact, users have filtering intentions. Conservative approach = treat it as "filtered": scan without filtering (don't miss pictures),
             * However, writeback only merges, does not delete, and does not move savedAt.
             */
            bool             regexInvalid = false;
            QRegularExpression re;
        };

        // ================= Collection stage: get the picture + candidate tscch in one traversal =================
        QVector<FolderJob> jobs;
        int totalCount = 0;

        for (const auto &rawItem : folders) {
            if (isCancelled()) return results;

            FolderJob job;
            job.spec = toSpec(rawItem);
            job.folder = QDir::cleanPath(QDir::toNativeSeparators(job.spec.folder.trimmed()));
            if (job.folder.isEmpty() || !QDir(job.folder).exists()) {
                qWarning() << "[scanFolders] folder not found:" << job.spec.folder;
                continue;
            }

            const QString rx = job.spec.regexFilter.trimmed();
            if (!rx.isEmpty()) {
                job.re = QRegularExpression(rx);
                job.re.setPatternOptions(QRegularExpression::CaseInsensitiveOption);
                if (job.re.isValid()) {
                    job.hasRegex = true;
                } else {
                    /*
                     * The syntax is illegal: silence cannot be regarded as "no filtering" (that will make writeback become authoritative write,
                     * Cull the record and update savedAt). Conservative treatment here: scanning without filtering,
                     * But it is treated as "with filtering" - writing back only merges, does not delete, and does not move savedAt.
                     * Normally, MainWindow will be checked and blocked first. This is just a cover-up.
                     */
                    job.hasRegex = true;
                    job.regexInvalid = true;
                    qWarning() << "[scanFolders] invalid regex, scan without filter "
                                  "but keep caches merge-only:" << rx << job.re.errorString();
                }
            }

            const QString scanFilter = (job.hasRegex && !job.regexInvalid) ? rx : QString();
            /*
             * Difference set: When the user uses a and a/b as input at the same time, the a side should exclude the a/b subtree.
             * (See the inclusion relationship processing of MainWindow). Like fileFilter, this is a "not scanned
             * ≠ does not exist", writeback can only be merged but not eliminated.
             */
            const QStringList excludedDirs = job.spec.excludeDirs;
            job.hasFileFilter = static_cast<bool>(job.spec.fileFilter)
                                || !excludedDirs.isEmpty();

            auto scanExclude = [&job, excludedDirs](const QString &path) -> bool {
                if (job.spec.fileFilter && job.spec.fileFilter(path))
                    return true;
                for (const QString &d : excludedDirs) {
                    if (!d.isEmpty() && dedup::isUnderOrEqual(path, d))
                        return true;
                }
                return false;
            };

            job.files = collectImageFiles(job.folder, scanFilter, &job.subCacheDirs,
                                          scanExclude, job.spec.recursive);

            if (options.useNestedCaches) {
                /*
                 * Go up level by level to find tscch, all the way to the packing (no longer just looking at one layer).
                 *
                 * Only write down the directory "tscch really exists" - there is no point in adding a non-existent upper-level directory to the slot.
                 * It will also add a bunch of mergeOnly slots to the "Write Strategy" section for no reason.
                 * The upper limit of 256 layers is purely for defense (if it reaches the limit, it will be interrupted by drive letter/packing conditions first).
                 */
                QString dir = QDir::cleanPath(
                    QDir::toNativeSeparators(QFileInfo(job.folder).absolutePath()));
                for (int guard = 0; !dir.isEmpty() && guard < 256; ++guard) {
                    if (QFileInfo::exists(cacheio::cacheFilePathForFolder(dir)))
                        job.parentCacheDirs << dir;

                    const QString up = QDir::cleanPath(
                        QDir::toNativeSeparators(QFileInfo(dir).absolutePath()));
                    if (up.isEmpty() || up.compare(dir, Qt::CaseInsensitive) == 0)
                        break;      // It’s time to take root
                    dir = up;
                }
            }

            totalCount += job.files.size();
            jobs.push_back(std::move(job));
        }

        int done = 0;
        auto reportProgress = [&progress, &done, totalCount]() {
            if (!progress) return;
            const int total = totalCount > 0 ? totalCount : done;
            progress(std::min(done, total), total);
        };

        // ================= Scanning phase: directory-by-directory processing =================
        for (int jobIndex = 0; jobIndex < jobs.size(); ++jobIndex) {
            if (isCancelled()) break;

            FolderJob &job = jobs[jobIndex];
            if (job.files.isEmpty()) continue;

            /*
             * Timing probe: User feedback "It always takes a while to scan the last few files", but the cache itself is complete.
             * (1042 pictures with 0 missing items). Stuttering can only come from three places, here are the times, and the next time in the log
             * You can directly see where it is:
             * · Complement SHA (the ones whose size/timestamp has changed)
             * · Recalculation feature (the one with the slowest decoding and the slowest file-by-file recording)
             * · Final write-back (the entire tscch is read out, merged and rewritten atomically, 33MB magnitude)
             */
            QElapsedTimer jobTimer;
            jobTimer.start();
            int  hashCheckedCount = 0;
            qint64 slowestComputeMs = 0;
            QString slowestComputeFile;
            qint64 cacheWriteMs = 0;
            int    cacheWrittenCount = 0;

            ScanOptions jobOptions = options;
            jobOptions.cache      = job.spec.cache;
            /*
             * To write to the cache, SHA-256 must be counted; while retaining the ones explicitly requested by the caller (such as doSHA256 for the cache button).
             *
             * In addition: half-selected directory (AcrossTopDirs = folder deduplication) **unconditionally** calculates SHA-256.
             * The promise of that mode is "automatic removal of binary or pixel duplicate images in B and A",
             * The "binary duplication" is completely determined by SHA256 (`FileEntry::sameContentAs`).
             * You cannot just follow the cache switch: when the user does not check cache, SHA is all 0, byte-level deduplication
             * None will happen. computeFileFeatures has read the entire file into memory, SHA directly
             * Calculation is performed from this memory without additional disk reading.
             *
             * Note: This only affects "whether it counts", not "whether it is written or not" - the placement still only looks at jobOptions.cache.
             */
            jobOptions.sha256     = options.sha256 || job.spec.cache
                                    || job.spec.internal == int(InternalDedup::AcrossTopDirs);
            /*
             * Reuse old records: global switch (options.reuseCache) or this directory's own cache switch,
             * Plus the third situation - the directory only requires "read-only reuse" (import and sorting).
             */
            jobOptions.reuseCache = options.reuseCache || job.spec.cache
                                    || job.spec.reuseCache;

            const bool useExistingCache = jobOptions.reuseCache || jobOptions.cache;
            const bool needThumb = jobOptions.thumbnail;

            /* A tscch is a "slot" */
            struct CacheSlot {
                QString dir;
                bool    exists = false;
                bool    writable = false;
                bool    mergeOnly = false;
                bool    dirty = false;      // A record has been recalculated/the timestamp has changed
                bool    unreadable = false; // File exists but cannot be read -> must not overwrite it
                QString touchSubDir;
                quint64 touchSubDirMtime = 0;
                QHash<QString, FileEntry> byPath;
                QVector<FileEntry> out;
                /*
                 * The old records consumed by "shifting" in this slot (the file is no longer on this path,
                 * Features have been moved to new locations). Unconditionally deleted when writing back, see WriteOptions::dropPaths.
                 */
                QSet<QString> dropPaths;
                int reused = 0;
                int recomputed = 0;
                /* Writeback failed: .part needs to be retained, otherwise these newly calculated features will be in vain. */
                bool writeFailed = false;
                /*
                 * Additional logs saved while calculating (see cacheio::PartialCacheLog).
                 * Expanding with shared_ptr:QVector will move elements, but QFile cannot be copied.
                 * Only the writable slot of "this job directory or below it" is open - the upper directory is only partially updated,
                 * Leaving .part there doesn't make much sense, and it will scatter .part everywhere.
                 */
                std::shared_ptr<cacheio::PartialCacheLog> part;
            };

            QVector<CacheSlot> cacheSlots;
            /* Directory (uniformly lowercase, Windows path is case-insensitive) -> Slot subscript */
            QHash<QString, int> slotByDir;

            auto addSlot = [&](const QString &dir, bool exists, bool writable) -> int {
                const QString d = QDir::cleanPath(QDir::toNativeSeparators(dir));
                const QString dKey = d.toLower();
                const auto it = slotByDir.constFind(dKey);
                if (it != slotByDir.constEnd()) {
                    CacheSlot &s = cacheSlots[it.value()];
                    s.exists   = s.exists || exists;
                    s.writable = s.writable || writable;
                    return it.value();
                }
                CacheSlot s;
                s.dir = d;
                s.exists = exists;
                s.writable = writable;
                cacheSlots.push_back(s);
                slotByDir.insert(dKey, cacheSlots.size() - 1);
                return cacheSlots.size() - 1;
            };

            /*
             * This directory: occupies a slot even if there is no tscch yet (we will create it when cache is turned on).
             * After writing back to the nearest location, it is only responsible for two batches of files: the direct files of F, and the "directory of files from
             * There is already a subdirectory file between F and tscch.
             */
            const int localSlot = addSlot(job.folder,
                                          QFileInfo::exists(cacheio::cacheFilePathForFolder(job.folder)),
                                          jobOptions.cache);

            /*
             * 分站目录结构(推荐):画师根目录下每个图站文件夹各有一个 tscch
             * (a/pixiv/image_features.tscch、a/fanbox/image_features.tscch…),
             * 根目录自己没有 tscch。只要某个一级子目录已有 tscch,就认定这是
             * 分站布局:之后所有一级子目录都按"自己的 tscch"对待 —— 没有缓存
             * 的图站目录新建一份,而不是让它的记录落进根目录 tscch(那样会
             * 把原本分开的缓存又合并回根下,目录改名/移动后记录全失效)。
             */
            const QString jobFolderNorm = QDir::cleanPath(QDir::fromNativeSeparators(job.folder));
            bool splitLayout = false;
            for (const QString &d : std::as_const(job.subCacheDirs)) {
                const QString nd = QDir::cleanPath(QDir::fromNativeSeparators(d));
                const QString parent = QDir::cleanPath(QFileInfo(nd).absolutePath());
                if (parent.compare(jobFolderNorm, Qt::CaseInsensitive) == 0) {
                    splitLayout = true;
                    break;
                }
            }

            if (jobOptions.useNestedCaches && useExistingCache) {
                for (const QString &d : std::as_const(job.subCacheDirs)) {
                    // This directory has been added as localSlot, and it cannot be overwritten here with writable=true.
                    // (That will also write when cache is turned off)
                    if (QDir::cleanPath(d).compare(job.folder, Qt::CaseInsensitive) == 0)
                        continue;
                    /*
                     * The writability depends on the cache switch. true: cannot be written to death.
                     * For the caller of read-only multiplexing (reuseCache-only), the local slot must not be writable;
                     * If all subdirectory slots are writable, the nominal "read-only" will still change other people's caches.
                     * The import collation now has cache=true, so its slot is writable (mergeOnly).
                     */
                    addSlot(d, true, jobOptions.cache);
                }
                if (!job.parentCacheDirs.isEmpty()) {
                    for (const QString &d : std::as_const(job.parentCacheDirs))
                        addSlot(d, true, jobOptions.cache);
                }
            } else if (jobOptions.cache) {
                /*
                 * Authoritative mode ("cache image features" button / training set): the same is written back nearby.
                 *
                 * When tscch (separately cached by author/year) has been lying in the subdirectory, those records
                 * belong to the scope of that directory, this recursive scan also completely covers them - so that slot
                 * It can be both read and written, consistent with useNestedCaches mode.
                 *
                 * The subdirectory tscch must be writable; if read-only multiplexing, all records will be written into F,
                 * The copy of the subdirectory becomes a dead copy. Next time the picture is changed, one copy will be written on both sides and will be out of sync with each other.
                 */
                for (const QString &d : std::as_const(job.subCacheDirs)) {
                    if (QDir::cleanPath(d).compare(job.folder, Qt::CaseInsensitive) == 0)
                        continue;
                    addSlot(d, true, /*writable=*/jobOptions.cache);
                }
            }
            if (splitLayout && jobOptions.cache) {
                // 分站布局:每个一级子目录都是一个独立缓存槽(不存在则按需新建)
                const QStringList subDirs = QDir(job.folder).entryList(
                    QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden);
                for (const QString &name : subDirs) {
                    const QString sub = QDir(job.folder).filePath(name);
                    addSlot(sub, QFileInfo::exists(cacheio::cacheFilePathForFolder(sub)),
                            /*writable=*/true);
                }
            }

            // Read existing records in each slot
            if (useExistingCache) {
                /*
                 * First process the .part: that was left over from the last run. It contains the calculated features.
                 * After returning it to tscch, it can be directly reused in this round without recalculation (see requirements: "Don't waste").
                 * This must be done before "reading existing records", otherwise there will be no byPath read in this round.
                 */
                for (CacheSlot &s : cacheSlots) {
                    if (!s.writable) continue;
                    const QString tscchPath = cacheio::cacheFilePathForFolder(s.dir);
                    if (!QFileInfo::exists(cacheio::partialCachePathFor(tscchPath)))
                        continue;
                    QString err;
                    const int merged = cacheio::mergePartialCacheLog(tscchPath, &err);
                    if (merged < 0) {
                        qWarning() << "[scanFolders] merge leftover partial cache failed:"
                                   << s.dir << err;
                    } else {
                        /*
                         * The merge will create tscch (previously there might have only been .part).
                         * exists must be updated synchronously - slotChainFor() only changes the slot of exists
                         * Put it in the search chain. If you don't update it, you still can't find the record you just merged in this round.
                         * So I recalculated them all again, and "no waste" came to nothing.
                         */
                        s.exists = QFileInfo::exists(tscchPath);
                        qDebug() << "[scanFolders] merged leftover partial cache" << s.dir
                                 << merged << "entries";
                    }
                }

                for (CacheSlot &s : cacheSlots) {
                    if (!s.exists) continue;
                    QString err;
                    cacheio::CacheMeta meta;
                    const QVector<FileEntry> old =
                        cacheio::loadFileEntryCache(cacheio::cacheFilePathForFolder(s.dir),
                                                    &err, &meta);
                    if (!meta.readable) {
                        // Unable to read: recorded as "unavailable", it will not be written later (overwriting will be refused when writing back)
                        s.unreadable = true;
                        qWarning() << "[scanFolders] cache unreadable (will not be overwritten):"
                                   << s.dir << err;
                        continue;
                    }
                    s.byPath.reserve(old.size());
                    for (const FileEntry &fe : old)
                        s.byPath.insert(QDir::cleanPath(fe.currentPath), fe);
                    qDebug() << "[scanFolders] loaded cache" << s.dir << old.size()
                             << "entries, savedAt"
                             << QDateTime::fromMSecsSinceEpoch(static_cast<qint64>(meta.savedAt))
                                    .toString("yyyy-MM-dd HH:mm:ss");
                }
            }

            // Write back strategy
            for (int si = 0; si < cacheSlots.size(); ++si) {
                CacheSlot &s = cacheSlots[si];
                if (!s.writable) continue;   // Read-only reuse sources do not participate in the writeback strategy
                if (dedup::isUnderOrEqual(s.dir, job.folder)) {
                    // F itself or a subdirectory under F: this recursive scan covers its entire scope
                    // When there is regular filtering or exclusion predicates, it can only be merged, but cannot be eliminated/changed -
                    // "Not collected" does not mean "does not exist on the disk" (the filtered files are still on the disk).
                    s.mergeOnly = job.hasRegex || job.hasFileFilter;
                } else {
                    /*
                     * F's parent directory: only part of it is covered
                     *
                     * touchSubDir must be "the first-level subdirectory name of job.folder relative to s.dir",
                     * The leaf name of job.folder cannot be simply taken: when the packing is allowed to be found,
                     * When scanning D:/a/b/c, the key in the tscch copy of D:/ should be "a",
                     * Writing "c" will never be correct.
                     */
                    s.mergeOnly = true;
                    const QString rel = QDir(s.dir).relativeFilePath(job.folder);
                    QString first = rel.section(QLatin1Char('/'), 0, 0);
                    first = first.section(QLatin1Char('\\'), 0, 0);
                    if (first.isEmpty() || first == QLatin1String(".."))
                        first = QFileInfo(job.folder).fileName();
                    s.touchSubDir = first;
                    s.touchSubDirMtime = static_cast<quint64>(
                        QFileInfo(QDir(s.dir).filePath(first)).lastModified().toMSecsSinceEpoch());
                }
            }

            /* ---- Save while calculating: After each kFlushEveryImages is calculated, .part will be flushed to the disk ---- */
            constexpr int kFlushEveryImages = 128;
            int pendingPartAppends = 0;
            QStringList journalParts;
            const qint64 journalStartedAt = QDateTime::currentMSecsSinceEpoch();

            /*
             * Create a copy of .part for the writable slot of "this directory and below" in job.
             *
             * Why only open these: The upper directory (the one near the root of the package tscch) is only partially updated.
             * Leaving .part there will scatter the file everywhere for little gain -
             * Most of the newly calculated records fall into the job.folder layer.
             */
            for (CacheSlot &s : cacheSlots) {
                if (!s.writable || s.unreadable) continue;
                if (!dedup::isUnderOrEqual(s.dir, job.folder)) continue;

                auto log = std::make_shared<cacheio::PartialCacheLog>();
                const QString tscchPath = cacheio::cacheFilePathForFolder(s.dir);
                QString err;
                if (log->open(tscchPath, s.dir,
                              cacheio::partialCachePathFor(tscchPath), &err))
                    s.part = log;
                else
                    qWarning() << "[scanFolders] cannot open partial cache log:" << s.dir << err;
            }

            /* Flash .part to the disk and update the "last run not completed" mark */
            auto flushPartialCaches = [&](int doneNow) {
                for (CacheSlot &s : cacheSlots) {
                    if (!s.part) continue;
                    s.part->flush();
                    const QString p = cacheio::partialCachePathFor(
                        cacheio::cacheFilePathForFolder(s.dir));
                    if (!journalParts.contains(p))
                        journalParts << p;
                }
                if (!journalParts.isEmpty()) {
                    cacheio::writeScanJournal(job.folder,
                                              cacheio::cacheFilePathForFolder(job.folder),
                                              jobOptions.journalMode,
                                              doneNow, totalCount, journalParts);
                }
            };

            /*
             * The cache slots available for a file directory are arranged "from deep to shallow".
             *
             * If each file traverses all slots + isUnderOrEqual, one more slot is
             * O (number of files x number of slots) times cleanPath, path comparison will stall the scan. Here from the file directory
             * Go up the parent directory and check the hash once at each level. The same directory is only counted once.
             */
            QHash<QString, QVector<int>> slotChainCache;
            auto slotChainFor = [&](const QString &fileDir) -> QVector<int> {
                const auto cached = slotChainCache.constFind(fileDir);
                if (cached != slotChainCache.constEnd()) return cached.value();

                QVector<int> chain;
                QString dir = fileDir;
                for (int guard = 0; !dir.isEmpty() && guard < 256; ++guard) {
                    const auto hit = slotByDir.constFind(dir.toLower());
                    if (hit != slotByDir.constEnd()) {
                        const int si = hit.value();
                        /*
                         * 读链只认已有缓存;写链还要包含"可写但尚未创建"的槽
                         * (分站布局下新建图站 tscch、以及根自己的 tscch)。
                         * 这些槽 byPath 为空,不会影响读取命中判断。
                         */
                        const bool readable = cacheSlots[si].exists && useExistingCache;
                        const bool writableNow =
                            cacheSlots[si].writable && !cacheSlots[si].unreadable;
                        if (readable || writableNow)
                            chain.push_back(si);
                    }
                    const QString up = QDir::cleanPath(
                        QDir::toNativeSeparators(QFileInfo(dir).absolutePath()));
                    if (up.isEmpty() || up.compare(dir, Qt::CaseInsensitive) == 0)
                        break;      // It’s time to take root
                    dir = up;
                }
                slotChainCache.insert(fileDir, chain);
                return chain;
            };

            /*
             * The slot in which a file is recorded.
             * Find the [first slot that really has this path] from deep to shallow: the deeper cache update, trust it first;
             * When there is no deep layer, look at the shallow layer - a new subdirectory was created later, tscch
             * (It only wrote a few pictures it scanned) After that, the records in the upper layer tscch can still be used.
             */
            struct RecordHit {
                int slot = -1;
                const FileEntry *entry = nullptr;
            };
            auto findCachedRecord = [&](const QString &fileDir, const QString &key) -> RecordHit {
                const QVector<int> chain = slotChainFor(fileDir);
                for (int si : chain) {
                    const auto it = cacheSlots[si].byPath.constFind(key);
                    if (it != cacheSlots[si].byPath.constEnd())
                        return RecordHit{si, &it.value()};
                }
                return RecordHit();
            };

            struct HashCandidate {
                int readSlot = -1;      // Which slot the record comes from
                int writeSlot = -1;     // Record which slot was finally written to (-1 = only enter the result, do not write to the disk)
                QString path;
                FileEntry cached;
            };
            struct RecomputeItem {
                int writeSlot = -1;
                QString path;
                qint64 size = 0;
                bool resolved = false;  // It has been claimed by "shift multiplexing" and does not need to be counted again.
            };
            QVector<HashCandidate> hashCandidates;
            QVector<RecomputeItem> recomputeList;

            int jobReused = 0;
            int jobRecomputed = 0;
            int jobMoved = 0;
            /*
             * Files that are not assigned to any cache slot (typical situation: when cache is not checked, there is no writable slot at all).
             * After calculating the characteristics of these files, they must be directly entered into the total results - I forgot to collect them before, resulting in "cache is not checked"
             * The number of scanned pictures is correct, but there is not a single candidate duplicate pair."
             */
            QVector<FileEntry> noCacheOut;

            /*
             * The record is finally written into which slot: **Nearest** - go up the directory where the file is located, take the first one
             * "Exists + Writable + Readable" tscch.
             *
             * The same chain is used for reading and writing (see findCachedRecord), so:
             * - The file is under F/a, F/a has its own tscch -> write F/a;
             * - The files directly belong to F, F and tscch -> write F;
             * - There is no writable slot in the entire chain -> -1, the result is only entered into the memory.
             *
             * If you don't click "Write back to which slot the record is given": there may be records in the top level tscch that were merged earlier.
             * Subdirectory records will always be continued at the top level by clicking "Whoever writes them", and the subdirectory records will never be filled up.
             */
            auto nearestWritableSlotFor = [&](const QString &fileDir) -> int {
                for (int si : slotChainFor(fileDir)) {
                    const CacheSlot &s = cacheSlots[si];
                    if (s.writable && !s.unreadable) return si;
                }
                return -1;
            };
            auto writeSlotFor = [&](const QString &fileDir) -> int {
                /* Be careful not to use near as the variable name: the 16-bit era near macro in windows.h will eat it up. */
                const int nearestSlot = nearestWritableSlotFor(fileDir);
                if (nearestSlot >= 0) return nearestSlot;
                /* There is no existing slot in the chain: return to this directory (will be created when cache is turned on) */
                if (localSlot >= 0 && cacheSlots[localSlot].writable
                    && !cacheSlots[localSlot].unreadable)
                    return localSlot;
                return -1;
            };

            auto pushEntry = [&](int writeSlot, int recordSlot, FileEntry &&fe) {
                if (writeSlot < 0) {
                    noCacheOut.push_back(std::move(fe));
                    return;
                }
                CacheSlot &dst = cacheSlots[writeSlot];
                const QString key = QDir::cleanPath(fe.currentPath);
                /*
                 * Do not clear it when there is already an identical record in this slot: every time you press the button
                 * Go through the entire tree. If you don't add this judgment, you will rewrite all tscch every time.
                 * (A data set with hundreds of subdirectories can write dozens of GB).
                 */
                const auto existing = dst.byPath.constFind(key);
                const bool sameAsStored =
                    existing != dst.byPath.constEnd()
                    && existing.value().filesize == fe.filesize
                    && existing.value().modTime == fe.modTime
                    && std::memcmp(existing.value().SHA256, fe.SHA256, 32) == 0;
                if (!sameAsStored) dst.dirty = true;

                /*
                 * Sinking: The record was originally read from a shallower groove (typically the batch of historical residues in tscch of F),
                 * Now a more recent copy is written - the shallower copy needs to be deleted, otherwise the same picture will be in two caches.
                 * Save one set for each. Once the picture is changed, only one side will be updated, and the other side will always stay at the old timestamp.
                 *
                 * Only delete if "the target is indeed under the source and the source itself is writable": the source is not writable indicating that it is
                 * Others/read-only caches are not responsible for this scan.
                 */
                if (recordSlot >= 0 && recordSlot != writeSlot) {
                    CacheSlot &src = cacheSlots[recordSlot];
                    if (src.writable && !src.unreadable
                        && dedup::isUnderOrEqual(dst.dir, src.dir)) {
                        src.dropPaths.insert(key);
                    }
                }
                dst.out.push_back(std::move(fe));
            };

            /*
             * Old cache compatibility (one-time): The quality of webp before this version is estimated to be bad (key frame bit
             * Negative judgment + read error offset), all lossy webp are stored in the cache as -1, and the interface is unified
             * Showing a pocketful of 60. Compute once when the cache reuse path is hit, and mark the slot as dirty; write back
             * After that, quality becomes a positive number, and you will not enter here again next time.
             *
             * Read only before 1MB:VP8 chunk usually follows the file header; really pushed by the huge EXIF/XMP
             * Later (or the file itself is larger), return to reading the entire file. These are the fast paths for scanning,
             * Cannot unconditionally readAll.
             */
            auto upgradeWebpQuality = [&](FileEntry &fe, int writeSlot) {
                if (fe.format.compare(QLatin1String("webp"), Qt::CaseInsensitive) != 0)
                    return;
                if (fe.quality >= 0)
                    return;

                QFile qf(fe.currentPath);
                if (!qf.open(QIODevice::ReadOnly))
                    return;

                const QByteArray head = qf.read(1 << 20);
                int q = dedup::estimateImageQuality(head, fe.format);
                if (q < 0 && qf.size() > head.size()) {
                    qf.seek(0);
                    q = dedup::estimateImageQuality(qf.readAll(), fe.format);
                }
                if (q >= 0) {
                    fe.quality = q;
                    if (writeSlot >= 0)
                        cacheSlots[writeSlot].dirty = true;
                }
            };


            // ---- First trip: cheap judgment (whether the path is in the cache, size, modification time) ----
            for (const QString &filePath : std::as_const(job.files)) {
                if (isCancelled()) break;

                const QFileInfo fi(filePath);
                const QString key = QDir::cleanPath(fi.absoluteFilePath());
                const qint64 size = fi.size();
                const qint64 mtime = fi.lastModified().toMSecsSinceEpoch();

                const RecordHit hit = findCachedRecord(QDir::cleanPath(fi.absolutePath()), key);
                /* The writeback slot only looks at "where the file lives" and has nothing to do with which cache it is read from - see writeSlotFor */
                const int writeSlot = writeSlotFor(QDir::cleanPath(fi.absolutePath()));
                bool classified = false;

                if (hit.slot >= 0 && hit.entry && cacheRecordUsable(*hit.entry)) {
                    const FileEntry &ce = *hit.entry;
                    if (ce.filesize == size && ce.modTime == mtime) {
                        // Fast path: size and time remain unchanged, reused directly
                        FileEntry fe = ce;
                        fe.originalPath    = fi.absoluteFilePath();
                        fe.currentPath     = fe.originalPath;
                        fe.folder          = fi.absolutePath();
                        fe.filename        = fi.fileName();
                        fe.inDuplicate     = false;
                        fe.rootInputFolder = job.folder;
                        fe.folderPriority  = jobIndex;
                        fe.internalMode    = job.spec.internal;
                        fe.compareSide     = job.spec.compareSide;
                        upgradeWebpQuality(fe, writeSlot);
                        if (needThumb && fe.thumbnail.isNull())
                            fe.thumbnail = dedup::makeThumbnailFromFile(fe.currentPath);
                        pushEntry(writeSlot, hit.slot, std::move(fe));
                        if (writeSlot >= 0) ++cacheSlots[writeSlot].reused;
                        ++jobReused;
                        ++done;
                        reportProgress();
                        classified = true;
                    } else if (ce.filesize == size) {
                        // The size is the same but the time has changed: SHA-256 confirmation is required
                        HashCandidate hc;
                        hc.readSlot  = hit.slot;
                        hc.writeSlot = writeSlot;
                        hc.path = key;
                        hc.cached = ce;
                        hashCandidates.push_back(std::move(hc));
                        classified = true;
                    }
                }

                if (!classified)
                    recomputeList.push_back(RecomputeItem{writeSlot, filePath, size, false});
            }

            /*
             * ---- Second pass one: Identify "shift/rename" (records lost in cache <-> files added this time) ----
             *
             * There is still a record of this path in the cache, but there is no record of this path on the disk = "lost";
             * The file with this path found this time but not in the cache = "New".
             * Two batches of files SHA-256 are the same = the same file just changed the location, characteristics (pHash/dHash/ORB)
             * It can be moved directly - it takes hundreds of milliseconds to decode a 32MP image.
             * Moving a record costs zero.
             *
             * Three constraints suppress risks:
             * 1) Only recognize the [unique] SHA: when the same SHA appears multiple times (duplicate files) in the cache
             * Shift multiplexing is never performed. In this case, it is more likely that the user deleted one of the copies during deduplication.
             * Using its records to claim new files is equivalent to creating a "this file has already been cached" out of thin air.
             * Fake record - the user explicitly requested to be processed by "Delete Duplicate Files";
             * 2) Only perform existence checks on records with "matching byte numbers": shifting will not change the file size.
             * This one can block the vast majority of irrelevant records, otherwise the upper layer tscch will have tens of thousands of records
             * Request stat tens of thousands of times;
             * 3) Only new files with "number of bytes matching the lost records" are counted. SHA: does not lose any data in the cache.
             * No additional I/O is generated at all - regular repeated scanning (no additions and deletions) does not read more than once.
             */
            struct MovedSource {
                int slot = -1;
                QString path;
                const FileEntry *rec = nullptr;
            };
            QHash<QByteArray, MovedSource> movedSources;

            if (!recomputeList.isEmpty() && !isCancelled()) {
                QSet<qint64> newSizes;
                for (const RecomputeItem &rc : std::as_const(recomputeList))
                    newSizes.insert(rc.size);

                struct ShaGroup {
                    int slot = -1;
                    QString path;
                    const FileEntry *rec = nullptr;
                    bool multiPath = false;   // The same SHA corresponds to multiple different paths = there are duplicate files
                };
                QHash<QByteArray, ShaGroup> shaGroups;
                for (int si = 0; si < cacheSlots.size(); ++si) {
                    const CacheSlot &sl = cacheSlots[si];
                    if (!sl.exists) continue;
                    for (auto it = sl.byPath.constBegin(); it != sl.byPath.constEnd(); ++it) {
                        const FileEntry &fe = it.value();
                        if (!cacheRecordUsable(fe)) continue;
                        // The size does not match any of the newly added files -> it cannot be changed by it
                        if (!newSizes.contains(fe.filesize)) continue;
                        const QByteArray sha(reinterpret_cast<const char *>(fe.SHA256), 32);
                        auto g = shaGroups.find(sha);
                        if (g == shaGroups.end()) {
                            ShaGroup grp;
                            grp.slot = si;
                            grp.path = it.key();
                            grp.rec  = &fe;
                            shaGroups.insert(sha, grp);
                        } else if (g->path.compare(it.key(), Qt::CaseInsensitive) != 0) {
                            g->multiPath = true;
                        }
                    }
                }

                QSet<qint64> wantedSizes;
                for (auto it = shaGroups.constBegin(); it != shaGroups.constEnd(); ++it) {
                    const ShaGroup &g = it.value();
                    if (g.multiPath || !g.rec) continue;        // There is duplicate content and will not be claimed.
                    // The path is still there (but this time it may have been filtered out/not scanned by the regular rule) -> It is not "lost"
                    if (QFileInfo::exists(g.path)) continue;
                    MovedSource src;
                    src.slot = g.slot;
                    src.path = g.path;
                    src.rec  = g.rec;
                    movedSources.insert(it.key(), src);
                    wantedSizes.insert(g.rec->filesize);
                }

                if (!movedSources.isEmpty()) {
                    QVector<int> idx;
                    QVector<QString> paths;
                    for (int i = 0; i < recomputeList.size(); ++i) {
                        if (!recomputeList[i].resolved
                            && wantedSizes.contains(recomputeList[i].size)) {
                            idx.push_back(i);
                            paths.push_back(recomputeList[i].path);
                        }
                    }

                    const QVector<QByteArray> digests = QtConcurrent::blockingMapped(
                        paths, [](const QString &p) {
                            bool ok = false;
                            const QByteArray d = dedup::fileSHA256(p, &ok);
                            return ok ? d : QByteArray();
                        });

                    /*
                     * When two newly added files have the same content (the user copied one copy), they are also "duplicate content":
                     * If you do not claim the lost record, you will have to recalculate it (the calculation will be the same).
                     */
                    QHash<QByteArray, int> newShaCount;
                    for (const QByteArray &d : std::as_const(digests))
                        if (d.size() == 32) ++newShaCount[d];

                    for (int k = 0; k < idx.size(); ++k) {
                        if (isCancelled()) break;
                        const QByteArray &digest = digests[k];
                        if (digest.size() != 32) continue;
                        if (newShaCount.value(digest) != 1) continue;
                        const auto srcIt = movedSources.constFind(digest);
                        if (srcIt == movedSources.constEnd()) continue;

                        const MovedSource &src = srcIt.value();
                        RecomputeItem &item = recomputeList[idx[k]];
                        const QFileInfo fi(item.path);

                        // The content is exactly the same -> Features are moved directly, even decoding is omitted.
                        FileEntry fe = *src.rec;
                        std::memcpy(fe.SHA256, digest.constData(), 32);
                        fe.originalPath    = fi.absoluteFilePath();
                        fe.currentPath     = fe.originalPath;
                        fe.folder          = fi.absolutePath();
                        fe.filename        = fi.fileName();
                        fe.filesize        = fi.size();
                        fe.modTime         = fi.lastModified().toMSecsSinceEpoch();
                        fe.inDuplicate     = false;
                        fe.rootInputFolder = job.folder;
                        fe.folderPriority  = jobIndex;
                        fe.internalMode    = job.spec.internal;
                        fe.compareSide     = job.spec.compareSide;
                        upgradeWebpQuality(fe, item.writeSlot);
                        if (needThumb && fe.thumbnail.isNull())
                            fe.thumbnail = dedup::makeThumbnailFromFile(fe.currentPath);

                        pushEntry(item.writeSlot, src.slot, std::move(fe));
                        /*
                         * Old records must be deleted: the path has been confirmed not to exist. If not deleted, it will be scanned next time.
                         * It will be regarded as "lost" again, the same feature will be claimed repeatedly, and the cache will be full of zombie records.
                         */
                        if (src.slot >= 0 && cacheSlots[src.slot].writable) {
                            cacheSlots[src.slot].dropPaths.insert(src.path);
                            cacheSlots[src.slot].dirty = true;
                        }
                        if (item.writeSlot >= 0) {
                            cacheSlots[item.writeSlot].dirty = true;   // The path has changed and it must be settled
                            ++cacheSlots[item.writeSlot].reused;
                        }
                        item.resolved = true;
                        ++jobMoved;
                        ++jobReused;
                        ++done;
                        reportProgress();
                    }

                    if (jobMoved > 0)
                        qDebug() << "[scanFolders] Shift multiplexing" << jobMoved
                                 << "(The lost record is the same as the new file SHA-256, and recalculation has been skipped)";
                }
            }

            // ---- Second trip 2: Concurrent calculation SHA-256 (the size has not changed, but the modification time has changed) ----
            if (!hashCandidates.isEmpty() && !isCancelled()) {
                hashCheckedCount = hashCandidates.size();
                QElapsedTimer shaTimer;
                shaTimer.start();
                QVector<QString> paths;
                paths.reserve(hashCandidates.size());
                for (const HashCandidate &hc : std::as_const(hashCandidates))
                    paths.push_back(hc.path);

                const QVector<QByteArray> digests = QtConcurrent::blockingMapped(
                    paths, [](const QString &p) {
                        bool ok = false;
                        const QByteArray d = dedup::fileSHA256(p, &ok);
                        return ok ? d : QByteArray();
                    });
                if (shaTimer.elapsed() > 300) {
                    if (logger) logger(QStringLiteral("[%1] %2: %3 The size of the files has not changed but the timestamp has changed,"
                                                   "Compensation SHA-256 uses %4 ms")
                                        .arg(QDateTime::currentDateTime().toString("HH:mm:ss"))
                                        .arg(QDir::toNativeSeparators(job.folder))
                                        .arg(hashCandidates.size())
                                        .arg(shaTimer.elapsed()));
                }

                for (int k = 0; k < hashCandidates.size(); ++k) {
                    if (isCancelled()) break;

                    HashCandidate &hc = hashCandidates[k];
                    const QByteArray &digest = digests[k];

                    /*
                     * Being able to reach this point means that the cache record SHA256 must be non-all zeros.
                     * (cacheRecordUsable has blocked all 0s), so here we only compare "whether they are the same".
                     */
                    const bool sameContent = (digest.size() == 32) &&
                                             (std::memcmp(hc.cached.SHA256,
                                                          digest.constData(), 32) == 0);

                    if (sameContent) {
                        // The content has not changed, only the timestamp has changed -> reuse and write back the new modTime
                        const QFileInfo fi(hc.path);
                        FileEntry fe = hc.cached;
                        std::memcpy(fe.SHA256, digest.constData(), 32);
                        fe.originalPath    = fi.absoluteFilePath();
                        fe.currentPath     = fe.originalPath;
                        fe.folder          = fi.absolutePath();
                        fe.filename        = fi.fileName();
                        fe.filesize        = fi.size();
                        fe.modTime         = fi.lastModified().toMSecsSinceEpoch();
                        fe.inDuplicate     = false;
                        fe.rootInputFolder = job.folder;
                        fe.folderPriority  = jobIndex;
                        fe.internalMode    = job.spec.internal;
                        fe.compareSide     = job.spec.compareSide;
                        upgradeWebpQuality(fe, hc.writeSlot);
                        if (needThumb && fe.thumbnail.isNull())
                            fe.thumbnail = dedup::makeThumbnailFromFile(fe.currentPath);
                        pushEntry(hc.writeSlot, hc.readSlot, std::move(fe));
                        if (hc.writeSlot >= 0) {
                            ++cacheSlots[hc.writeSlot].reused;
                            cacheSlots[hc.writeSlot].dirty = true;   // There is an update for modTime/SHA256
                        }
                        ++jobReused;
                        // Only "reuse" is counted here; if the content has changed, it will be recalculated below for unified counting.
                        // Otherwise, the same file will be counted twice (the progress bar will rush to 100% in advance)
                        ++done;
                        reportProgress();
                    } else {
                        // Content has really changed -> Recalculate features
                        recomputeList.push_back(
                            RecomputeItem{hc.writeSlot, hc.path, hc.cached.filesize, false});
                    }
                }
            }

            // ---- Second trip three: Recalculation (new/content changes/not in cache) ----
            for (int ri = 0; ri < recomputeList.size(); ++ri) {
                if (isCancelled()) break;

                const RecomputeItem &rc = recomputeList[ri];
                if (rc.resolved) continue;   // Already claimed by "shift multiplexing"

                const int writeSlot = rc.writeSlot;
                const QString &filePath = rc.path;

                FileEntry fresh;
                QElapsedTimer computeTimer;
                computeTimer.start();
                const bool computed = computeFileFeatures(fresh, filePath, jobOptions);
                {
                    /*
                     * Just remember the slowest one: the log window is very narrow, and printing file by file will refresh the screen.
                     */
                    const qint64 ms = computeTimer.elapsed();
                    if (ms > slowestComputeMs) {
                        slowestComputeMs = ms;
                        slowestComputeFile = filePath;
                    }
                }
                if (!computed) {
                    ++done;
                    reportProgress();
                    continue;
                }
                fresh.rootInputFolder = job.folder;
                fresh.folderPriority  = jobIndex;
                fresh.internalMode    = job.spec.internal;
                fresh.compareSide     = job.spec.compareSide;
                if (needThumb && fresh.thumbnail.isNull())
                    fresh.thumbnail = dedup::makeThumbnailFromFile(fresh.currentPath);

                if (writeSlot >= 0) {
                    CacheSlot &slot = cacheSlots[writeSlot];
                    /*
                     * First add move: and it will already be in the buffer of .part.
                     * After that, if the process crashes/the user cancels, there is no need to recalculate next time (at most, the current batch of 128 cards will be lost).
                     */
                    if (slot.part && slot.part->append(fresh))
                        ++pendingPartAppends;

                    slot.out.push_back(std::move(fresh));
                    ++slot.recomputed;
                    slot.dirty = true;
                } else {
                    // There is no cache slot (for example, cache is not checked): the results are directly entered into the total results
                    noCacheOut.push_back(std::move(fresh));
                }
                ++jobRecomputed;
                ++done;
                reportProgress();

                /* Disk every 128 ticks (user specified threshold) */
                if (pendingPartAppends >= kFlushEveryImages) {
                    pendingPartAppends = 0;
                    flushPartialCaches(done);
                }
            }

            // ---- Write back ----
            if (isCancelled()) {
                /*
                 * Cancel/Close window:
                 * · Never write "half results" as a complete cache (savedAt is not moved and records are not deleted);
                 * · But the calculated features must fall into image_features.tscch in [target directory]
                 * (mergeOnly partially updated)——User’s explicit request: mid-way cancellation, import and sorting, etc.
                 * Incomplete scanning, the calculated features must be entered into the target cache and cannot just lie in temp;
                 * · .part in temp is just an "anti-crash checkpoint". Since it has been merged into the target cache,
                 * Just delete it so you don’t have to merge it again next time.
                 */
                flushPartialCaches(done);

                int committed = 0;
                for (CacheSlot &s : cacheSlots) {
                    if (!s.part) continue;
                    s.part->close();

                    const QString tscchPath = cacheio::cacheFilePathForFolder(s.dir);
                    QString err;
                    const int merged = cacheio::mergePartialCacheLog(tscchPath, &err);
                    if (merged < 0) {
                        qWarning() << "[scanFolders] commit partial cache on cancel failed:"
                                   << s.dir << err;   // If it fails, .part is retained, and there is another copy in temp.
                    } else {
                        committed += merged;
                    }
                }

                /*
                 * The user canceled because he didn’t want to forget about it anymore: Don’t leave any traces in temp——
                 * Do not write the "unfinished" mark (the next startup will not ask "Do you want to continue"), .part has also been
                 * It was deleted after being merged into the target cache. The calculated features are left in tscch in the target directory,
                 * There will be no waste and no recalculation; the remaining pictures will wait for the user to decide whether to scan them again next time.
                 */
                cacheio::clearScanJournal();

                qDebug() << "[scanFolders] cancelled:" << committed
                         << "computed record(s) committed into target cache for" << job.folder;
                break;
            }
            /*
             * Writing back order: Deeper ones are written first.
             *
             * The sink is "destination slot write + source slot drop" two things. If you write the shallow layer (source) first, once you write the deep layer
             * The writing failed. The records in the source have been deleted. This batch of features can only be recalculated next time. Write the deep layer first.
             * When it fails, there is still an old copy in the source, and the next scan will continue to converge and will never be lost.
             */
            QVector<int> writeOrder;
            writeOrder.reserve(cacheSlots.size());
            for (int si = 0; si < cacheSlots.size(); ++si) {
                // Read-only multiplexed source / anything that cannot be read will be left unchanged (writing it back will completely overwrite other people’s records)
                if (!cacheSlots[si].writable || cacheSlots[si].unreadable) continue;
                writeOrder.push_back(si);
            }
            std::stable_sort(writeOrder.begin(), writeOrder.end(), [&](int a, int b) {
                return cacheSlots[a].dir.count(QLatin1Char('/'))
                       > cacheSlots[b].dir.count(QLatin1Char('/'));
            });

            /*
             * History repeated convergence (pure deduplication, zero information loss).
             *
             * If the records of the subdirectory have been merged into F, the same picture will be saved in F and the subdirectory respectively.
             * Here, scan the old records for each writable slot: if this record "should have been closer to the original
             * "tscch Pipe", and there is indeed a record with the same path and available in the more recent copy, delete the shallow one.
             *
             * Those that do not meet the conditions will be retained (the more recent one does not exist / the record is bad / the one on the disk no longer exists),
             * Wait until the next scan actually hits the file before moving it - never do "delete it first and then move it".
             */
            for (int si : writeOrder) {
                CacheSlot &s = cacheSlots[si];
                if (s.byPath.isEmpty()) continue;
                /*
                 * Only "authoritative write" slots are converged: parent directory (mergeOnly) and scan with filter
                 * Only a portion of the scope is covered, where the risk of deleting records outweighs the benefits, leaving it as is.
                 */
                if (s.mergeOnly) continue;
                for (auto it = s.byPath.constBegin(); it != s.byPath.constEnd(); ++it) {
                    const QString &p = it.key();
                    const int nearestSlot = nearestWritableSlotFor(
                        QDir::cleanPath(QDir::toNativeSeparators(QFileInfo(p).absolutePath())));
                    if (nearestSlot < 0 || nearestSlot == si) continue;
                    const auto hit = cacheSlots[nearestSlot].byPath.constFind(p);
                    if (hit == cacheSlots[nearestSlot].byPath.constEnd()) continue;
                    if (!cacheRecordUsable(hit.value())) continue;
                    /*
                     * If the copy that is more recent than this slot does not move, it means that this slot is a newer copy.
                     * (Typically "only the top level was updated last time"), if deleted, it will return to the old feature.
                     * When reading, hit "deep to shallow", this old record will not be used originally.
                     * I'll update it next time I actually scan this picture.
                     */
                    if (hit.value().modTime < it.value().modTime) continue;
                    s.dropPaths.insert(p);
                }
            }

            for (int si : writeOrder) {
                CacheSlot &s = cacheSlots[si];

                /*
                 * Do not create an empty cache out of thin air: tscch in this directory does not exist yet, and there is no cache in this round.
                 * When the record falls in (the files are all taken over by the cache of the previous layer/subdirectory), it is not created.
                 * This is exactly what "scan ./b/ only updates the previous layer ./image_features.tscch,"
                 * Do not create another " behavior in ./b/.
                 */
                if (!s.exists && s.out.isEmpty() && !s.dirty) continue;

                bool needWrite = s.dirty || !s.exists || !s.dropPaths.isEmpty();
                if (!needWrite && !s.mergeOnly) {
                    // Authoritative writing: Also check whether there are any old records that "no longer exist on the disk" that need to be deleted
                    for (auto it = s.byPath.constBegin(); it != s.byPath.constEnd(); ++it) {
                        if (!QFileInfo::exists(it.key())) { needWrite = true; break; }
                    }
                }
                if (!needWrite && s.mergeOnly && !job.hasRegex && !job.hasFileFilter) {
                    /*
                     * Only merge + without regular filtering or exclusion predicate: this time it is really scanned
                     * job.folder this subtree, so you can clean up "the file is no longer on the disk" in this subtree
                     * records. (s.dirty has covered the situation of "new records are recalculated";
                     * Never clean up when there is filtering, nor write to change savedAt. )
                     */
                    for (auto it = s.byPath.constBegin(); it != s.byPath.constEnd(); ++it) {
                        if (dedup::isUnderOrEqual(it.key(), job.folder)
                            && !QFileInfo::exists(it.key())) { needWrite = true; break; }
                    }
                }
                if (!needWrite) continue;

                cacheio::WriteOptions wo;
                wo.mergeOnly        = s.mergeOnly;
                wo.touchSubDir      = s.touchSubDir;
                wo.touchSubDirMtime = s.touchSubDirMtime;
                wo.dropPaths        = s.dropPaths;   // Old paths consumed by shifting: unconditionally deleted
                // When only merging (and without regular filtering/excluding predicates), records that no longer exist in the "subtree scanned this time" are allowed to be cleared.
                if (s.mergeOnly && !job.hasRegex && !job.hasFileFilter)
                    wo.pruneWithin = job.folder;

                QString err;
                const QString tscchPath = cacheio::cacheFilePathForFolder(s.dir);
                /*
                 * Estimate "how much space is needed to rewrite this tscch": existing files + this new record,
                 * Add 1MB margin. QSaveFile is to write the temporary file and then rename,
                 * The peak value needs to be close to the "sum of the old and new parts".
                 */
                const qint64 needBytes = QFileInfo(tscchPath).size()
                                         + qint64(s.out.size()) * 20 * 1024
                                         + (1 << 20);
                QElapsedTimer writeTimer;
                writeTimer.start();
                int written = cacheio::writeFileEntryCache(tscchPath, s.out, wo, &err);

                /*
                 * When the disk is full, the write back is given to the caller to wait for space.
                 * QSaveFile guarantees that the original tscch will not move when it fails, so it is safe to try again;
                 * Each retry rewrites the entire copy, up to 8 times (the same order of magnitude as the upper limit of the space gate cycle).
                 */
                for (int attempt = 0; written < 0 && options.onCacheWriteFailed && attempt < 8;
                     ++attempt) {
                    if (!options.onCacheWriteFailed(s.dir, needBytes, err))
                        break;
                    err.clear();
                    written = cacheio::writeFileEntryCache(tscchPath, s.out, wo, &err);
                }
                const qint64 thisWriteMs = writeTimer.elapsed();
                cacheWriteMs += thisWriteMs;
                cacheWrittenCount += qMax(0, written);
                if (thisWriteMs >= 300) {
                    /*
                     * Writeback is "full read + merge + atomic rewrite" (QSaveFile).
                     * tscch of 33MB (1042 pictures × 800 ORB descriptors) on the mechanical disk
                     * One or two seconds is normal - this log is to give the "last stuck" a clear source.
                     */
                    if (logger) logger(QStringLiteral("[%1] Write back cache %2: %3, time consuming %4 ms"
                                                   "(File approx. %5 MB,mergeOnly=%6)")
                                        .arg(QDateTime::currentDateTime().toString("HH:mm:ss"))
                                        .arg(QDir::toNativeSeparators(tscchPath))
                                        .arg(qMax(0, written))
                                        .arg(thisWriteMs)
                                        .arg(QFileInfo(tscchPath).size() / (1024 * 1024))
                                        .arg(s.mergeOnly ? 1 : 0));
                }

                if (written < 0) {
                    s.writeFailed = true;
                    qWarning() << "[scanFolders] write cache failed:" << s.dir << err;
                } else {
                    qDebug() << "[scanFolders] wrote cache" << s.dir << written
                             << "(mergeOnly" << s.mergeOnly
                             << ", reused" << s.reused
                             << ", recomputed" << s.recomputed << ")";
                }
            }

            /*
             * End of writing back: The content in .part is either already in tscch (deleted),
             * Either the write failed this time/was skipped (retained, and will automatically go back to the beginning of the next scan).
             */
            for (CacheSlot &s : cacheSlots) {
                if (!s.part) continue;
                s.part->close();
                if (s.writeFailed) continue;
                QFile::remove(cacheio::partialCachePathFor(
                    cacheio::cacheFilePathForFolder(s.dir)));
            }

            /*
             * One line for each directory is "scan settlement": This is direct evidence to troubleshoot "scan to the end and get stuck".
             * Write back = 0 items -> There is nothing to be placed this time, and the ending is not slow;
             * Write back > 0 items -> See the time taken; tscch of 33MB is completely atomically rewritten,
             * There will be a pause of one or two seconds on the mechanical disk.
             *
             * Only output when "there is something worth seeing", otherwise scanning a tree with hundreds of directories will refresh the screen:
             * There is recalculation/shifting, writeback, or a certain item exceeds 300ms.
             */
            if (jobRecomputed > 0 || jobMoved > 0 || cacheWrittenCount > 0
                || cacheWriteMs >= 300 || slowestComputeMs >= 300) {
                QString slowInfo;
                if (slowestComputeMs >= 300 && !slowestComputeFile.isEmpty()) {
                    slowInfo = QStringLiteral(";The slowest single %1(%2 ms)")
                                   .arg(QDir::toNativeSeparators(slowestComputeFile))
                                   .arg(slowestComputeMs);
                }
                if (logger) logger(QStringLiteral("[%1] Scan %2: %3 files - multiplex %4 / shift %5 /"
                                                  "Compute SHA %6 / Recalculate %7; cache write back %8 entries %9 ms;"
                                                  "Total time taken %10 ms%11")
                                       .arg(QDateTime::currentDateTime().toString("HH:mm:ss"))
                                       .arg(QDir::toNativeSeparators(job.folder))
                                       .arg(job.files.size())
                                       .arg(jobReused).arg(jobMoved)
                                       .arg(hashCheckedCount).arg(jobRecomputed)
                                       .arg(cacheWrittenCount).arg(cacheWriteMs)
                                       .arg(jobTimer.elapsed())
                                       .arg(slowInfo));
            }

            // Summary of results (the output of all slots + those that did not enter the slot are included in the total result)
            for (CacheSlot &s : cacheSlots) {
                for (FileEntry &fe : s.out)
                    results.push_back(std::move(fe));
            }
            for (FileEntry &fe : noCacheOut)
                results.push_back(std::move(fe));

            stats.reused     += jobReused;
            stats.recomputed += jobRecomputed;
            stats.moved      += jobMoved;

            if (jobRecomputed > 0 || jobMoved > 0)
                qDebug() << "[scanFolders]" << job.folder
                         << "reused" << jobReused << "recomputed" << jobRecomputed
                         << "moved" << jobMoved;
        }

        stats.total = stats.reused + stats.recomputed;
        /*
         * All job ends normally -> Clear the mark of "Not finished last time" (no prompts will be given at next startup).
         * Unclear when canceled: That is exactly the scenario where the user is prompted that "it can still be continued".
         */
        if (!isCancelled())
            cacheio::clearScanJournal();
        qDebug() << "[scanFolders] total" << stats.total
                 << "reused" << stats.reused << "recomputed" << stats.recomputed
                 << "moved" << stats.moved;
        if (outStats) *outStats = stats;

        // Closing: Make sure the progress bar reaches 100%
        if (progress) {
            const int total = totalCount > 0 ? totalCount : done;
            progress(total, total);
        }

        return results;
    }

    /*
     * The backend of the "cache image features" button: scan all images under path and calculate all features,
     * Press [Nearest Write Back] to save the results to disk - there is already image_features.tscch in the subdirectory,
     * The pictures in this subdirectory are written into that one; only the direct files (and deeper directories that do not have their own cache)
     * Just write <path>/image_features.tscch.
     *
     * Returns the number of entries written (less than 0 indicates a parameter/directory error).
     */
    static int cacheImageFeatures(const QString &path,
                                  bool doThumbnail = true,
                                  bool doSHA256 = true,
                                  const std::function<void(int,int)> &progress = {},
                                  const std::function<bool()> &cancelled = {},
                                  QString *outError = nullptr,
                                  CacheUpdateStats *outStats = nullptr);

    /*
     * Cache update (for training set management window/deduplication window):
     * - When image_features.tscch already exists in the directory, the entire tree will not be rescanned:
     * The path is in the cache and the size/modification time has not changed -> reuse directly;
     * The size or modification time has changed -> Confirm with SHA-256: if they are the same, they will be reused, if they are different, they will be recalculated;
     * It exists in the cache but no longer exists in the directory -> automatically eliminated when writing back;
     * Newly added files in the directory -> added after calculating features.
     * - The updated cache is written back to disk.
     * Return the updated complete list of entries (this data is in the memory, there is no need to read the file again).
     */
    static QVector<FileEntry> updateFileEntryCache(const QString &path,
                                                   bool doThumbnail = true,
                                                   bool doSHA256 = true,
                                                   const std::function<void(int,int)> &progress = {},
                                                   const std::function<bool()> &cancelled = {},
                                                   QString *outError = nullptr,
                                                   CacheUpdateStats *outStats = nullptr);

signals:
    void scanProgress(int done, int total);
    void scanFinished(QVector<FileEntry> files,int epoch);
    void logMessage(const QString &msg);

private:
    std::atomic<bool> m_cancel{false};
    std::thread m_thread;
    /* The input in the form of QStringList does not contain cache information, use this to be sure. */
    bool m_cacheEnabled = false;
};

#endif // DEDUPWORKER_H
