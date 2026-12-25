#include "deduputils.h"
#include "dedupenv.h"
#include "webpquality.h"
#include "imageio.h"
#include "heifimage.h"

#include <QDateTime>
#include <QFile>
#include <QFileInfo>

#include <climits>
#include <setjmp.h>

#include <QDir>
#include <QSet>
#include <QFile>
#include <QJsonDocument>
#include <QSaveFile>
#include <QJsonObject>
#include <QJsonParseError>
#if defined(_MSC_VER)
#  include <nmmintrin.h>   // _mm_popcnt_u64:verifyOrbPair's handwriting Hamming
#  define DEDUP_OPTIMIZE_ON()  __pragma(optimize("", on))
#  define DEDUP_OPTIMIZE_OFF() __pragma(optimize("", off))
#else
#  define DEDUP_OPTIMIZE_ON()
#  define DEDUP_OPTIMIZE_OFF()
#endif

using namespace dedup;

void dedup::computeSHA256(const QByteArray &data, char *outRaw32)
{
    if (!outRaw32) return;
    QCryptographicHash h(QCryptographicHash::Sha256);
    if (!data.isEmpty())
        h.addData(data);
    const QByteArray digest = h.result(); // 32 bytes
    std::memset(outRaw32, 0, 32);
    std::memcpy(outRaw32, digest.constData(),
                static_cast<size_t>(std::min<int>(32, digest.size())));
}

QString dedup::sha256ToHex(const char *raw32)
{
    if (!raw32) return QString();
    return QString::fromLatin1(QByteArray(raw32, 32).toHex());
}

QByteArray dedup::fileSHA256(const QString &path, bool *outOk)
{
    if (outOk) *outOk = false;

    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return QByteArray(32, '\0');

    QCryptographicHash h(QCryptographicHash::Sha256);
    bool readOk = true;
    while (!f.atEnd()) {
        const QByteArray chunk = f.read(1 << 20); // 1MB
        if (chunk.isEmpty()) {
            if (f.error() != QFileDevice::NoError) readOk = false;
            break;
        }
        h.addData(chunk);
    }
    f.close();

    const QByteArray digest = h.result();
    if (digest.size() != 32 || !readOk)
        return QByteArray(32, '\0');

    if (outOk) *outOk = true;
    return digest;
}

QImage dedup::makeThumbnail(const cv::Mat &src, int maxSize)
{
    if (src.empty() || maxSize <= 0) return QImage();

    cv::Mat bgr = ensureBGR8(src);
    if (bgr.empty()) return QImage();

    const int w = bgr.cols;
    const int h = bgr.rows;
    if (w <= 0 || h <= 0) return QImage();

    const double scale = std::min(1.0,
        static_cast<double>(maxSize) / static_cast<double>(std::max(w, h)));
    const int tw = std::max(1, static_cast<int>(std::lround(w * scale)));
    const int th = std::max(1, static_cast<int>(std::lround(h * scale)));

    cv::Mat resized;
    if (tw == w && th == h)
        resized = bgr;
    else
        cv::resize(bgr, resized, cv::Size(tw, th), 0, 0,
                   scale < 1.0 ? cv::INTER_AREA : cv::INTER_LINEAR);

    return cvMatToQImageRGB(resized);
}

QImage dedup::makeThumbnailFromFile(const QString &path, int maxSize)
{
    if (path.isEmpty() || maxSize <= 0) return QImage();

    /*
     * Prioritize the "zoom decoding" of QImageReader.
     *
     * Lazy loading of the list will generate 2 thumbnails for each of dozens of rows in one go. If each picture is taken first
     * The large image of 1600x2200 is completely decoded into BGR (about 10MP / 30MB) and then reduced to 128,
     * The memory bandwidth and out-of-bounds access alone are enough to freeze UI.
     *
     * QImageReader::setScaledSize will cause the underlying decoder to directly output the target size during the decoding stage:
     * - JPEG (via libjpeg): Go to DCT 1/2, 1/4, 1/8 scaling, and only calculate the required coefficients;
     * - PNG: progressive sampling;
     * Format that cannot be scaled decoded (some TIFF/BMP plug-ins) fall back to full decoding.
     */
    {
        QImageReader reader(path);
        imageio::configureReader(reader, path);
        reader.setAutoTransform(true);   // Respect the EXIF direction, which is consistent with what you see in "Open Image"
        if (reader.canRead()) {
            const QSize src = reader.size();
            if (src.isValid() && src.width() > 0 && src.height() > 0) {
                // For large images, use "shrink at least this much". The decoder will only give results that are no smaller than this size.
                // Then use OpenCV to do the final step of scaling to the exact size (the quality is more stable).
                const double scale = std::min(1.0,
                    static_cast<double>(maxSize) / static_cast<double>(std::max(src.width(), src.height())));
                const int tw = std::max(1, static_cast<int>(std::lround(src.width()  * scale)));
                const int th = std::max(1, static_cast<int>(std::lround(src.height() * scale)));

                /*
                 * Just seek the benefit of "reduced decoding": set the target size smaller than the original image.
                 * If the original image is ≤ maxSize, just read it in full (it is very small anyway).
                 */
                if (scale < 1.0)
                    reader.setScaledSize(QSize(tw, th));

                const QImage img = reader.read();
                if (!img.isNull()) {
                    if (img.width() <= maxSize && img.height() <= maxSize)
                        return img;
                    // The scaling decoding gives a result that is "not smaller than" the target size, and then shrink it accurately again.
                    return img.scaled(maxSize, maxSize, Qt::KeepAspectRatio,
                                      Qt::SmoothTransformation);
                }
            }
        }
    }

    // Fall back to OpenCV full decoding path (some plug-ins do not support zoom decoding)
    const QByteArray data = readDataFromPath(path);
    if (data.isEmpty()) return QImage();
    try {
        return makeThumbnail(loadMat(data), maxSize);
    } catch (...) {
        return QImage();
    }
}

/* ==================== Image format recognition & quality estimation ==================== */

