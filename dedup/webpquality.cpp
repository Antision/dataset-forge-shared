#include "webpquality.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace {

using uchar = unsigned char;

constexpr int kLosslessQuality = webpquality::kLosslessQuality;
constexpr int kNotFound = -2;   // Internal use: image data not found (top-level mapped to -1)

uint32_t readLE32(const uchar *p)
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

/*
 * RFC 6386 §7.3 of the bool decoder.
 *
 * The VP8 frame header (content index) is written in the arithmetic-encoded bit stream, which is not byte aligned;
 * Reading q[9] directly will get the high byte of "height", which cannot reflect the quality.
 *
 * Implement a reference decoder strictly compliant with RFC:
 *   init: value = (buf[0] << 8) | buf[1]; range = 255; bit_count = 0
 *   read_bool: split = 1 + ((range - 1) * prob >> 8)
 *              value >= split << 8 ? 1 : 0
 * Then while (range < 128) is shifted left and padded every 8 bits by one byte.
 *
 * When out of bounds, set ok to false and continue to return 0, allowing the caller to complete the syntax and determine failure uniformly.
 * Avoid returning directly on half a field, which will cause further reading later.
 */
class BoolDecoder
{
public:
    BoolDecoder(const uchar *data, int size)
        : m_data(data), m_size(size), m_pos(2),
          m_value(0), m_range(255), m_bitCount(0), m_ok(size >= 2)
    {
        if (m_ok)
            m_value = (static_cast<uint32_t>(data[0]) << 8) | data[1];
    }

    bool ok() const { return m_ok; }

    int readBool(int probability)
    {
        if (!m_ok) return 0;

        const uint32_t split = 1 + (((m_range - 1) * static_cast<uint32_t>(probability)) >> 8);
        const uint32_t bigSplit = split << 8;

        int bit = 0;
        if (m_value >= bigSplit) {
            bit = 1;
            m_range -= split;
            m_value -= bigSplit;
        } else {
            m_range = split;
        }

        while (m_range < 128) {
            m_value <<= 1;
            m_range <<= 1;
            if (++m_bitCount == 8) {
                m_bitCount = 0;
                if (m_pos < m_size)
                    m_value |= m_data[m_pos];
                else
                    m_ok = false;   // Truncation: 0 is added at the end, but the entire analysis fails.
                ++m_pos;
            }
        }
        return bit;
    }

    uint32_t readLiteral(int bits)
    {
        uint32_t v = 0;
        for (int i = 0; i < bits; ++i)
            v = (v << 1) | static_cast<uint32_t>(readBool(128));
        return v;
    }

    /* Signed literals: magnitude first (high bit first), then 1-bit sign (0 positive / 1 negative). */
    int readSigned(int magnitudeBits)
    {
        const int magnitude = static_cast<int>(readLiteral(magnitudeBits));
        const int negative = readBool(128);
        return negative ? -magnitude : magnitude;
    }

private:
    const uchar *m_data;
    int m_size;
    int m_pos;
    uint32_t m_value;
    uint32_t m_range;
    int m_bitCount;
    bool m_ok;
};

struct Vp8QuantInfo
{
    int yacQi = 0;                  // VP8 Reference in frame header Y-AC Quantization index (0..127)
    bool hasSegmentData = false;    // Whether it really has the segment quantification feature?
    bool absoluteSegments = false;  // true=absolute value, false=increment relative to yacQi
    bool hasValue[4] = { false, false, false, false };
    int segmentQi[4] = { 0, 0, 0, 0 };
};

