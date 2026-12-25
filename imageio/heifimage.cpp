#include "heifimage.h"

#include <libheif/heif.h>
#include <libheif/heif_properties.h>

#include <QVector>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace imageio {
namespace {

bool isHeicBrand(const QByteArray &b)
{
    return b == "heic" || b == "heix" || b == "heim" || b == "heis"
           || b == "hevc" || b == "hevx" || b == "hevm" || b == "hevs";
}

bool isAvifBrand(const QByteArray &b)
{
    return b == "avif" || b == "avis";
}

bool isGenericBrand(const QByteArray &b)
{
    // Generic HEIF (still HEVC in practice unless avif was also declared).
    return b == "mif1" || b == "msf1";
}

struct ContextGuard {
    heif_context *ctx = nullptr;
    ~ContextGuard() { if (ctx) heif_context_free(ctx); }
};

struct HandleGuard {
    heif_image_handle *h = nullptr;
    ~HandleGuard() { if (h) heif_image_handle_release(h); }
};

struct ImageGuard {
    heif_image *img = nullptr;
    ~ImageGuard() { if (img) heif_image_release(img); }
};

QImage toQImage(heif_image *img)
{
    const bool alpha = (heif_image_get_chroma_format(img) == heif_chroma_interleaved_RGBA);
    const QImage::Format fmt = alpha ? QImage::Format_RGBA8888 : QImage::Format_RGB888;
    const int bytesPerPixel = alpha ? 4 : 3;
    const int w = heif_image_get_width(img, heif_channel_interleaved);
    const int h = heif_image_get_height(img, heif_channel_interleaved);
    if (w <= 0 || h <= 0) return QImage();

    size_t stride = 0;
    const uchar *plane = heif_image_get_plane_readonly2(img, heif_channel_interleaved, &stride);
    if (!plane || stride == 0) return QImage();

    if (stride == static_cast<size_t>(w) * bytesPerPixel)
        return QImage(plane, w, h, static_cast<qsizetype>(stride), fmt).copy();

    QImage out(w, h, fmt);
    if (out.isNull()) return QImage();
    for (int y = 0; y < h; ++y)
        std::memcpy(out.scanLine(y), plane + static_cast<size_t>(y) * stride,
                    static_cast<size_t>(w) * bytesPerPixel);
    return out;
}

QImage decodeHandle(heif_image_handle *handle)
{
    const bool alpha = heif_image_handle_has_alpha_channel(handle);
    ImageGuard img;

    // convert_hdr_to_8bit enables tone mapping for 10-bit PQ/HLG phone photos
    // instead of hard clipping their highlights.
    heif_decoding_options *opts = heif_decoding_options_alloc();
    if (opts)
        opts->convert_hdr_to_8bit = 1;
    const heif_error err = heif_decode_image(
        handle, &img.img,
        heif_colorspace_RGB,
        alpha ? heif_chroma_interleaved_RGBA : heif_chroma_interleaved_RGB,
        opts);
    if (opts)
        heif_decoding_options_free(opts);
    if (err.code != heif_error_Ok || !img.img) return QImage();

    // Interleaved RGB(A) output is 8 bit per channel; bail out on any other
    // layout instead of misreading 16-bit samples as bytes.
    if (heif_image_get_bits_per_pixel_range(img.img, heif_channel_interleaved) != 8)
        return QImage();
    return toQImage(img.img);
}

/* True when the primary image carries irot/imir/clap properties. */
bool hasTransformations(const heif_context *ctx, heif_item_id id)
{
    return heif_item_get_transformation_properties(ctx, id, nullptr, 0) > 0;
}

heif_item_id bestCoveringThumbnail(heif_image_handle *primary, int primaryW, int primaryH,
                                   const QSize &need)
{
    const int n = heif_image_handle_get_number_of_thumbnails(primary);
    if (n <= 0) return 0;

    QVector<heif_item_id> ids(n);
    const int got = heif_image_handle_get_list_of_thumbnail_IDs(primary, ids.data(), n);
    heif_item_id bestId = 0;
    qint64 bestArea = 0;
    for (int i = 0; i < got; ++i) {
        HandleGuard th;
        if (heif_image_handle_get_thumbnail(primary, ids.at(i), &th.h).code != heif_error_Ok)
            continue;
        const int tw = heif_image_handle_get_width(th.h);
        const int thh = heif_image_handle_get_height(th.h);
        if (tw <= 0 || thh <= 0) continue;
        // A "thumbnail" that is not smaller than the primary is pointless.
        if (tw >= primaryW && thh >= primaryH) continue;
        // Only accept a thumbnail that fully covers the request: decoding a
        // smaller thumbnail would hand a blurry upscaled image to the caller.
        if (tw < need.width() || thh < need.height()) continue;
        // ImageDisplayWidget treats >= half the source pixels as "already full
        // resolution" and skips ensureFullResolution(); keep thumbnails below
        // that threshold so a thumbnail is never mistaken for the full image.
        if (qint64(tw) * thh * 2 >= qint64(primaryW) * primaryH) continue;
        const qint64 area = qint64(tw) * thh;
        if (bestId == 0 || area < bestArea) {
            bestId = ids.at(i);
            bestArea = area;
        }
    }
    return bestId;
}

} // namespace