QString dedup::detectImageFormat(const QByteArray &data)
{
    if (data.size() < 12) return QString();

    const uchar *p = reinterpret_cast<const uchar*>(data.constData());
    const int n = data.size();

    if (p[0] == 0xFF && p[1] == 0xD8 && p[2] == 0xFF) return QStringLiteral("jpg");
    if (p[0] == 0x89 && data.mid(1, 3) == "PNG")     return QStringLiteral("png");
    if (p[0] == 'G' && p[1] == 'I' && p[2] == 'F')   return QStringLiteral("gif");
    if (p[0] == 'B' && p[1] == 'M')                  return QStringLiteral("bmp");
    if ((p[0] == 'I' && p[1] == 'I' && p[2] == 0x2A) ||
        (p[0] == 'M' && p[1] == 'M' && p[2] == 0x00)) return QStringLiteral("tif");
    if (n >= 12 && data.mid(0, 4) == "RIFF" && data.mid(8, 4) == "WEBP")
        return QStringLiteral("webp");

    /*
     * ISO-BMFF container (HEIC/HEIF/AVIF): 4-byte box size, "ftyp", major brand.
     * These files are saved under a .jpg name often enough. Without recognizing
     * them the caller falls back to the file extension ("jpg") and hands raw
     * HEIC bytes to libjpeg, which bails out with exit() on "Not a JPEG file".
     * The bundled OpenCV cannot decode them either, so they are recorded as
     * an unreadable format instead of crashing the scan.
     * containerFormat() checks the compatible brands before the generic
     * mif1/msf1 brand so an AVIF file is not reported as HEIC.
     */
    if (data.mid(4, 4) == "ftyp") {
        const QByteArray container = imageio::containerFormat(data.left(64));
        if (!container.isEmpty()) return QString::fromLatin1(container);
    }

    return QString();
}

/*
 * The quality of WebP is estimated in webpquality.cpp (RFC 6386's bool decoder + VP8 quantization
 * Index), which does not rely on Qt/OpenCV, so it is convenient to use independent probes to return real files.
 *
 * Note: The 10th byte of the frame header is not quant index (but the high byte of the height), and RFC is in 6386
 * bit0=0 is keyframe; webpquality.cpp is analyzed by RFC 6386.
 */

/* The "lossless" constants in the two places must be consistent. If you change one and forget the other, it will be reported directly during compilation. */
static_assert(kLosslessQuality == webpquality::kLosslessQuality,
              "dedup::kLosslessQuality and webpquality::kLosslessQuality must be consistent");

namespace {

/*
 * libjpeg's default error handler (installed by jpeg_std_error) calls exit()
 * on any fatal decode error such as "Not a JPEG file" or a bogus marker length.
 * That terminates the whole process and cannot be caught by try/catch, so one
 * mislabeled or corrupt file would take the entire feature scan down with it.
 * Install an error manager that jumps back to the caller instead, letting
 * estimateImageQuality() return -1 and the scan continue with the next file.
 */
struct JpegErrorCatcher {
    jpeg_error_mgr pub;
    jmp_buf jump;
};

void jpegErrorExit(j_common_ptr cinfo)
{
    auto *err = reinterpret_cast<JpegErrorCatcher *>(cinfo->err);
    longjmp(err->jump, 1);
}

} // namespace

int dedup::estimateImageQuality(const QByteArray &data, const QString &formatHint)
{
    if (data.isEmpty()) return -1;

    QString fmt = detectImageFormat(data);
    if (fmt.isEmpty()) {
        // Return to extension (some format headers are special, such as jpe)
        fmt = formatHint.toLower();
        if (fmt.startsWith(QLatin1String("jp")) &&
            (fmt.endsWith(QLatin1Char('g')) || fmt.endsWith(QLatin1Char('e'))))
            fmt = QStringLiteral("jpg");
    }

    if (fmt == QLatin1String("jpg")) {
        jpeg_decompress_struct cinfo{};
        JpegErrorCatcher jerr{};
        cinfo.err = jpeg_std_error(&jerr.pub);
        jerr.pub.error_exit = jpegErrorExit;

        volatile bool created = false;
        if (setjmp(jerr.jump)) {
            if (created)
                jpeg_destroy_decompress(&cinfo);
            return -1;
        }

        jpeg_create_decompress(&cinfo);
        created = true;
        jpeg_mem_src(&cinfo,
                     reinterpret_cast<const unsigned char*>(data.constData()),
                     static_cast<unsigned long>(data.size()));
        jpeg_read_header(&cinfo, TRUE);
        const int q = estimateJpegQuality(&cinfo).quality;
        jpeg_destroy_decompress(&cinfo);
        return q;
    }

    if (fmt == QLatin1String("png"))
        return kLosslessQuality;   // PNG is a lossless format

    if (fmt == QLatin1String("webp"))
        return webpquality::estimate(reinterpret_cast<const uchar*>(data.constData()),
                                     static_cast<size_t>(data.size())); // Lossless->101, lossy->estimated value

    if (fmt == QLatin1String("heic"))
        return imageio::estimateHeifQuality(data);

    return -1;
}

namespace {

/*
 * Unify it into CV_8UC1 and then calculate the hash.
 *
 * PNG with alpha is 4 channels, directly giving it to cv::dct will trigger single channel CV_Assert;
 * The 16-bit image will also cause dHash to read the wrong line through ptr<uchar>, so it is uniformly converted to CV_8UC1.
 */
cv::Mat gray8ForHash(const cv::Mat &src)
{
    if (src.empty())
        return {};
    cv::Mat gray;
    if (src.channels() == 1)
        gray = src;
    else if (src.channels() == 3)
        cv::cvtColor(src, gray, cv::COLOR_BGR2GRAY);
    else if (src.channels() == 4)
        cv::cvtColor(src, gray, cv::COLOR_BGRA2GRAY);
    else {
        std::vector<cv::Mat> ch;
        cv::split(src, ch);
        gray = ch.empty() ? cv::Mat() : ch.front();
    }
    if (gray.empty())
        return {};
    if (gray.depth() != CV_8U) {
        cv::Mat g8;
        const double scale = (gray.depth() == CV_16U) ? (1.0 / 257.0) : 1.0;
        gray.convertTo(g8, CV_8U, scale);
        return g8;
    }
    return gray;
}

} // namespace

uint64_t dedup::computePHash(const cv::Mat &img) {
    if (img.empty()) return 0;
    cv::Mat gray = gray8ForHash(img);
    if (gray.empty()) return 0;
    cv::Mat resized;
    cv::resize(gray, resized, cv::Size(32,32), 0,0, cv::INTER_AREA);
    resized.convertTo(resized, CV_32F);
    cv::Mat dctmat;
    cv::dct(resized, dctmat);
    std::vector<float> vals;
    for(int r=0;r<8;++r) for(int c=0;c<8;++c) vals.push_back(dctmat.at<float>(r,c));
    std::vector<float> v2 = vals;
    std::nth_element(v2.begin(), v2.begin() + v2.size()/2, v2.end());
    float median = v2[v2.size()/2];
    uint64_t hash = 0;
    for(size_t i=0;i<vals.size();++i) if (vals[i] > median) hash |= (uint64_t(1) << i);
    return hash;
}

