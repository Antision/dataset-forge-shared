#ifndef FOLDERCOMPARE_H
#define FOLDERCOMPARE_H

/*
 * ============================================================================
 * "Collection priority" directory-level judgment for half-selected internal (half-selected for cb_internal_x)
 * ============================================================================
 *
 * Pure logic: no disk reads and no OpenCV dependency. The caller passes the
 * computed image metadata (pHash/dHash/SHA256/quality/size); this module only:
 * 1) groups by top-level subdirectory (recursive and direct image collection);
 * 2) compares each pair to determine "who contains whom" (collection/subset);
 * 3) produces KeepA / KeepB / NeedsManual (FolderCompareWidget) / Irrelevant.
 *
 * Similarity follows the project's threshold semantics: pHash/dHash Hamming
 * distance and ORB geometric verification. ORB descriptors are cv::Mat and are
 * not touched here; the caller supplies the orbMatch callback.
 */
#include <QByteArray>
#include <QHash>
#include <QPair>
#include <QString>
#include <QStringList>
#include <QVector>

#include <functional>

namespace foldercompare {

/*
 * Conclusion of a ORB geometry check (pure POD).
 * Deliberately not using cv:: type: This module is pure logic and can be tested separately from OpenCV.
 */
struct OrbMatch {
    int    inliers     = 0;    // RANSAC internal points
    double inlierRatio = 0.0;  // Interior point / Lowe hit
};

/* Information required for the judgment of a picture (all from the scan results, no need to read the disk) */
struct ImageItem {
    QString    path;
    int        quality = 0;       // Compression quality estimate (0=unknown)
    qint64     filesize = 0;      // Bytes
    int        width = 0;
    int        height = 0;
    quint64    pHash = 0;
    quint64    dHash = 0;
    QByteArray sha;               // 32-byte binary hash; empty = unknown
    /*
     * ORB Sampling fingerprint of the descriptor (in ascending order, see dedup::orbFingerprintKeys).
     *
     * cv::Mat is deliberately not stored here: this module is pure logic. But
     * "should we run ORB" cannot rely on hashes alone - a cropped or re-encoded
     * copy may have large pHash/dHash distances and be rejected by the hash
     * prefilter before ORB can prove it is the same image. The shared descriptor
     * fingerprint is a cheap, geometry-independent hint: sharing one adds a
     * candidate for ORB verification, while its absence no longer vetoes.
     * Empty = not supplied by the caller; fall back to hash prefiltering.
     */
    QVector<quint32> orbFingerprints;

    qint64 pixels() const { return qint64(width) * height; }
};

struct Options {
    /* Similarity determination (default value consistent with deduplication window) */
    int    pHashThreshold = 10;
    int    dHashThreshold = 10;
    /*
     * ORB Two thresholds for geometric verification (similar to ImageDeduplicateWindow::m_orbMinInliers /
     * m_orbMinInlierRatio consistent). The judgment condition is "AND":
     * Number of interior points >= orbMinInliers and interior points/hits >= orbMinRatio
     */
    int    orbMinInliers = 30;
    double orbMinRatio   = 0.55;

    /*
     * ORB geometry verification callback: (itemA subscript, itemB subscript) -> Verification result.
     * If it is empty, it means not to participate in the judgment (only pHash/dHash/SHA256 is used). It will be called after cheap pre-screening.
     */
    std::function<OrbMatch(int, int)> orbMatch;

    /* Collection judgment */
    int    smallDirMax        = 3;      // "Less than 4" small catalog
    double containRatio       = 0.80;   // Minimum similarity ratio required by large directories
    double manualRatio        = 0.50;   // If it reaches this ratio, it should be looked at manually.
    int    manualIdenticalMin = 2;      // If the number of complete repetitions reaches this number, it should be checked manually.
    double qualityRatio       = 0.98;   // The lowest ratio of the three indicators on the collection side
    /*
     * The threshold of "each has its own unique picture" on both sides (prompt word supplementary rules):
     * No matter how high the similarity rate is, as long as there are >= so many pictures on both sides that don’t match, it means that no one is a clean superset of the other.
     * The direction must be determined by others - automatically judging it as a "subset" will treat the other party's unique works as redundant content.
     */
    int    bothUniqueMin      = 2;
};

/*
 * The similarity score between the two pictures (this is used internally in analyze()).
 * >=3 binary identical, 2..3 ORB hits, 1..2 hash hits, 0 dissimilar.
 * Pure function, called directly by single test - also gives the matter of "under what circumstances is it considered a candidate" an assertable name.
 */
double imageSimilarity(const QVector<ImageItem> &images,int ia,int ib,
                       const Options &opt,bool *outIdentical=nullptr);

/* a top-level subdirectory */
struct DirEntry {
    QString      path;          // absolute path
    QString      name;          // directory name
    int          depth = 1;     // The maximum relative level in the directory (files placed directly inside =1, a/b/x=3)
    QVector<int> images;        // Recursive picture (all descendants)
    QVector<int> directImages;  // Direct pictures (only on this layer)