QByteArray containerFormat(const QByteArray &head)
{
    if (head.size() < 12 || head.mid(4, 4) != "ftyp") return QByteArray();

    // ftyp: [size:4]["ftyp":4][major:4][minor version:4][compatible brands ...]
    // Restrict the compatible-brand scan to the ftyp box so trailing boxes
    // cannot be misread as brands.
    const uchar *p = reinterpret_cast<const uchar *>(head.constData());
    const quint32 declared = (quint32(p[0]) << 24) | (quint32(p[1]) << 16)
                             | (quint32(p[2]) << 8) | quint32(p[3]);
    const int boxEnd = (declared >= 16 && declared <= quint32(head.size()))
                       ? int(declared) : head.size();

    bool heic = false;
    bool avif = false;
    bool generic = false;
    const QByteArray major = head.mid(8, 4);
    if (isHeicBrand(major)) heic = true;
    else if (isAvifBrand(major)) avif = true;
    else if (isGenericBrand(major)) generic = true;

    for (int off = 16; off + 4 <= boxEnd; off += 4) {
        const QByteArray b = head.mid(off, 4);
        if (isHeicBrand(b)) heic = true;
        else if (isAvifBrand(b)) avif = true;
        else if (isGenericBrand(b)) generic = true;
    }

    if (heic) return QByteArrayLiteral("heic");
    if (avif) return QByteArrayLiteral("avif");
    if (generic) return QByteArrayLiteral("heic"); // try HEVC; fails safely otherwise
    return QByteArray();
}

bool isHeifHeader(const QByteArray &head)
{
    return containerFormat(head) == QByteArrayLiteral("heic");
}

QSize heifImageSize(const QByteArray &data)
{
    if (data.isEmpty()) return QSize();
    ContextGuard ctx;
    ctx.ctx = heif_context_alloc();
    if (!ctx.ctx) return QSize();
    if (heif_context_read_from_memory_without_copy(
            ctx.ctx, reinterpret_cast<const void *>(data.constData()),
            data.size(), nullptr).code != heif_error_Ok)
        return QSize();
    HandleGuard handle;
    if (heif_context_get_primary_image_handle(ctx.ctx, &handle.h).code != heif_error_Ok)
        return QSize();
    return QSize(heif_image_handle_get_width(handle.h),
                 heif_image_handle_get_height(handle.h));
}

QImage decodeHeif(const QByteArray &data, const QSize &preferredSize)
{
    if (data.isEmpty()) return QImage();
    ContextGuard ctx;
    ctx.ctx = heif_context_alloc();
    if (!ctx.ctx) return QImage();
    if (heif_context_read_from_memory_without_copy(
            ctx.ctx, reinterpret_cast<const void *>(data.constData()),
            data.size(), nullptr).code != heif_error_Ok)
        return QImage();

    HandleGuard primary;
    if (heif_context_get_primary_image_handle(ctx.ctx, &primary.h).code != heif_error_Ok)
        return QImage();

    const int primaryW = heif_image_handle_get_width(primary.h);
    const int primaryH = heif_image_handle_get_height(primary.h);
    const bool wantScaled = preferredSize.width() > 0 && preferredSize.height() > 0;
    QImage img;

    /*
     * Embedded thumbnails are much faster than decoding a 12MP HEVC image.
     * Use one only if it covers the request; skip it when the primary image
     * has irot/imir/clap so orientation cannot diverge between the two.
     */
    if (wantScaled && !hasTransformations(ctx.ctx, heif_image_handle_get_item_id(primary.h))) {
        const heif_item_id thumbId = bestCoveringThumbnail(primary.h, primaryW, primaryH, preferredSize);
        if (thumbId != 0) {
            HandleGuard th;
            if (heif_image_handle_get_thumbnail(primary.h, thumbId, &th.h).code == heif_error_Ok)
                img = decodeHandle(th.h);
        }
    }

    if (img.isNull())
        img = decodeHandle(primary.h);
    if (img.isNull()) return QImage();

    /*
     * libheif cannot do DCT-style scaled decoding; shrink after decoding.
     * Scale by the long side of the request instead of its exact box: when
     * the primary carries irot/imir, the decoded image is transposed relative
     * to the signalled size callers used to compute preferredSize, and a
     * non-square box would shrink it too far.
     *
     * Only shrink when the result is below half the decoded image's pixels
     * (side < 2/3 * long side). ImageDisplayWidget (and QImageReader users)
     * treat >= half the source pixels as full resolution and never request
     * the full image again; shrinking slightly would therefore leave a
     * downscaled image permanently displayed as if it were the original.
     * Keeping the decoded pixels in that range guarantees:
     *   shrunk     -> pixels < half -> callers know it is a preview and
     *                 fetch the full-resolution image before zooming past 1:1;
     *   not shrunk -> pixels ARE the decoded image (primary or large thumb).
     */
    if (wantScaled) {
        const int side = qMax(preferredSize.width(), preferredSize.height());
        const int longSide = qMax(img.width(), img.height());
        if (side < longSide && qint64(side) * 3 < qint64(longSide) * 2)
            img = img.scaled(QSize(side, side), Qt::KeepAspectRatio, Qt::SmoothTransformation);
    }
    return img;
}

int estimateHeifQuality(const QByteArray &data)
{
    const QSize size = heifImageSize(data);
    if (!size.isValid() || size.width() <= 0 || size.height() <= 0) return -1;
    const double bpp = double(data.size()) * 8.0 / (double(size.width()) * size.height());
    // Typical HEIC photos land at ~0.8-1.5 bpp -> ~88-95, comparable to JPEG's DQT scale.
    const int q = static_cast<int>(std::lround(88.0 + 12.0 * std::log2(qMax(0.05, bpp) / 0.8)));
    return qBound(50, q, 98);
}

} // namespace imageio