namespace {

/*
 * The results of kNN (k=2): nearest neighbor subscript, nearest distance, next closest distance.
 * verifyOrbPair only uses these three things (ratio test + two-way mutual query).
 */
struct KnnHit {
    int bestIdx    = -1;
    int bestDist   = INT_MAX;
    int secondDist = INT_MAX;
};

/*
 * Handwritten Hamming kNN, replacing cv::BFMatcher::knnMatch(..., 2).
 *
 * Why write it yourself (actual test, 800x800 descriptor, native Debug build):
 *     cv::BFMatcher::knnMatch      12~13 ms
 * This section popcnt double cycle 1.5~2 ms
 * In the pair building stage, each pair of candidate pictures needs to be run twice, and the difference between tens of thousands of pairs is just a few minutes - this is the big reason why "it takes a long time to scan the card".
 * BFMatcher is slow not in the algorithm, but in: general distance distribution, maintaining/sorting k candidates for each query,
 * And an internal layer of parallel_for_ (800 queries are split into the thread pool, and the scheduling overhead of a single call is greater than the calculation).
 * The amount of data here is only 800x32B x 2 = 51KB, the whole thing is stuffed in L2, and the double cycle is the fastest.
 *
 * The semantics must be consistent with BFMatcher: if the distance is the same, take the smaller one (best uses strictly less than,
 * second uses strictly less than secondDist), so that the result is the same bit by bit as the old implementation (30 pairs of real
 * Descriptor comparison verifies that the first nearest neighbor is completely consistent).
 *
 * Note: This project runs daily on Debug (/Od), so optimization is explicitly turned on here——
 * Pure numerical loop, no side effects, optimization does not change the semantics.
 */
DEDUP_OPTIMIZE_ON()
static inline int hammingWords(const quint64 *a, const quint64 *b, int words)
{
    int d = 0;
    for (int k = 0; k < words; ++k)
        d += int(_mm_popcnt_u64(a[k] ^ b[k]));
    return d;
}

static bool knn2Hamming(const cv::Mat &A, const cv::Mat &B, std::vector<KnnHit> &out)
{
    if (A.empty() || B.empty()) return false;
    if (A.type() != CV_8U || B.type() != CV_8U) return false;
    if (A.cols != B.cols || A.cols % 8 != 0) return false;
    if (!A.isContinuous() || !B.isContinuous()) return false;
    if (A.rows < 2 || B.rows < 2) return false;

    const int na = A.rows, nb = B.rows, words = A.cols / 8;
    out.assign(size_t(na), KnnHit());

    const quint64 *baseA = reinterpret_cast<const quint64 *>(A.data);
    const quint64 *baseB = reinterpret_cast<const quint64 *>(B.data);

    for (int i = 0; i < na; ++i) {
        const quint64 *a = baseA + size_t(i) * size_t(words);
        int d1 = INT_MAX, d2 = INT_MAX, j1 = -1;
        for (int j = 0; j < nb; ++j) {
            const int d = hammingWords(a, baseB + size_t(j) * size_t(words), words);
            if (d < d1) { d2 = d1; d1 = d; j1 = j; }
            else if (d < d2) { d2 = d; }
        }
        out[size_t(i)].bestIdx    = j1;
        out[size_t(i)].bestDist   = d1;
        out[size_t(i)].secondDist = d2;
    }
    return true;
}
DEDUP_OPTIMIZE_OFF()

/* cv::BFMatcher Go to the bottom of this (the descriptor is not an integer multiple of 8 bytes / the memory is not continuous) */
static void knn2Bf(const cv::Mat &A, const cv::Mat &B, std::vector<KnnHit> &out)
{
    cv::BFMatcher matcher(cv::NORM_HAMMING, /*crossCheck=*/false);
    std::vector<std::vector<cv::DMatch>> knn;
    matcher.knnMatch(A, B, knn, 2);

    out.assign(size_t(A.rows), KnnHit());
    for (int i = 0; i < int(knn.size()) && i < A.rows; ++i) {
        const auto &v = knn[size_t(i)];
        if (v.empty()) continue;
        out[size_t(i)].bestIdx  = v[0].trainIdx;
        out[size_t(i)].bestDist = int(v[0].distance);
        if (v.size() >= 2) out[size_t(i)].secondDist = int(v[1].distance);
    }
}

/*
 * kNN + Lowe ratio test in one direction.
 * Returns "the number of hits through ratio"; out is provided for the caller to do two-way mutual checking.
 */
static int knn2AndRatio(const cv::Mat &A, const cv::Mat &B, double ratio,
                        std::vector<KnnHit> &out)
{
    if (!knn2Hamming(A, B, out))
        knn2Bf(A, B, out);

    int pass = 0;
    for (const KnnHit &h : out) {
        if (h.secondDist == INT_MAX || h.bestDist == INT_MAX) continue;
        if (double(h.bestDist) < ratio * double(h.secondDist)) ++pass;
    }
    return pass;
}

} // namespace

