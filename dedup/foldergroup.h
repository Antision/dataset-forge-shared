#ifndef FOLDERGROUP_H
#define FOLDERGROUP_H

/*
 * Sorting weight between directory pairs (= a "folder group"). Pure functions have a single test.
 *
 * ---------------------------- Problems to be solved ----------------------------
 *
 * In half-selected internal mode, picture pairs are grouped by "directory pair" (starting from A, B respectively
 * The direct parent directory pair - the directory given by the caller will be bucketed here). The order between groups is
 * The directory path is in lexicographic order (dirKey), which is very uncomfortable in the following situation:
 *
 * A: adds a filter/special effect variant to C (not a duplicate of C, just similar)
 * High-quality original version of B: C (B and C are related)
 * C: A bunch of low-quality pictures
 *
 * A usually has hundreds of images, so there are easily thousands of similar pairs between A-C; while B-C only has a few hundred pairs.
 * Comparing the dictionary order, A-C is ranked ahead of B-C - the user has to go through thousands of items that "actually should not be deleted"
 * Filter variations can start the real B-C.
 *
 * ---------------------------- How to calculate the sorting weight ----------------------------
 *
 * Taking the "subset side" (the side to be interpreted, that is, C) as a reference, count two things:
 *
 * 1) covered = In this group, how many different pictures on the subset side **participate in similar pairs.
 * Note that the "number of pictures" is not the "logarithm": one picture in C is matched with 30 variations in A.
 * Only counts 1 - this is why "Lots of A-C pair" cannot be won by quantity.
 * 2) avgBest = The average similarity (0..1) of the pair of images that are most similar to each other.
 * Only the best pair is taken from each picture to avoid "a picture with 30 bad pairs" from dragging down the average value.
 *
 *   score = covered * avgBest
 *
 * More coverage and higher quality → This group should be ranked higher. Because pair entered into the list has passed
 * Similarity threshold, avgBest will only fluctuate between 0.2..1.0, so score is basically
 * "Effective coverage" is ranked first, and the quality of similarity is fine-tuned - and "quantity is first, followed by the highest average similarity"
 * The caliber is the same.
 *
 * ----------------------- Why not contain pix diff -----------------------
 *
 * pix diff is calculated asynchronously (a pair of large pictures takes 1 second), and the order between groups must be **stable**:
 * If it changes with the result of pix, the entire list will be regrouped and the current row will be moved when the user is halfway through processing -
 * This is unacceptable in a session of 35,000 pairs. In the sorting within the group, pix is already the second key (see
 * sortPairsFromIndex), enough to reflect the difference at the pixel level.
 *
 * There are three unique indicators between groups using only the **scanning phase: pHash distance, dHash distance, and ORB matching rate.
 */

#include <QHash>
#include <QString>
#include <QVector>

#include <algorithm>
#include <cmath>

namespace foldergroup {

/* Consistent with the similarity threshold of the deduplication window (the caller fills it in from the member variable) */
struct Thresholds {
    int    pHash = 6;
    int    dHash = 1;
    double orb   = 0.18;
};

/*
 * Raw metrics for a pair of images.
 * refFile is the stable id of "the picture on the subset side" (the subscript of m_files is in the window).
 * It doesn't matter if the same refFile appears multiple times - summarize() only keeps the best pair.
 */
struct Sample {
    int    refFile   = -1;
    int    pHashDist = 0;
    int    dHashDist = 0;
    double orb       = 0.0;
};

inline double clamp01(double v)
{
    return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v);
}

/*
 * Single pair similarity 0..1 (1 = most similar).
 *
 * The three indicators are each normalized to 0..1 and then weighted:
 * · pHash: distance 0 → 1, distance = threshold → 0. It is the first key sorted within the group and has the largest weight.
 * · dHash: is the same, the threshold is very tight (default 1), it is only used as a supplement.
 * · ORB: It is between 0..1 and used directly as similarity (a barely hit of 0.19 should be a low score).
 *
 * If pix: is not used, see the description in the file header - the order between groups cannot change with the asynchronous results.
 */
inline double similarity(int pHashDist, int dHashDist, double orb, const Thresholds &t)
{
    const int ph = std::max(1, t.pHash);
    const int dh = std::max(1, t.dHash);
    const double sPH  = clamp01(1.0 - double(std::max(0, pHashDist)) / double(ph));
    const double sDH  = clamp01(1.0 - double(std::max(0, dHashDist)) / double(dh));
    const double sORB = clamp01(orb);
    return 0.55 * sPH + 0.15 * sDH + 0.30 * sORB;
}

struct Stat {
    int    covered   = 0;      // Number of pictures participating in similar pairs on the subset side (after deduplication)
    int    pairCount = 0;      // The total number of pairs of this group (for logging/debugging only)
    double avgBest   = 0.0;    // The average value of the optimal similarity of each picture

    /* For display/log purposes: coverage × quality */
    double score() const { return double(covered) * avgBest; }

