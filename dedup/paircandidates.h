#ifndef PAIRCANDIDATES_H
#define PAIRCANDIDATES_H

/**
 * @file paircandidates.h
 * @brief Which A/B pairs are worth a geometric check (cross-set duplicates).
 *
 * The merge window (tqe) has to find the same pairs the deduplication window
 * (gallery_info) shows, because "merge two training sets" is the same question
 * asked across two folders instead of inside one. It used to answer it with the
 * hashes alone - "pHash 12 / dHash 4 or it is not a candidate" - and that gate is
 * wrong for exactly the pairs that matter: a re-encoded, cropped or slightly
 * rotated copy of the same picture has a poor pHash and a bad dHash, so it never
 * became a candidate and the ORB check never ran on it.
 *
 * Here the candidate set is the *union* of two cheap sources:
 *   1. pHash / dHash within a radius (the pairs hashes can decide themselves), and
 *   2. shared ORB descriptors (an inverted index: 8-byte prefix plus four 32-bit
 *      bands, the same keys the deduplication window uses).
 *
 * Nothing here decides anything: a candidate still has to pass verifyOrbPair() -
 * or the strict hash rule when there are too few keypoints to check - in the
 * caller. Votes only say "worth the 5 ms".
 */

#include "dedupworker.h"

#include <QVector>

namespace dedup {

struct CandidateOptions {
    /// Descriptors sampled per image for the exact-prefix table.
    int sampleDescriptorsPerImage = 200;
    /// Descriptors sampled per image for the four band tables (more = more recall).
    int bandSampleDescriptors = 800;
    /// A descriptor key shared by more images than this is noise (flat sky, a
    /// solid background) and is not followed: its group is skipped.
    int maxGroupSize = 64;
    /// Candidate partners kept per A image, best first (by votes, then hash).
    int maxPartnersPerImage = 16;
};

/// One candidate pair with the cheap metrics already computed.
struct CandidatePair {
    int a = -1;
    int b = -1;
    int pHashDistance = 0;
    int dHashDistance = 0;
    /// How many sampled descriptor keys this pair shares (0 = hashes only).
    int votes = 0;
};

/**
 * @brief Every A×B pair that is either hash-close or shares descriptors.
 *
 * Ordered best first: more shared descriptors first, then the smaller hash
 * score. `maxPartnersPerImage` applies to the descriptor votes (a pair that is
 * hash-close is always kept - there are few of them by construction).
 */
/**
 * @brief A few 32-bit keys standing for a descriptor set, sorted and unique.
 *
 * Two images that share a key are worth a geometric check even when every hash
 * disagrees (a crop or a re-encode moves the hashes, not the local gradients).
 * Cheap enough to carry around: 16 descriptors x 4 bands = 64 keys per image.
 * Used by foldercompare, whose Items deliberately hold no cv::Mat.
 */
QVector<quint32> orbFingerprintKeys(const cv::Mat& descriptors,int maxKeys=64);

QVector<CandidatePair> candidatePairs(const QVector<FileEntry>& a,
                                      const QVector<FileEntry>& b,
                                      int pHashRadius,int dHashRadius,
                                      const CandidateOptions& options=CandidateOptions());

} // namespace dedup

#endif // PAIRCANDIDATES_H