dedup::OrbVerifyResult dedup::verifyOrbPair(const cv::Mat &descA, const cv::Mat &ptsA,
                                            const cv::Mat &descB, const cv::Mat &ptsB,
                                            const OrbVerifyOptions &opt)
{
    OrbVerifyResult r;

    if (descA.empty() || descB.empty()) return r;
    if (descA.type() != CV_8U || descB.type() != CV_8U) return r;
    if (descA.cols != descB.cols) return r;

    /*
     * Geometry checks must have coordinates. When there are no coordinates (or the number of lines does not match, for example, the cache is truncated)
     * Directly return "no match" - it is better to miss than to fall back to "only look at descriptor statistics"
     * It will reduce the draft/finished product to 0.1, and raise the irrelevant figure to 0.09.
     */
    if (ptsA.empty() || ptsB.empty()) return r;
    if (ptsA.type() != CV_32F || ptsB.type() != CV_32F) return r;
    if (ptsA.cols < 2 || ptsB.cols < 2) return r;
    if (ptsA.rows != descA.rows || ptsB.rows != descB.rows) return r;

    r.keypoints = std::min(descA.rows, descB.rows);
    if (r.keypoints <= 0) return r;

    try {
        /*
         * One-way pre-check first: if the ratio-test pass count from A to B is
         * below minGood, skip the reverse pass (the expensive step). Most
         * candidate pairs are rejected here.
         */
        std::vector<KnnHit> ab;
        const int forwardPass = knn2AndRatio(descA, descB, double(opt.loweRatio), ab);
        if (forwardPass < opt.minGood) return r;

        std::vector<KnnHit> ba;
        knn2AndRatio(descB, descA, double(opt.loweRatio), ba);

        /*
         * ===== Must check each other in both directions, one-way knnMatch will be fatal =====
         *
         * When only using kNN of A->B, there is no constraint that "one B point can only be claimed by one A point":
         * Dozens of descriptors in A can simultaneously regard the same descriptor in B as the best match.
         * So estimateAffinePartial2D will give a degenerate solution of [scale ≈ 0]——
         * If the entire area of A is compressed into the same point of B, the reprojection error will of course be extremely small.
         * The number of internal points soared to dozens.
         *
         * Actual measurement: a screenshot of the mobile phone interface of 390x844 and an illustration of 2131x3409,
         * This can "match" 55 hits / 53 interior points / consistency rate 0.96, and the B side interior point bounding box is 0x0
         * (all fall into the same spot). This is pure false positive.
         *
         * Only after passing ratio test in both directions and being the best for each other will we stay.
         */
        std::vector<cv::Point2f> src, dst;
        src.reserve(size_t(descA.rows));
        dst.reserve(size_t(descA.rows));
        for (int ia = 0; ia < descA.rows && ia < int(ab.size()); ++ia) {
            const KnnHit &h = ab[size_t(ia)];
            if (h.bestIdx < 0 || h.secondDist == INT_MAX) continue;
            if (!(double(h.bestDist) < double(opt.loweRatio) * double(h.secondDist))) continue;

            const int ib = h.bestIdx;
            if (ib < 0 || ib >= int(ba.size())) continue;
            const KnnHit &hb = ba[size_t(ib)];
            if (hb.bestIdx != ia) continue;              // Not the best for each other -> throw away
            if (hb.secondDist == INT_MAX) continue;
            if (!(double(hb.bestDist) < double(opt.loweRatio) * double(hb.secondDist))) continue;

            src.push_back(ptsA.at<cv::Vec2f>(ia, 0));
            dst.push_back(ptsB.at<cv::Vec2f>(ib, 0));
        }
        r.good = static_cast<int>(src.size());
        if (r.good < opt.minGood) return r;

        /*
         * Similarity transformation (rotation + scaling + translation) instead of homography:
         * With 4 degrees of freedom, when there are fewer points, it will not fit an absurd perspective like the 8-degree-of-freedom homography.
         * Combine the two pictures that "happen to have some correspondence" into one.
         */
        cv::Mat inlierMask;
        const cv::Mat M = cv::estimateAffinePartial2D(src, dst, inlierMask,
                                                      cv::RANSAC, opt.ransacThresh,
                                                      500, 0.99, 10);
        if (M.empty() || inlierMask.empty()) return r;

        /*
         * Scale rationality check: The long sides of both pictures have been reduced to less than 1024 before extraction.
         * Therefore, the scale of similarity transformation between two versions of the same picture should be close to 1.
         * If the scale collapses to 0 (the degenerate solution mentioned above) or is ridiculously large, we will not recognize it.
         */
        const double scale = std::sqrt(double(M.at<double>(0, 0)) * M.at<double>(0, 0)
                                       + double(M.at<double>(1, 0)) * M.at<double>(1, 0));
        if (!(scale >= opt.minScale && scale <= opt.maxScale)) return r;

        r.inliers     = cv::countNonZero(inlierMask);
        r.inlierRatio = static_cast<double>(r.inliers) / static_cast<double>(r.good);
        r.coverage    = static_cast<double>(r.inliers) / static_cast<double>(r.keypoints);
        r.matched     = (r.inliers >= opt.minInliers)
                        && (r.inlierRatio >= opt.minInlierRatio);
    } catch (...) {
        // OpenCV Internal exceptions (memory/extreme input) are treated as "mismatches" and will never be allowed to pop up to interrupt scanning.
        r.inliers     = 0;
        r.inlierRatio = 0.0;
        r.coverage    = 0.0;
        r.matched     = false;
    }

    return r;
}
uint64_t dedup::computeDHash(const cv::Mat &bgr)
{
    if (bgr.empty())
        return 0;

    cv::Mat gray = gray8ForHash(bgr);
    if (gray.empty())
        return 0;

    // resize to 9x8
    cv::Mat resized;
    cv::resize(gray, resized, cv::Size(9, 8), 0, 0, cv::INTER_LINEAR);

    uint64_t hash = 0;
    int bit = 63;

    for (int y = 0; y < 8; ++y) {
        const uchar* row = resized.ptr<uchar>(y);
        for (int x = 0; x < 8; ++x) {
            if (row[x] > row[x + 1]) {
                hash |= (uint64_t(1) << bit);
            }
            bit--;
        }
    }

    return hash;
}

int dedup::hammingDistance(uint64_t a, uint64_t b) {
#ifdef _MSC_VER
    return __popcnt64(a ^ b);
#else
    return __builtin_popcountll(a ^ b);
#endif
}

namespace {
/* OpenCV cannot decode HEIC; go through libheif and convert to BGR for hashing/features. */
cv::Mat heifBytesToBgr(const QByteArray &bytes)
{
    QImage qimg = imageio::decodeHeif(bytes);
    if (qimg.isNull()) return cv::Mat();
    const bool hasAlpha = qimg.hasAlphaChannel();
    qimg = qimg.convertToFormat(hasAlpha ? QImage::Format_RGBA8888 : QImage::Format_RGB888);
    const int channels = hasAlpha ? 4 : 3;
    cv::Mat src(qimg.height(), qimg.width(), CV_8UC(channels),
                const_cast<uchar *>(qimg.constBits()), static_cast<size_t>(qimg.bytesPerLine()));
    cv::Mat bgr;
    cv::cvtColor(src, bgr, hasAlpha ? cv::COLOR_RGBA2BGR : cv::COLOR_RGB2BGR);
    return bgr;
}
} // namespace

cv::Mat dedup::loadMat(const QByteArray &bytes) {
    if (bytes.isEmpty()) return cv::Mat();
    if (imageio::isHeifHeader(bytes)) {
        try { return heifBytesToBgr(bytes); } catch (...) { return cv::Mat(); }
    }
    try {
        // copy into std::vector<uchar> for cv::imdecode
        std::vector<uchar> buf;
        buf.assign((uchar*)bytes.constData(), (uchar*)bytes.constData() + bytes.size());

        cv::Mat img = cv::imdecode(buf, cv::IMREAD_UNCHANGED);
        return img;
    } catch (...) {
        // Malformed or unsupported data: behave like an undecodable image instead of throwing.
        return cv::Mat();
    }
}
QByteArray dedup::readDataFromPath(const QString &path){
    QFile f(path);
    if (!f.exists()) {
        // File does not exist
        return QByteArray{};
    }
    if (!f.open(QIODevice::ReadOnly)) {
        // Open failed (permissions/locks, etc.)
        return QByteArray{};
    }
    return f.readAll();
}

cv::Mat dedup::readImageBGR(const QByteArray &bytes) {
    try {
        cv::Mat img = loadMat(bytes);
        if (img.empty()) return img;
        if (img.channels() == 4) {
            cv::Mat bgr;
            cv::cvtColor(img, bgr, cv::COLOR_BGRA2BGR);
            return bgr;
        }
        return img;
    } catch (...) {
        return cv::Mat();
    }
}