    /*
     * Sort key between groups (larger is done first), encoded as a single integer:
     *
     *     rank = covered * 1000 + round(avgBest * 10)
     *
     * Why bin avgBest to 0.1 instead of directly comparing it to score:
     * · The primary key must be "how many pictures are covered" (user caliber: quantity first);
     * · The ORB matching rate itself has a jitter of ±0.05 magnitude, which translates into a similarity of about ±0.015.
     * Without binning, the coverage of the two groups is exactly the same, except that ORB is shaken by 0.004. The order of the whole group
     * It will follow suit - the same batch of data runs out of two sequences twice, and acceptance/reproduction cannot be done.
     * 0.1 First file = As long as it is not really different, treat it as the same file and use the directory name to tell the truth.
     *
     * A single integer also allows the comparator to naturally satisfy strict weak ordering (there will be no pitfalls in floating point equality judgments).
     */
    qint64 rank() const
    {
        const int grade = int(std::lround(avgBest * 10.0));   // 0..10
        return qint64(covered) * 1000 + qint64(grade);
    }
};

/* Merge according to refFile (only the best is retained in each picture), and then find the average */
inline Stat summarize(const QVector<Sample> &samples, const Thresholds &t)
{
    Stat s;
    s.pairCount = samples.size();
    if (samples.isEmpty())
        return s;

    QHash<int, double> best;
    best.reserve(samples.size());
    for (const Sample &x : samples) {
        const double sim = similarity(x.pHashDist, x.dHashDist, x.orb, t);
        auto it = best.find(x.refFile);
        if (it == best.end())
            best.insert(x.refFile, sim);
        else if (sim > it.value())
            it.value() = sim;
    }

    s.covered = best.size();
    if (s.covered <= 0)
        return s;

    double sum = 0.0;
    for (double v : best)
        sum += v;
    s.avgBest = sum / double(s.covered);
    return s;
}

/*
 * When there is no collection direction, which side should be used as a reference?
 *
 * Take the side that covers fewer pictures: it's the one that's "interpreted by the other side".
 * Example: A has 300 filter variations, all of which are matched with 50 pictures of C - the coverage numbers on both sides are 300 / 50, respectively.
 * Use the 50 side as a reference to ask "Who does each of these 50 pictures look like the most?" It was calculated using the 300 side.
 * The mean will be diluted by multiple variations of the same batch of plots.
 *
 * The coverage numbers on both sides are the same (common in one-to-one directories of similar size): the average quality on both sides is the middle value,
 * No one takes advantage.
 */
inline Stat pickReference(const Stat &fromA, const Stat &fromB)
{
    if (fromA.covered != fromB.covered)
        return (fromA.covered < fromB.covered) ? fromA : fromB;
    if (fromA.covered <= 0)
        return fromA;

    Stat s = fromA;
    s.avgBest   = (fromA.avgBest + fromB.avgBest) / 2.0;
    s.pairCount = fromA.pairCount + fromB.pairCount;
    return s;
}

/*
 * A pair of original records within the group: which directory each of the two files belongs to + three similarity indicators.
 *
 * dirA/dirB is the directory to which the **file belongs** (the direct parent directory is passed in the window), not the A/B bit of pair——
 * The placement in the same group is chaotic (collection priority + pair-by-pair quality selection). The A of this pair is in the left directory,
 * The next pair of A may be in the right directory. Here, buckets are divided according to directory, so no matter how you turn the position, it will not affect the result.
 * Note: keepDir must be of the same granularity (= the directory itself on one side of the group), and the caller is responsible for the conversion.
 */
struct RawPair {
    QString dirA, dirB;
    int     fileA = -1, fileB = -1;
    int     pHashDist = 0;
    int     dHashDist = 0;
    double  orb = 0.0;
};

/*
 * Statistics for a directory pair.
 * keepDir: Known collection side (null = no direction). Opposite the collection side is the "subset side", which is the reference side.
 */
inline Stat summarizeDirPair(const QVector<RawPair> &pairs, const QString &keepDir,
                             const Thresholds &t)
{
    Stat empty;
    if (pairs.isEmpty())
        return empty;

    QString dir1 = pairs.first().dirA;
    QString dir2 = pairs.first().dirB;
    if (dir1 > dir2)
        std::swap(dir1, dir2);

    QVector<Sample> s1, s2;
    s1.reserve(pairs.size());
    s2.reserve(pairs.size());
    for (const RawPair &p : pairs) {
        const Sample sa{p.fileA, p.pHashDist, p.dHashDist, p.orb};
        const Sample sb{p.fileB, p.pHashDist, p.dHashDist, p.orb};
        (p.dirA == dir1 ? s1 : s2).push_back(sa);
        (p.dirB == dir1 ? s1 : s2).push_back(sb);
    }

    const Stat v1 = summarize(s1, t);
    const Stat v2 = summarize(s2, t);
    if (!keepDir.isEmpty())
        return (keepDir == dir1) ? v2 : v1;   // Reference to the other side of the collection side
    return pickReference(v1, v2);
}

} // namespace foldergroup

#endif // FOLDERGROUP_H
