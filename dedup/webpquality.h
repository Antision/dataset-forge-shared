#ifndef WEBPQUALITY_H
#define WEBPQUALITY_H

#include <cstddef>

/*
 * Lossy quality estimation of WebP (read quantization index from bitstream, do not decode pixels).
 *
 * Why put a separate module:
 * deduputils.cpp has a bunch of dependencies Qt / OpenCV / libjpeg, and this analysis only uses
 * Standard library. After being independent, you can use a console probe with dozens of lines to directly compile and get the real
 * File regression, no need to link the entire program.
 *
 * The return value is consistent with the convention of dedup::estimateImageQuality:
 * 1..100 lossy estimated mass of WebP (as much as possible the same dimension as the mass score of IJG of JPEG)
 * 101 Lossless WebP (VP8L)
 * -1 cannot be estimated (not WebP / truncated / corrupted / subsequent frames of animation)
 *
 * data/size must be a complete file (to traverse as RIFF chunk, VP8 may be in ICCP/EXIF/ALPH
 * after). Read only, no data is modified.
 */
namespace webpquality {

/* Must be consistent with dedup::kLosslessQuality (that side is the constant on the Qt side). */
constexpr int kLosslessQuality = 101;

int estimate(const unsigned char *data, size_t size);

} // namespace webpquality

#endif // WEBPQUALITY_H