// Auxiliary function for estimating quality (based on libjpeg standard table least squares matching)


static inline double jpegQualityToScale(int q) {
    q = std::clamp(q, 1, 100);
    return (q < 50) ? (5000.0 / q) : (200.0 - 2.0 * q);
}

static inline int scaledQuant(unsigned int stdVal, double scale) {
    int v = static_cast<int>((stdVal * scale + 50.0) / 100.0);
    return std::clamp(v, 1, 255);
}

static double tableError(const JQUANT_TBL* tbl,
                         const std::array<unsigned int, 64>& stdTbl,
                         double scale)
{
    if (!tbl) return std::numeric_limits<double>::infinity();

    double err = 0.0;
    for (int i = 0; i < 64; ++i) {
        const int actual = static_cast<int>(tbl->quantval[i]);
        const int predicted = scaledQuant(stdTbl[i], scale);

        const double diff = static_cast<double>(actual - predicted);

        // Normalization to avoid large numerical values dominating errors
        const double denom = std::max(1.0, static_cast<double>(std::max(actual, predicted)));
        err += (diff * diff) / (denom * denom);
    }

    return err / 64.0;
}

JpegQualityEstimate dedup::estimateJpegQuality(jpeg_decompress_struct* cinfo) {
    static const std::array<unsigned int, 64> kStdLuma = {
        16, 11, 10, 16, 24, 40, 51, 61,
        12, 12, 14, 19, 26, 58, 60, 55,
        14, 13, 16, 24, 40, 57, 69, 56,
        14, 17, 22, 29, 51, 87, 80, 62,
        18, 22, 37, 56, 68,109,103, 77,
        24, 35, 55, 64, 81,104,113, 92,
        49, 64, 78, 87,103,121,120,101,
        72, 92, 95, 98,112,100,103, 99
    };

    static const std::array<unsigned int, 64> kStdChroma = {
        17, 18, 24, 47, 99, 99, 99, 99,
        18, 21, 26, 66, 99, 99, 99, 99,
        24, 26, 56, 99, 99, 99, 99, 99,
        47, 66, 99, 99, 99, 99, 99, 99,
        99, 99, 99, 99, 99, 99, 99, 99,
        99, 99, 99, 99, 99, 99, 99, 99,
        99, 99, 99, 99, 99, 99, 99, 99,
        99, 99, 99, 99, 99, 99, 99, 99
    };

    JpegQualityEstimate result{};

    if (!cinfo) return result;

    const JQUANT_TBL* lumaTbl = cinfo->quant_tbl_ptrs[0];
    const JQUANT_TBL* chromaTbl = cinfo->quant_tbl_ptrs[1];

    if (!lumaTbl && !chromaTbl) {
        return result;
    }

    double bestError = std::numeric_limits<double>::infinity();
    int bestQ = -1;

    for (int q = 1; q <= 100; ++q) {
        const double scale = jpegQualityToScale(q);

        double err = 0.0;
        int usedTables = 0;

        if (lumaTbl) {
            err += tableError(lumaTbl, kStdLuma, scale);
            ++usedTables;
        }
        if (chromaTbl) {
            err += tableError(chromaTbl, kStdChroma, scale);
            ++usedTables;
        }

        if (usedTables == 0) continue;
        err /= usedTables;

        if (err < bestError) {
            bestError = err;
            bestQ = q;
        }
    }

    result.quality = bestQ;
    result.error = bestError;

    // Experience threshold: The smaller the value, the more like the "standard IJG/libjpeg quality scaling table"
    // exact match when error = 0
    result.likelyStandardIJG = (bestQ != -1 && bestError < 0.002);

    // Confidence is only a heuristic indicator in engineering, not a probability in the mathematical sense.
    if (bestQ != -1 && std::isfinite(bestError)) {
        result.confidence = std::exp(-bestError * 14.0);
        result.confidence = std::clamp(result.confidence, 0.0, 1.0);
    }

    return result;
}
/*
 * Return: tuple(grayDiff, pixelDiffRatio, meanDiff)
 * - grayDiff: CV_8UC1, per-pixel absdiff magnitude (0..255)
 * - pixelDiffRatio: double (0..1) = fraction of pixels with grayDiff > thresh
 * - meanDiff: double (0..1) = mean(grayDiff)/255.0
 */
std::tuple<cv::Mat, double, double> dedup::computePixelDiff(const cv::Mat &aBGR_in, const cv::Mat &bBGR_in, double threshVal) {
    cv::Mat A = ensureBGR8(aBGR_in);
    cv::Mat B = ensureBGR8(bBGR_in);
    if (A.empty() || B.empty()) return {cv::Mat(), 1.0, 1.0};

    // Resize B to A (maintain content). If you prefer letterbox/pad, change here.
    if (A.size() != B.size()) {
        // choose interpolation: INTER_AREA when shrinking, INTER_LINEAR when enlarging
        int interpolation = (B.cols > A.cols || B.rows > A.rows) ? cv::INTER_AREA : cv::INTER_LINEAR;
        cv::resize(B, B, A.size(), 0, 0, interpolation);
    }

    cv::Mat diff;
    cv::absdiff(A, B, diff); // CV_8UC3
    cv::Mat gray;
    cv::cvtColor(diff, gray, cv::COLOR_BGR2GRAY); // CV_8UC1, 0..255

    // mean difference (normalized)
    cv::Scalar m = cv::mean(gray);
    double meanDiff = (m[0] / 255.0); // 0..1

    /*
     * Difference pixel ratio.
     *
     * When threshVal <= 0, there is no need to create an additional binary mask:
     * The semantics of THRESH_BINARY(0) is th = (gray > 0) ? 255 : 0,
     * So countNonZero(th) is equal to countNonZero(gray).
     * 32MP The next mask is 31MB. During batch scanning, one mask is saved for each task, which directly reduces the memory peak value.
     * (If the peak value is too high, the allocation will fail, and the failure will be silently swallowed by the upper layer and become pix diff = 1).
     */
    double nonZero = 0.0;
    double total = (double)(gray.rows * gray.cols);
    if (threshVal <= 0.0) {
        nonZero = (double)cv::countNonZero(gray);
    } else {
        cv::Mat th;
        cv::threshold(gray, th, threshVal, 255, cv::THRESH_BINARY);
        nonZero = (double)cv::countNonZero(th);
    }
    double pixelDiffRatio = (total > 0.0) ? (nonZero / total) : 1.0;

    return {gray, pixelDiffRatio, meanDiff};
}