    int count() const { return images.size(); }
};

/*
 * Matching statistics for primary direction determination.
 *
 * !! The A/B here is not "directory A / directory B", but "matched side / matched side":
 * matchDirs(to, from) -> A = to (this time the candidate collection side), B = from (subset side)
 * bToA = matchDirs(dirA, dirB) -> A=dirA side, B=dirB side
 * aToB = matchDirs(dirB, dirA) -> A=dirB side, B=dirA side <-- the direction is reversed
 * When the interface is displayed according to "Directory A / Directory B", a mapping must be done, see makeView().
 */
struct MatchStats {
    int    nA = 0;              // A side (collection side) recursive picture number
    int    nB = 0;              // B side (subset side) recursive picture number
    int    matched = 0;         // The number of similar corresponding pictures that can be found in A in B
    int    identical = 0;       // where binary exactly the same number

    double avgQualityA = 0.0;   // Only count the A side of matched
    double avgQualityB = 0.0;
    double avgSizeA = 0.0;      // MB
    double avgSizeB = 0.0;
    double avgPixelsA = 0.0;    // Width*Height
    double avgPixelsB = 0.0;
    double avgWidthA = 0.0, avgWidthB = 0.0;    // Only used to display "1024x768"
    double avgHeightA = 0.0, avgHeightB = 0.0;

    double ratio() const { return nB > 0 ? double(matched) / double(nB) : 0.0; }
};

enum class Decision {
    None,     // No collection relationship
    KeepA,    // A is a collection, A should be retained
    KeepB,    // B is a collection
    Manual    // Give to FolderCompareWidget
};

enum class ManualReason {
    None,
    RatioInRange,        // Similarity rate falls between [50%, automatic threshold)
    IdenticalDuplicates, // There are >=2 exact duplicates but insufficient inclusion conditions
    QualityBelow,        // Meets inclusion criteria but has less than 98% quality metric
    EqualSizeSameDepth,  // The quantity is the same/the difference is 1 and the depth cannot be distinguished.
    BothSidesUnique,     // The similarity rate is high enough, but there are >=2 unique pictures left on both sides (no one is a clean superset)
    BothDirections       // Both directions satisfy inclusion (subset of each other), manually determined
};

struct Comparison {
    int          a = -1;
    int          b = -1;
    Decision     decision = Decision::None;
    ManualReason reason = ManualReason::None;

    /* Direction statistics: When A is a candidate collection, look at bToA; when B is a candidate collection, look at aToB */
    MatchStats bToA;
    MatchStats aToB;

    /* Judgment basis (log/test/interface prompt) */
    QString note;

    bool needsManual() const { return decision == Decision::Manual; }
    /*
     * Statistics under the judgment caliber (A=aggregation side, B=subset side). Only give "whether all items on the collection side are not weaker than the subset side"
     * This kind of direction-independent judgment is used; if you want to display it according to "Directory A / Directory B", please go to makeView().
     */
    const MatchStats &activeStats() const { return decision == Decision::KeepB ? aToB : bToA; }
};

struct Analysis {
    QString              rootDir;
    QVector<ImageItem>   images;      // Corresponds to the dirs[].images subscript of Analysis
    QVector<DirEntry>    dirs;
    /* All pairwise combinations of dirs; each a/b has been sorted by "more like a collection first", it is no longer a simple i<j */
    QVector<Comparison>  comparisons;
};

/*
 * Analyze direct subdirectories of several root directories (do not treat deeper directories as independent works).
 *
 * Multiple root directories = one session puts them in the same pool for processing:
 * · The grouping key is "which root it belongs to + the first-level subdirectory under the root", so E:/A/sub1 and E:/B/sub1
 * are two different groups (the same names will not be merged together);
 * · Pairwise comparison between groups **also done across roots** (A/sub1 ↔ B/sub1 will also draw the same conclusion),
 * This is exactly the meaning of "input multiple root directories and process them uniformly";
 * · Depth (depth) is calculated based on the level of the file relative to its own root, not relative to a public prefix.
 *
 * The paths in images must fall within roots, and the order does not matter.
 */
Analysis analyze(const QStringList &roots,
                 const QVector<ImageItem> &images,
                 const Options &opt);

/* Convenient reloading of single root directories (old call sites and tests continue to work) */
inline Analysis analyze(const QString &rootDir,
                        const QVector<ImageItem> &images,
                        const Options &opt)
{
    return analyze(QStringList{rootDir}, images, opt);
}

/* Single pair judgment: The subscripts in dirA/dirB all point to images */
Comparison decide(const DirEntry &dirA, const DirEntry &dirB,
                  const QVector<ImageItem> &images, const Options &opt);

/* ---------------- Interface view (for FolderCompareWidget) ---------------- */
struct CompareView {
    QString dirA;
    QString dirB;
    QString keepHint;              // "A"/"B"/""(no automatic suggestions)