/*
 * Parse the compressed frame header of keyframe and read yac_qi in §9.6.
 *
 * Field order (RFC 6386 §9.2 ~ §9.6):
 * color_space L(1), clamp_type L(1) [keyframe only]
 *   segmentation_enabled L(1)
 * If turned on: update_mb_segmentation_map L(1), update_segment_feature_data L(1)
 * If the features are updated: segment_feature_mode L(1), 4 × [flag L(1) + magnitude L(7) + sign L(1)],
 * 4 × [flag L(1) + magnitude L(6) + sign L(1)] (the last 4 are loop filter)
 * If updated map: 3 × [flag L(1) + prob L(8)]
 *   filter_type L(1), loop_filter_level L(6), sharpness_level L(3)
 *   loop_filter_adj_enable L(1)
 * If turned on: mode_ref_lf_delta_update L(1)
 * If updated: 4 × [flag L(1) + magnitude L(6) + sign L(1)]
 *               4 × [flag L(1) + magnitude L(6) + sign L(1)]
 *   nbr_dct_partitions L(2)
 *   yac_qi L(7)
 *
 * The value of segment_feature_mode is subject to RFC 6386 §19.2 / erratum 7519:
 * 0 = delta (relative to yac_qi), 1 = absolute.
 * The text of §9.3 has these two values ​​reversed, but erratum clearly points out that §19.2 is correct.
 * Actual measurement has also verified this: a picture of quality≈90 reads mode=1, segment value {12,11,9,7},
 * The absolute value interpretation is consistent with the encoding setting; the incremental interpretation will become 24/23/21/19, which is obviously too low.
 */
bool parseVp8QuantInfo(const uchar *p, int n, Vp8QuantInfo &info)
{
    if (n < 10) return false;
    if (p[0] & 0x01) return false;                                  // interframe
    if (!(p[3] == 0x9d && p[4] == 0x01 && p[5] == 0x2a)) return false; // keyframe start code

    BoolDecoder br(p + 10, n - 10);

    br.readLiteral(1);   // color_space
    br.readLiteral(1);   // clamp_type

    const bool segmentationEnabled = br.readLiteral(1) != 0;
    if (segmentationEnabled) {
        const bool updateMap = br.readLiteral(1) != 0;
        const bool updateFeatureData = br.readLiteral(1) != 0;

        if (updateFeatureData) {
            info.hasSegmentData = true;
            info.absoluteSegments = br.readLiteral(1) != 0;

            for (int i = 0; i < 4; ++i) {
                if (br.readLiteral(1)) {
                    info.segmentQi[i] = br.readSigned(7);
                    info.hasValue[i] = true;
                }
            }
            // The 4 segment features of loop filtering: have nothing to do with quality, but must be read, otherwise all the following will be misaligned
            for (int i = 0; i < 4; ++i) {
                if (br.readLiteral(1))
                    br.readSigned(6);
            }
        }

        if (updateMap) {
            for (int i = 0; i < 3; ++i) {
                if (br.readLiteral(1))
                    br.readLiteral(8);
            }
        }
    }

    br.readLiteral(1);   // filter_type
    br.readLiteral(6);   // loop_filter_level
    br.readLiteral(3);   // sharpness_level

    if (br.readLiteral(1)) {          // loop_filter_adj_enable
        if (br.readLiteral(1)) {      // mode_ref_lf_delta_update
            for (int i = 0; i < 4; ++i)
                if (br.readLiteral(1)) br.readSigned(6);
            for (int i = 0; i < 4; ++i)
                if (br.readLiteral(1)) br.readSigned(6);
        }
    }

    br.readLiteral(2);   // nbr_dct_partitions
    info.yacQi = static_cast<int>(br.readLiteral(7));

    return br.ok();
}

/* The quantization index of the 4 segments is averaged. When there is no segment data, it is yac_qi itself. */
double effectiveQuantIndex(const Vp8QuantInfo &info)
{
    if (!info.hasSegmentData)
        return static_cast<double>(info.yacQi);

    double sum = 0.0;
    for (int i = 0; i < 4; ++i) {
        int q = info.yacQi;
        if (info.hasValue[i]) {
            q = info.absoluteSegments ? info.segmentQi[i]
                                      : info.yacQi + info.segmentQi[i];
        }
        sum += std::clamp(q, 0, 127);
    }
    return sum / 4.0;
}

/*
 * Quantitative index -> quality score.
 *
 * Calibration method (not patting the head): Use libwebp default parameters (segments=4, sns-strength=50)
 * Encode the same 1412x1256 picture separately with quality=5..95, and then use the same parser of this file
 * Read "segment average yac_qi" from the code stream and get:
 *
 *   quality :  95   90   85   80   75   70   60   50   40   30   20   10    5
 *   q(avg)  : 4.5  9.8 16.0 22.2 29.8 32.5 37.8 44.0 50.2 58.2 68.2 81.8 92.0
 *
 * Here, the table is used in reverse: given a q, linear interpolation produces quality.
 *
 * Why not use the quality->q formula of libwebp to directly reverse the solution: There are also
 * sns_strength and alpha of each segment (content related, not in the code stream), fixed assumption
 * A alpha will be systematically low (measured q=44 will be counted as 29). Use the encoder's own calibration curve,
 * At least it is aligned with "webp, which most people press with default parameters"; the typical error is about ±5 points.
 */