QImage dedup::cvMatToQImageRGBA(const cv::Mat &src) {
    if (src.empty()) return QImage();
    cv::Mat rgba;
    if (src.channels() == 1) {
        cv::cvtColor(src, rgba, cv::COLOR_GRAY2RGBA);
    } else if (src.channels() == 3) {
        cv::cvtColor(src, rgba, cv::COLOR_BGR2RGBA);
    } else if (src.channels() == 4) {
        cv::cvtColor(src, rgba, cv::COLOR_BGRA2RGBA);
    } else {
        return QImage();
    }
    return QImage((const uchar*)rgba.data, rgba.cols, rgba.rows, rgba.step, QImage::Format_RGBA8888).copy();
}

QImage dedup::cvMatToQImageRGB(const cv::Mat &src) {
    if (src.empty()) return QImage();
    cv::Mat rgb;
    if (src.channels() == 3) {
        cv::cvtColor(src, rgb, cv::COLOR_BGR2RGB);
    } else if (src.channels() == 1) {
        cv::cvtColor(src, rgb, cv::COLOR_GRAY2RGB);
    } else if (src.channels() == 4) {
        cv::cvtColor(src, rgb, cv::COLOR_BGRA2RGB);
    } else return QImage();
    return QImage((const uchar*)rgb.data, rgb.cols, rgb.rows, rgb.step, QImage::Format_RGB888).copy();
}

QImage dedup::cvMatToQImageRGB32(const cv::Mat &src)
{
    if (src.empty()) return QImage();
    if (src.depth() != CV_8U) return QImage();

    cv::Mat bgra;
    switch (src.channels()) {
    case 1:
        cv::cvtColor(src, bgra, cv::COLOR_GRAY2BGRA);
        break;
    case 3:
        cv::cvtColor(src, bgra, cv::COLOR_BGR2BGRA);   // alpha automatically set to 255
        break;
    case 4: {
        // QImage::Format_RGB32 There is no alpha, first compress it into 3 channels and then expand it back
        cv::Mat bgr;
        cv::cvtColor(src, bgr, cv::COLOR_BGRA2BGR);
        cv::cvtColor(bgr, bgra, cv::COLOR_BGR2BGRA);
        break;
    }
    default:
        return QImage();
    }
    // The memory arrangement of BGRA is 0xffRRGGBB, which is the same as Format_RGB32
    return QImage(reinterpret_cast<const uchar*>(bgra.data), bgra.cols, bgra.rows,
                  static_cast<int>(bgra.step), QImage::Format_RGB32).copy();
}

QImage dedup::cvMatToDisplayQImage(const cv::Mat &src)
{
    if (src.empty()) return QImage();

    /*
     * ============ Unify the bit depth/channel first, then talk about display ============
     *
     * Scanning/pairing only cares about pixel content: 16-bit PNG, 2-channel PNG of gray+alpha are all normal
     * Decode, calculate pHash, and run ORB, so they will appear in the pair list.
     * If the display path only accepts CV_8U and 1/3/4 channels, these formats will return empty QImage,
     * The background task exits when it sees the empty matrix, causing the pair of images to fail to appear on the screen.
     *
     * Here, everything that can be displayed is normalized to 8U, and the 2 channels (grayscale + alpha) are supplemented to BGRA;
     * The real alpha judgment is still left to the following paragraph (it only handles 4x8U),
     * Therefore, the optimization of "opaquely taking the RGB32 fast path" will not be destroyed.
     */
    cv::Mat work = src;
    if (work.depth() != CV_8U) {
        switch (work.depth()) {
        case CV_16U:
            // 65535 -> 255;This is the most common mapping of 16-bit PNG/TIFF
            work.convertTo(work, CV_8U, 1.0 / 257.0);
            break;
        case CV_16S:
            work.convertTo(work, CV_8U, 1.0 / 256.0, 128.0);
            break;
        case CV_32F:
        case CV_64F:
            // The vast majority are floating point maps of [0,1]; those outside the range are truncated by convertTo saturation
            work.convertTo(work, CV_8U, 255.0);
            break;
        default:
            return QImage();
        }
    }

    /*
     * 2 channels = grayscale + alpha (PNG common).
     * cv::cvtColor does not have a one-step conversion of GRAY+ALPHA -> BGRA. Take it apart and do:
     * The grayscale is expanded to BGR, and then the second channel is inserted back into the alpha position.
     */
    if (work.channels() == 2) {
        std::vector<cv::Mat> ch;
        cv::split(work, ch);
        cv::Mat bgr, bgra;
        cv::cvtColor(ch[0], bgr, cv::COLOR_GRAY2BGR);
        cv::cvtColor(bgr, bgra, cv::COLOR_BGR2BGRA);
        cv::insertChannel(ch[1], bgra, 3);
        work = bgra;
    }

    if (work.channels() != 1 && work.channels() != 3 && work.channels() != 4)
        return QImage();

    /*
     * True transparent pixels are only possible with 4-channel 8-bit.
     * Here, sample the alpha channel to see if the minimum value is 255:
     * - Yes -> Fully opaque, go RGB32 (UI thread zero conversion, and will not go checkerboard when drawing);
     * - No -> There is really a transparent area, keep RGBA to let the display control draw a checkerboard.
     * This step (pumping channel + minMaxLoc) is done in the background, 32MP is actually measured 29ms, and it saves
     * It's a bargain compared to 24ms x2 every time - not to mention the repeated redraws when highlight.
     */
    if (work.channels() == 4) {
        try {
            cv::Mat alpha;
            cv::extractChannel(work, alpha, 3);
            double mn = 0.0, mx = 0.0;
            cv::minMaxLoc(alpha, &mn, &mx);
            if (mn < 255.0)
                return cvMatToQImageRGBA(work);

            /*
             * Fully opaque branch: The byte order of BGRA in memory is [B][G][R][A],
             * A happens to be all 255 - this is exactly the 0xffRRGGBB arrangement required by QImage::Format_RGB32,
             * Therefore, [copy it directly once] is the legal RGB32 image, without any color conversion.
             *
             * Using cvMatToQImageRGB32 would convert twice and copy once: 78ms
             * for 32MP, versus about 39ms for one copy here. All alpha values are
             * 255, as guaranteed by the minMaxLoc check above.
             */
            QImage fast(work.cols, work.rows, QImage::Format_RGB32);
            const size_t rowBytes = static_cast<size_t>(work.cols) * 4;
            const bool tightStride = work.isContinuous()
                                     && static_cast<size_t>(fast.bytesPerLine()) == rowBytes;
            if (tightStride) {
                std::memcpy(fast.bits(), work.data, rowBytes * static_cast<size_t>(work.rows));
            } else {
                for (int y = 0; y < work.rows; ++y)
                    std::memcpy(fast.scanLine(y), work.ptr(y), rowBytes);
            }
            return fast;
        } catch (...) {
            // If the judgment fails, it will be returned to RGB32 (opaque), which does not affect the function.
        }
    }
    return cvMatToQImageRGB32(work);
}