    int countA = 0;                // Number of recursive pictures
    int countB = 0;

    double qualityA = 0.0, qualityB = 0.0;   // Average quality of similarly matched images
    double sizeA = 0.0, sizeB = 0.0;         // MB
    double pixelsA = 0.0, pixelsB = 0.0;     // Average total number of pixels (for comparison)
    double widthA = 0.0, heightA = 0.0;      // Average width and height (for display)
    double widthB = 0.0, heightB = 0.0;
    /*
     * The caliber of lb_duplicate_count = the number of pictures "similarly hit" on each side (not logarithmic,
     * nor "number of files that can be overwritten"). Both sides match one-to-one, so are usually equal;
     * It is a count rather than an indicator of merit, and the interface must not treat it as "more is better".
     */
    int duplicateA = 0;                      // Number of similar pictures matched on the A side
    int duplicateB = 0;                      // Number of similar pictures matched on the B side
    /* Are there any similar images matched: false When the quality/size/resolution is displayed N/A instead of 0 */
    bool hasMatch = false;

    QString note;                  // Judgment basis
    QStringList previewA;          // Thumbnail path (up to 4 images)
    QStringList previewB;
};

/* The first/middle two/last pictures (sorted by path), if there are less than 4 pictures, the actual number will be used */
QStringList previewPaths(const DirEntry &dir, const Analysis &analysis);

CompareView makeView(const Comparison &cmp, const DirEntry &dirA, const DirEntry &dirB,
                     const Analysis &analysis);

/*
 * Single greedy matching (open for testing): Find one for each picture of subset in collection
 * The most similar image that is not already occupied.
 */
MatchStats matchForTest(const DirEntry &collection, const DirEntry &subset,
                        const QVector<ImageItem> &images, const Options &opt);

/*
 * Exactly repeat the final attribution of the picture (cue word 4.2).
 * deletedFromA / deletedFromB: The number of pictures removed from both sides due to duplication removal this time
 * folderKeepIsA: directory-level collection determines whether "A" should be retained
 * Rules: The side with fewer moves will be retained first; if they are equal, the result will be determined by the set.
 * Returning RestoreToSubset means to restore the completely duplicate files that were previously removed from the subset side.
 */
enum class ExactDupAction { KeepCurrent, RestoreToSubset };
ExactDupAction decideExactDupRestore(int deletedFromA, int deletedFromB, bool folderKeepIsA);

/* Round to specified decimal places (shared by interface/test to ensure consistent display caliber) */
QString formatDouble(double v, int decimals);

/*
 * Half-selected internal The sort key of "directory pair grouping" when deduplicating.
 *
 * Purpose: The picture pair list of ImageDeduplicateWindow is based on "Which two top-level directories do this pair of files belong to?"
 * Grouping allows users to process similar pictures between A and B together, and then process A and C——
 * Instead of being interrupted by images from three directories in the same browsing session.
 *
 * Rules:
 * - Make cleanPath + lowercase for both directories (Windows is case-insensitive and cannot be divided into two groups because C:\A and c:\a);
 * - The two are sorted lexicographically and then spliced, so A↔B and B↔A get the same key (the direction is determined by the positioning and cannot affect the grouping);
 * - Delimited by '\n': it is smaller than any printable character, ensuring that "a" < "ab" This prefix relationship is still in lexicographic order.
 *
 * When any directory is empty (the file is placed directly under the input root directory and does not belong to any top-level subdirectory), an empty string is returned.
 * The caller should sort empty strings first - these files do not belong to a "directory pair".
 */
QString folderPairSortKey(const QString &dirA, const QString &dirB);

} // namespace foldercompare

#endif // FOLDERCOMPARE_H