int qualityFromQuantIndex(double q)
{
    static const double kQ[] = {
        0.0, 4.5, 9.8, 16.0, 22.2, 29.8, 32.5, 37.8,
        44.0, 50.2, 58.2, 68.2, 81.8, 92.0, 127.0
    };
    static const double kQuality[] = {
        100.0, 95.0, 90.0, 85.0, 80.0, 75.0, 70.0, 60.0,
        50.0, 40.0, 30.0, 20.0, 10.0, 5.0, 1.0
    };
    constexpr int kCount = static_cast<int>(sizeof(kQ) / sizeof(kQ[0]));

    if (q <= kQ[0]) return 100;
    if (q >= kQ[kCount - 1]) return 1;

    for (int i = 1; i < kCount; ++i) {
        if (q <= kQ[i]) {
            const double t = (q - kQ[i - 1]) / (kQ[i] - kQ[i - 1]);
            const double v = kQuality[i - 1] + t * (kQuality[i] - kQuality[i - 1]);
            return std::clamp(static_cast<int>(std::lround(v)), 1, 100);
        }
    }
    return 1;
}

/*
 * Traverse one layer of RIFF chunk, find VP8 / VP8L and return.
 * depth is only used for ANMF (animation frame): The first 16 bytes of payload of ANMF are the frame header, and the following is
 * The real VP8/VP8L sub-chunk, just one level of recursion.
 */

int scanChunks(const uchar *p, int n, int depth)
{
    int offset = 0;
    while (offset + 8 <= n) {
        const uchar *fourcc = p + offset;
        const uint32_t chunkSize = readLE32(p + offset + 4);
        const int payload = offset + 8;
        const int avail = n - payload;
        if (avail < 0) break;

        if (std::memcmp(fourcc, "VP8L", 4) == 0)
            return kLosslessQuality;

        if (std::memcmp(fourcc, "VP8 ", 4) == 0) {
            const int bytes = static_cast<int>(
                std::min<uint32_t>(chunkSize, static_cast<uint32_t>(avail)));
            Vp8QuantInfo info;
            if (!parseVp8QuantInfo(p + payload, bytes, info))
                return -1;
            return qualityFromQuantIndex(effectiveQuantIndex(info));
        }

        if (depth == 0 && std::memcmp(fourcc, "ANMF", 4) == 0
            && chunkSize > 16 && avail > 16) {
            const uint32_t subSize = chunkSize - 16;
            const int subAvail = avail - 16;
            const int bytes = static_cast<int>(
                std::min<uint32_t>(subSize, static_cast<uint32_t>(subAvail)));
            const int r = scanChunks(p + payload + 16, bytes, depth + 1);
            if (r != kNotFound)
                return r;   // The result is determined in the first frame (the first frame of static image/animation is keyframe)
        }

        // chunk is aligned by even bytes; advance uses 64-bit calculations to avoid malicious chunkSize overflows
        const uint64_t advance = static_cast<uint64_t>(chunkSize) + (chunkSize & 1u);
        if (advance == 0 || advance > static_cast<uint64_t>(avail))
            break;
        offset = payload + static_cast<int>(advance);
    }
    return kNotFound;
}

} // namespace

int webpquality::estimate(const unsigned char *data, size_t size)
{
    if (!data || size < 12)
        return -1;
    if (std::memcmp(data, "RIFF", 4) != 0)
        return -1;
    if (std::memcmp(data + 8, "WEBP", 4) != 0)
        return -1;

    const size_t bodySize = size - 12;
    const int n = static_cast<int>(std::min<size_t>(bodySize, static_cast<size_t>(INT_MAX)));

    const int r = scanChunks(data + 12, n, 0);
    return (r == kNotFound) ? -1 : r;
}