void dedup::alignPairToCommonSize(const cv::Mat &A, const cv::Mat &B, cv::Mat &outA, cv::Mat &outB)
{
    if (A.empty() && B.empty()) { outA = A; outB = B; return; }
    if (A.empty()) { outA = cv::Mat::zeros(B.size(), B.type()); outB = B.clone(); return; }
    if (B.empty()) { outA = A.clone(); outB = cv::Mat::zeros(A.size(), A.type()); return; }

    const int targetW = std::max(A.cols, B.cols);
    const int targetH = std::max(A.rows, B.rows);

    auto prepare = [&](const cv::Mat &src, cv::Mat &dst){
        // The size is exactly equal to the public canvas: one copy is enough (copyTo will allocate dst on demand)
        if (src.cols == targetW && src.rows == targetH) {
            src.copyTo(dst);
            return;
        }

        /*
         * The scaling factor takes the smaller of the two axes (because target takes max, so s >= 1):
         * - Both sides are smaller than the other side -> Zoom in to "one side reaches the other side first", and the other side complements the side;
         * - One edge is larger and the other is smaller -> s == 1, no scaling at all, only edge enhancement.
         * Each branch must be supplemented to targetW×targetH:. If s≈1, directly copyTo is not supplemented.
         * The caller will resize stretch the image to the same size.
         */
        const double sx = (double)targetW / src.cols;
        const double sy = (double)targetH / src.rows;
        const double s  = std::min(sx, sy);

        cv::Mat canvas;
        if (std::fabs(s - 1.0) > 1e-9) {
            cv::resize(src, canvas, cv::Size(), s, s, cv::INTER_LINEAR);
        } else {
            canvas = src;
        }

        const int padW = targetW - canvas.cols;
        const int padH = targetH - canvas.rows;
        const int left = padW / 2, right = padW - left;
        const int top  = padH / 2, bottom = padH - top;
        cv::copyMakeBorder(canvas, dst, top, bottom, left, right, cv::BORDER_CONSTANT, cv::Scalar(0,0,0));
    };

    prepare(A, outA);
    prepare(B, outB);

    if (outA.size() != outB.size()) {
        /*
         * Bottom line: Theoretically you can't get here (each branch above will be supplemented into targetW×targetH).
         * In case it comes, use the supplementary edge alignment - never resize hard pull, that is the source of aspect ratio distortion.
         */
        cv::Mat tmpA, tmpB;
        prepare(outA, tmpA);
        prepare(outB, tmpB);
        outA = tmpA;
        outB = tmpB;
    }
}

QStringList dedup::supportedExtensions() {
    return QStringList{ "png","jpe","jpeg","jpg","bmp","webp","heic","heif" };
}

bool dedup::isUnderOrEqual(const QString &path, const QString &dir)
{
    if (path.isEmpty() || dir.isEmpty()) return false;

    QString p = QDir::toNativeSeparators(QDir::cleanPath(path));
    QString d = QDir::toNativeSeparators(QDir::cleanPath(dir));
    p.replace('\\', '/');
    d.replace('\\', '/');
    // Remove the slash at the end of dir (note that the drive letter root directory "E:/" will become "E:")
    while (d.endsWith(QLatin1Char('/')))
        d.chop(1);
    if (d.isEmpty()) return false;

    if (p.compare(d, Qt::CaseInsensitive) == 0) return true;
    return p.startsWith(d + QLatin1Char('/'), Qt::CaseInsensitive);
}

QString dedup::topLevelSubDirOf(const QString &rootFolder, const QString &filePath)
{
    if (rootFolder.isEmpty() || filePath.isEmpty()) return QString();

    QString rel = QDir(rootFolder).relativeFilePath(filePath);
    rel.replace('\\', '/');
    rel = QDir::cleanPath(rel);
    if (rel.isEmpty() || rel == QLatin1String(".")) return QString();
    // If it is not under rootFolder (for example, if the drive letter is changed), there is no "top-level subdirectory".
    if (rel.startsWith(QLatin1String(".."))) return QString();

    const int slash = rel.indexOf(QLatin1Char('/'));
    if (slash < 0) return QString();          // Place it directly under rootFolder
    return rel.left(slash);
}


cv::Mat dedup::ensureBGR8(const cv::Mat &src) {
    if (src.empty()) return cv::Mat();
    cv::Mat out;
    int ch = src.channels();
    int depth = src.depth();
    /*
     * If it is already 8UC3, just hand over the original matrix directly (reference counting, zero copy).
     *
     * Directly return the original matrix (reference count, zero copy): caller (computePixelDiff/
     * makeThumbnail) are all read-only and will not write to this matrix. clone A picture of 32MP takes up more than 93MB each time,
     * It will also increase the instantaneous memory peak value. When the memory is insufficient, allocation failure may be swallowed up by the upper layer, resulting in pix diff
     * Record as 1.
     */
    if (src.type() == CV_8UC3) return src;
    if (ch == 4) {
        if (depth != CV_8U) {
            cv::Mat tmp; src.convertTo(tmp, CV_8U);
            cv::cvtColor(tmp, out, cv::COLOR_BGRA2BGR);
        } else {
            cv::cvtColor(src, out, cv::COLOR_BGRA2BGR);
        }
    } else if (ch == 1) {
        if (depth != CV_8U) {
            cv::Mat tmp; src.convertTo(tmp, CV_8U);
            cv::cvtColor(tmp, out, cv::COLOR_GRAY2BGR);
        } else {
            cv::cvtColor(src, out, cv::COLOR_GRAY2BGR);
        }
    } else if (ch == 2) {
        // rare: treat as gray + alpha -> convert to gray then to BGR
        cv::Mat tmp;
        if (depth != CV_8U) src.convertTo(tmp, CV_8U); else tmp = src;
        cv::cvtColor(tmp, out, cv::COLOR_GRAY2BGR);
    } else {
        // fallback: convert depth then try split/merge first 3 channels
        cv::Mat tmp;
        if (depth != CV_8U) src.convertTo(tmp, CV_8U); else tmp = src;
        std::vector<cv::Mat> chs;
        cv::split(tmp, chs);
        if (chs.size() >= 3) {
            std::vector<cv::Mat> sel{chs[0], chs[1], chs[2]};
            cv::merge(sel, out);
        } else {
            cv::cvtColor(tmp, out, cv::COLOR_GRAY2BGR);
        }
    }
    return out;
}

/* ================================================================== */
/*  current_sha256.json ("Current directory SHA list" written by the downloader) */
/* ================================================================== */

