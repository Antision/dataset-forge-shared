#ifndef DEDUPUTILS_H
#define DEDUPUTILS_H

#include "deduppch.h"
#include <QByteArray>
#include <QImage>
#include <vector>

namespace dedup {

/*
 * Calculate the SHA-256 raw digest (32 bytes) of a segment of memory (buffer, usually the contents of the entire image file).
 * The result is written to outRaw32 (must have at least 32 bytes of space).
 */
void computeSHA256(const QByteArray &data, char *outRaw32);
/* 32-byte raw digest -> 64-character hex string */
QString sha256ToHex(const char *raw32);
/* Calculate the SHA-256 of the file and return the "file content fingerprint"; return an all-0 summary when the read fails, outOk (optional) indicates whether it was successful */
QByteArray fileSHA256(const QString &path, bool *outOk = nullptr);

/* ------------------------------------------------------------------ */
/* "Current directory SHA list" maintained by current_sha256.json: downloader */
/* ------------------------------------------------------------------ */

/*
 * A record from current_sha256.json.
 * It only has SHA (no pHash/ORB), so the step of "calculating SHA" can only be omitted.
 * Processes that require visual features still need to be calculated by themselves - don't use it as tscch.
 */
struct ShaRecordEntry {
    qint64     size    = -1;
    qint64     mtimeMs = -1;
    QByteArray sha256;            // 32 bytes raw digest
};

/*
 * Collect along the respective parent chains of roots (up to 3 levels, consistent with the search rules of tscch)
 * current_sha256.json, merged into a table of "absolute path (lowercase, forward slash) -> record".
 * When the same path appears multiple times, the one closer to root (found first) shall prevail.
 */
QHash<QString, ShaRecordEntry> loadShaRecords(const QStringList &roots);

/* Write back one of current_sha256.json (relPath is relative to root, unified '/') */
struct ShaWriteItem {
    QString        relPath;
    ShaRecordEntry rec;
};

/*
 * Merge a batch of SHA records into <root>/current_sha256.json (only add/update, not delete).
 * The deduplication window is called after calculating SHA, so that binary/import dedupe will have less disk reads next time.
 * Returns the number of items written/updated; on failure, returns -1 and writes outErr.
 */
int writeShaRecords(const QString &root, const QVector<ShaWriteItem> &items,
                    QString *outErr = nullptr);

/* Path normalization key (lowercase + forward slash + remove ./ and repeat delimiters) */
QString shaRecordKey(const QString &absPath);

/* hits and size/mtime matches -> return true and write the summary */
bool shaRecordFor(const QHash<QString, ShaRecordEntry> &table, const QString &absPath,
                  qint64 size, qint64 mtimeMs, QByteArray *outSha);
/* Convenient judgment: whether two 32-byte digests are the same */
inline bool sameSHA256(const char *a, const char *b) { return std::memcmp(a, b, 32) == 0; }

/* Unified maximum length and width of thumbnails (px) */
constexpr int kThumbnailMaxSize = 128;

/*
 * The "quality" value used uniformly by lossless formats (PNG / lossless WebP).
 * When evaluating which of the two versions is better, it ranks higher than any lossy format.
 */
constexpr int kLosslessQuality = 101;

/*
 * Neutral gear when quality cannot be estimated.
 *
 * Currently it will only be used when lossy WebP parsing fails (file is damaged/truncated, subsequent frames of animation are not
 * keyframe). Normal lossy WebP will take the true estimated value of webpquality, so don't put it again
 * It was used as a shortcut to "lose WebP all 60" - that behavior has been removed.
 */
constexpr int kUnknownQualityRank = 60;

/*
 * Determine the real image format through the file header (more reliable than the extension).
 * Return the name in lowercase format: "jpg" / "png" / "webp" / "gif" / "bmp" / "tif" / "heic" / "avif". If it cannot be determined, an empty string is returned.
 */
QString detectImageFormat(const QByteArray &data);

/* Calculation quality: jpg is estimated using the libjpeg quantization table; png/ is lossless and webp returns kLosslessQuality;
 * Lossy webp parses the quantization index of the VP8 frame header (see webpquality.h), otherwise it returns -1 (indicating that it cannot be estimated). */
int estimateImageQuality(const QByteArray &data, const QString &formatHint = QString());

/*
 * Convert any image matrix into a thumbnail: the longest side does not exceed maxSize, maintaining the aspect ratio.
 * Will correctly handle 16bit / grayscale / BGRA / inputs with different channel numbers.
 */
QImage makeThumbnail(const cv::Mat &src, int maxSize = kThumbnailMaxSize);

/*
 * Read directly from the file and generate thumbnails (read failure returns empty QImage).
 *
 * Implement the "on-demand reduction decoding" of QImageReader (DCT scaling of JPEG / row sampling of PNG),
 * Avoid completely decoding a large image of 1600x2200 for the thumbnail of 128px——
 * The latter is a real performance disaster when hundreds or thousands of rows scroll through the list.
 * Only when the decoder of Qt does not support scaling decoding will it degrade to "full decoding then resize".
 */
QImage makeThumbnailFromFile(const QString &path, int maxSize = kThumbnailMaxSize);

uint64_t computePHash(const cv::Mat &img);
uint64_t computeDHash(const cv::Mat &bgr);
int hammingDistance(uint64_t a, uint64_t b);

/* ============================ ORB Geometry Check ============================ */

/*
 * Feature extraction parameters. When changing this, you must also change the tscch version number of bump cacheio, otherwise the version number in the old cache
 * The descriptor/key point does not match the new version of the criteria (old records will be discarded and recalculated as a whole).
 *
 * Why shrink to the long side 1024 and mention the features (actual measurement 2673x2732):
 * ORB(500) Original image 118ms -> 500 dots are scattered on 7.3 million pixels, with an average of 1 in 15,000 pixels.
 * ORB(800) 1024 16ms -> 7 times faster, and the feature points are much more evenly distributed on the graph
 * Uniform feature points >> Many feature points. The original plan was "slow and sparse".
 */
constexpr int kOrbLongEdge      = 1024;
constexpr int kOrbFeatureCount  = 800;

/*
 * Criteria for geometric verification. Values come from actual measurements (long side 1024/800 characteristics):
 *
 * Sample interior point interior point/hit
 * pair1 Draft-Finished 88 0.90 <- Must pass
 * pair2 Large picture-Thumbnail 334 0.93 <- Must pass
 * Negative sample (across 4 groups) 3-12 0.28-0.67 <- Must pass
 * Negative sample (same page UI screenshots 6 groups) 5-46 0.10-0.35 <- Must pass
 *
 * The two conditions are "AND" related, each blocking a type of false alarm:
 * · minInliers blocks the degenerate solution of "only a dozen points are correct and they happen to line up"
 * · minInlierRatio blocks "many hits but geometrically contradictory" (screenshot of the same page max 46 interior points,
 * But the agreement rate is only 0.19)
 */
struct OrbVerifyOptions {
    float  loweRatio      = 0.75f;  // Lowe ratio test Threshold
    int    minGood        = 12;     // If the number of hits after two-way mutual check is less than this value, no action will be taken. RANSAC
    int    minInliers     = 30;     // Interior point absolute number threshold
    double minInlierRatio = 0.55;   // Interior point/hit,geometric consistency rate
    double ransacThresh   = 3.0;    // Reprojection error (pixels at 1024 coordinates on the long side)
    /*
     * The scale tolerance range of similar transformations. The long side of both pictures has been reduced to 1024 before adding features.
     * Therefore, the scale between two versions of the same picture should be close to 1; the scale collapse to 0 is a degenerate solution (must be rejected).
     */
    double minScale       = 0.2;
    double maxScale       = 5.0;
};

struct OrbVerifyResult {
    int    keypoints   = 0;    // min (number of feature points on both sides), used for coverage
    int    good        = 0;    // Lowe ratio Number of hits passed
    int    inliers     = 0;    // RANSAC internal points
    double inlierRatio = 0.0;  // inliers / good, one of the criteria, is also "ORB similarity" displayed on the interface
    double coverage    = 0.0;  // inliers / keypoints, what proportion of feature points are covered by the inner points
    bool   matched     = false;
};

/*
 * ORB Geometry check: descriptor + key point coordinates -> whether they are "the same picture".
 *
 * Why not homography (cv::findHomography):
 * The homography has 8 degrees of freedom. When there are few points, it is easy to fit ridiculous perspective transformations and "match" two different pictures.
 * And "slight rotation + cropping + scaling" is essentially a similar transformation (4 degrees of freedom: rotation/proportional scaling/translation),
 * Use cv::estimateAffinePartial2D, which happens to be the least underdetermined model and least prone to overfitting.
 * The actual measured points are close to each other (pair1 88 vs 87, pair2 334 vs 339),
 * But the similarity transformation is more conservative on negative samples (cross1B2B: 12 interior points vs homography 5,
 * All are blocked by the "inner point ≥ 30" item).
 *
 * ptsA / ptsB are the key point coordinates of Nx2 CV_32F (the order must correspond one-to-one with the descriptor row).
 * Without key point coordinates, geometric verification cannot be done (only descriptor statistics are left, which is the unreliable old caliber).
 * Therefore, if any one is empty, or the row number does not match the descriptor, matched=false will be returned.
 * The key points are stored in tscch together with the descriptor. This situation will not occur under normal circumstances.
 */
OrbVerifyResult verifyOrbPair(const cv::Mat &descA, const cv::Mat &ptsA,
                              const cv::Mat &descB, const cv::Mat &ptsB,
                              const OrbVerifyOptions &opt = OrbVerifyOptions());

cv::Mat loadMat(const QByteArray &bytes);
QByteArray readDataFromPath(const QString &path);
// cv::Mat loadMatFromPath(const QString &path);

// read image with OpenCV, return BGR cv::Mat (or empty if failed)
cv::Mat readImageBGR(const QByteArray &bytes);
cv::Mat readImageBGRA(const QString &path);
// compute pixel-level diff mask and ratios
// returns mask (CV_8U single channel: 0/255), pixelDiffRatio (nonzero pixels / total pixels), diffAreaRatio (sum of connected components area / total pixels)
// std::tuple<cv::Mat, double, double> computePixelDiff(const cv::Mat &aBGR, const cv::Mat &bBGR);
cv::Mat ensureBGR8(const cv::Mat &src);

/*
 * Return: tuple(grayDiff, pixelDiffRatio, meanDiff)
 * - grayDiff: CV_8UC1, per-pixel absdiff magnitude (0..255)
 * - pixelDiffRatio: double (0..1) = fraction of pixels with grayDiff > thresh
 * - meanDiff: double (0..1) = mean(grayDiff)/255.0
 */
std::tuple<cv::Mat, double, double> computePixelDiff(const cv::Mat &aBGR_in, const cv::Mat &bBGR_in, double threshVal = 4.0);

/*
 * Align a pair of images to the same canvas (used for both pixel comparison and display).
 *
 * The name is deliberately not called makeAlignedPair:datasetwindow.cpp. There is already a **file with the same name**
 * Once a local function has the same name, unqualified calls there will become ambiguous (actual compilation report is C2668).
 *
 * Rules (as required):
 * 1) Canvas = Take the largest value in each direction of the two pictures (union), and the output size on both sides must be the same;
 * 2) Scaling factor = min (canvas width/this picture width, canvas height/this picture height), because the canvas is max,
 * So the coefficient is always >= 1 - **Only amplify, never downsample** (Downsampling will make two different pictures
 * become the same in pixel comparison, thereby mistakenly deleting real data);
 * 3) Specific to a picture:
 * - Both sides are smaller than the other side -> Zoom in to "one side reaches the other side first", and the other side complements the side;
 * - One side is already larger and the other is smaller -> The coefficient is exactly 1, **no scaling at all**, only the side is supplemented;
 * When the coefficient ≈ 1, the edges must also be supplemented; otherwise, the caller resize will stretch the image, resulting in aspect ratio distortion.
 * 4) Use black as the supplementary edge, and divide the left and right/upper and lower halves respectively -> The content is centered in the canvas, and the centers of the two pictures are naturally aligned.
 *
 * The output must be an [independent buffer], and the caller can rewrite it in place without polluting the original image in the cache.
 */
void alignPairToCommonSize(const cv::Mat &A, const cv::Mat &B, cv::Mat &outA, cv::Mat &outB);

QImage cvMatToQImageRGBA(const cv::Mat &src); // for overlay (RGBA)
QImage cvMatToQImageRGB(const cv::Mat &src);

/*
 * Convert the matrix to QImage::Format_RGB32 (opaque 32bpp).
 *
 * Specially used for "large images that need to be displayed repeatedly in the deduplication window". Reason (actual measurement 12.6MP):
 * QPixmap::fromImage(RGB888 / RGBA8888) ≈ 24~29ms —— Full image format conversion must be done every time;
 * QPixmap::fromImage(RGB32) ≈ 0ms —— No conversion is required, QImage can be directly connected to pixmap.
 * Each pair of pictures in the deduplication window must go through this conversion twice, and the highlight timer will continue to redraw.
 * So here we choose to spend one more cvtColor (about 10ms) in the background thread, and save 24ms each time by replacing the UI thread.
 *
 * Note: RGB32 does not have alpha channel, and the 4-channel input alpha will be discarded.
 * For scenes that need to preserve transparency, please use cvMatToDisplayQImage().
 */
QImage cvMatToQImageRGB32(const cv::Mat &src);

/*
 * Special conversion for displaying pictures: first determine whether the picture really has transparent pixels in the background, and then decide on the format.
 * Completely opaque (in most cases, including those "PNG with alpha channels but full 255")
 * -> Format_RGB32, subsequent QPixmap::fromImage and drawing are zero conversion/fastest path;
 * There really are pixels with alpha != 255
 * -> Format_RGBA8888, leave it to the display control to display the checkerboard pattern.
 * The judgment itself (sampling the alpha channel once and taking the minimum value) only runs once in the background and does not occupy the UI thread.
 */
QImage cvMatToDisplayQImage(const cv::Mat &src);

QStringList supportedExtensions(); // list of supported image extensions

/*
 * Is path equal to dir, or below dir (ignoring case, Windows is friendly).
 * Used to determine which tscch / which input folder pipe a file belongs to.
 */
bool isUnderOrEqual(const QString &path, const QString &dir);

/*
 * This file is relative to the "top-level subdirectory" name of rootFolder.
 * rootFolder/x.jpg -> "" (directly placed under rootFolder)
 *   rootFolder/a/x.jpg      -> "a"
 *   rootFolder/a/b/x.jpg    -> "a"
 * When internal == 1 (half-checked), use it to determine whether two files are in the same top-level subdirectory.
 */
QString topLevelSubDirOf(const QString &rootFolder, const QString &filePath);



struct JpegQualityEstimate {
    int quality = -1;              // 1..100, or -1 means it cannot be estimated reliably
    double error = std::numeric_limits<double>::infinity(); // The smaller, the more like the standard IJG table
    double confidence = 0.0;       // 0..1
    bool likelyStandardIJG = false;
};
JpegQualityEstimate estimateJpegQuality(jpeg_decompress_struct* cinfo);



}


#endif // DEDUPUTILS_H
