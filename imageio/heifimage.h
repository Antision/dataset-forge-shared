#ifndef IMAGEIO_HEIFIMAGE_H
#define IMAGEIO_HEIFIMAGE_H

#include <QByteArray>
#include <QImage>
#include <QSize>

/*
 * HEIC/HEIF decoding based on libheif (libde265 for HEVC).
 *
 * The decoder is self-contained: no Windows HEIF Image Extension, WIC codec or
 * other system component is required. Files with a misleading extension (for
 * example HEIC bytes saved as .jpg) are recognized from the ISO-BMFF header.
 */
namespace imageio {

/*
 * Classify an ISO-BMFF ftyp header. Returns "heic", "avif" or an empty array.
 * The compatible brands are checked before falling back to the generic
 * mif1/msf1 brand, so an AVIF file with major brand mif1 is not misread as HEIC.
 */
QByteArray containerFormat(const QByteArray &head);

/* True when the header is a HEIC/HEIF (HEVC) container. */
bool isHeifHeader(const QByteArray &head);

/*
 * Decode HEIC/HEIF bytes. Geometric transformations (rotation, mirroring,
 * cropping) and grid/tile compositions are applied by libheif itself.
 *
 * preferredSize: when valid, an embedded thumbnail that fully covers the
 * request (and is below half the primary's pixel count) is decoded instead of
 * the primary image. Otherwise the primary image is decoded. libheif cannot do
 * DCT-style scaled decoding, so the pixels are always decoded at full size:
 *   - requests smaller than 2/3 of the decoded image's long side are scaled
 *     down here (the result stays below half the source pixels, so callers
 *     treating >= half as "full resolution" will still fetch the original);
 *   - larger requests return the decoded pixels unchanged (a real full-size
 *     image or a large thumbnail, never a slightly-shrunk fake "full" image).
 * Returns a null QImage on failure.
 */
QImage decodeHeif(const QByteArray &data, const QSize &preferredSize = QSize());

/* Read the signalled primary image size without decoding pixels. */
QSize heifImageSize(const QByteArray &data);

/*
 * Rough quality estimate on the same 1..100 scale as JPEG DQT estimates.
 * HEVC does not expose a DQT table, so this uses bits-per-pixel heuristic
 * (101 is reserved for lossless formats such as PNG). -1 on failure.
 */
int estimateHeifQuality(const QByteArray &data);

} // namespace imageio

#endif // IMAGEIO_HEIFIMAGE_H