QString dedup::shaRecordKey(const QString &absPath)
{
    QString key = QDir::fromNativeSeparators(absPath);
    key = QDir::cleanPath(key);
    while (key.startsWith(QLatin1String("./")))
        key.remove(0, 2);
    return key.toLower();
}

QHash<QString, dedup::ShaRecordEntry> dedup::loadShaRecords(const QStringList &roots)
{
    QHash<QString, ShaRecordEntry> out;
    QSet<QString> visited;

    for (const QString &root : roots) {
        QString d = QDir::cleanPath(QDir::fromNativeSeparators(root));
        if (d.isEmpty())
            continue;
        // root returns to its directory when it is a file
        const QFileInfo rfi(d);
        if (rfi.isFile())
            d = rfi.absolutePath();

        for (int level = 0; level < 4; ++level) {
            const QString json = QDir(d).filePath(QStringLiteral("current_sha256.json"));
            if (!visited.contains(json) && QFileInfo::exists(json)) {
                visited.insert(json);

                QFile f(json);
                if (f.open(QIODevice::ReadOnly)) {
                    QJsonParseError perr;
                    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &perr);
                    f.close();
                    if (perr.error == QJsonParseError::NoError) {
                        const QJsonObject top = doc.object();
                        const bool hasFilesObj = top.value(QStringLiteral("files")).isObject();
                        const QJsonObject filesObj = hasFilesObj
                            ? top.value(QStringLiteral("files")).toObject() : top;

                        /*
                         * This is a "current directory snapshot", not history: it no longer exists on disk/has been moved.
                         * The path can no longer be used as a cache hit. When reading, clear it easily and write it back (write-back fails
                         * It will not affect the result of this time, but it will be cleared again next time).
                         */
                        QJsonObject cleanFiles;
                        bool changed = false;
                        for (auto it = filesObj.constBegin(); it != filesObj.constEnd(); ++it) {
                            const QJsonValue value = it.value();
                            if (!value.isObject()) {
                                cleanFiles.insert(it.key(), value);
                                continue;
                            }
                            const QString abs = QDir::cleanPath(
                                QDir(d).filePath(QDir::fromNativeSeparators(it.key())));
                            if (!QFileInfo(abs).isFile()) {
                                changed = true;
                                continue;
                            }
                            cleanFiles.insert(it.key(), value);

                            const QJsonObject e = value.toObject();
                            ShaRecordEntry rec;
                            rec.size = e.value(QStringLiteral("size")).isDouble()
                                           ? static_cast<qint64>(e.value(QStringLiteral("size")).toDouble())
                                           : -1;
                            rec.mtimeMs = e.value(QStringLiteral("mtimeMs")).isDouble()
                                              ? static_cast<qint64>(e.value(QStringLiteral("mtimeMs")).toDouble())
                                              : -1;
                            rec.sha256 = QByteArray::fromHex(
                                e.value(QStringLiteral("sha256")).toString().toLatin1());
                            if (rec.sha256.size() != 32)
                                continue;

                            const QString key = shaRecordKey(abs);
                            if (!out.contains(key))       // The one found first is closer and given priority.
                                out.insert(key, rec);
                        }
                        if (changed && hasFilesObj) {
                            QJsonObject outTop = top;
                            outTop.insert(QStringLiteral("files"), cleanFiles);
                            QSaveFile outFile(json);
                            if (outFile.open(QIODevice::WriteOnly)) {
                                outFile.write(QJsonDocument(outTop).toJson(QJsonDocument::Indented));
                                outFile.commit();
                            }
                        }
                    }
                }
            }

            QDir up(d);
            if (!up.cdUp())
                break;
            d = up.absolutePath();
        }
    }
    return out;
}

int dedup::writeShaRecords(const QString &root, const QVector<ShaWriteItem> &items,
                           QString *outErr)
{
    if (outErr) outErr->clear();
    if (root.isEmpty())
        return 0;

    const QString dir = QDir::cleanPath(QDir::fromNativeSeparators(root));
    if (dir.isEmpty() || !QDir().mkpath(dir)) {
        if (outErr) *outErr = QStringLiteral("Unable to create directory:%1").arg(root);
        return -1;
    }
    const QString path = QDir(dir).filePath(QStringLiteral("current_sha256.json"));

    QJsonObject files;
    {
        QFile f(path);
        if (f.open(QIODevice::ReadOnly)) {
            QJsonParseError perr;
            const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &perr);
            f.close();
            if (perr.error == QJsonParseError::NoError) {
                QJsonObject obj = doc.object();
                if (obj.value(QStringLiteral("files")).isObject())
                    files = obj.value(QStringLiteral("files")).toObject();
            }
        }
    }

    int n = 0;
    for (const ShaWriteItem &item : items) {
        if (item.rec.sha256.size() != 32)
            continue;
        QString rel = QDir::fromNativeSeparators(item.relPath);
        while (rel.startsWith(QLatin1String("./")))
            rel.remove(0, 2);
        while (rel.startsWith(QLatin1Char('/')))
            rel.remove(0, 1);
        if (rel.isEmpty())
            continue;

        QJsonObject e;
        e.insert(QStringLiteral("size"), static_cast<double>(item.rec.size));
        e.insert(QStringLiteral("mtimeMs"), static_cast<double>(item.rec.mtimeMs));
        e.insert(QStringLiteral("sha256"),
                 QString::fromLatin1(item.rec.sha256.toHex()));
        files.insert(rel, e);
        ++n;
    }

    QJsonObject rootObj;
    rootObj.insert(QStringLiteral("version"), 1);
    rootObj.insert(QStringLiteral("generatedAt"),
                   QDateTime::currentDateTime().toString(Qt::ISODate));
    rootObj.insert(QStringLiteral("files"), files);

    QSaveFile out(path);
    if (!out.open(QIODevice::WriteOnly)) {
        if (outErr) *outErr = out.errorString();
        return -1;
    }
    const QByteArray data = QJsonDocument(rootObj).toJson(QJsonDocument::Indented);
    if (out.write(data) != data.size() || !out.commit()) {
        if (outErr) *outErr = out.errorString();
        return -1;
    }
    return n;
}

bool dedup::shaRecordFor(const QHash<QString, dedup::ShaRecordEntry> &table,
                         const QString &absPath, qint64 size, qint64 mtimeMs,
                         QByteArray *outSha)
{
    if (table.isEmpty() || absPath.isEmpty())
        return false;
    const auto it = table.constFind(shaRecordKey(absPath));
    if (it == table.constEnd())
        return false;
    if (it->sha256.size() != 32)
        return false;
    if (it->size >= 0 && size >= 0 && it->size != size)
        return false;
    if (it->mtimeMs >= 0 && mtimeMs >= 0 && it->mtimeMs != mtimeMs)
        return false;
    if (outSha)
        *outSha = it->sha256;
    return true;
}
