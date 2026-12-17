#include "foldercompare.h"

#include <QDir>
#include <QFileInfo>

#include <algorithm>
#include <bit>
#include <cmath>

namespace foldercompare {
namespace {

int hamming64(quint64 x, quint64 y)
{
    return int(std::popcount(x ^ y));
}

} // namespace

/*
 * Score the similarity between two images.
 * >=3: Binary identical (highest priority, one A only matches one B)
 * 2..3 : ORB hit
 * 1..2 : pHash/dHash hit
 * 0: Not similar
 *
 * The reason why "continuous similarity of 0..1" is not used is because greedy matching gives priority to strong evidence:
 * A piece of A has been allocated by identical, and it should not be snatched away by ORB.
 */
double imageSimilarity(const QVector<ImageItem> &images, int ia, int ib,
                       const Options &opt, bool *outIdentical)
{
    const ImageItem &x = images[ia];
    const ImageItem &y = images[ib];

    if (outIdentical) *outIdentical = false;

    if (!x.sha.isEmpty() && x.sha == y.sha) {
        if (outIdentical) *outIdentical = true;
        return 3.0;
    }

    const int pd = hamming64(x.pHash, y.pHash);
    const int dd = hamming64(x.dHash, y.dHash);
    const bool pHit = pd <= opt.pHashThreshold;
    const bool dHit = dd <= opt.dHashThreshold;

    /*
     * Cheap pre-screened: Is this pair worth it? ORB.
     *
     * The old rule is "the hash must be at least close" (within 2 times the threshold), which is not pre-screening but the criterion: cropping/recoding
     * The hash difference of the same image can be as different as 20+, so ORB will not run even once, and the directory level judgment will treat them as
     * Two unrelated pictures. Now the first piece of evidence for pre-screening is **shared ORB fingerprint**: as long as there is one paragraph between the two descriptors
     * If the 32 bits are the same, they will cast one vote (it has nothing to do with geometry or changing the resolution). If they share the same, they will be considered candidates; the hash is only close to
     * is an extra point; hash pre-screening is returned only when fingerprint is not provided.
     */
    bool orbWorthTrying = pHit || dHit
                          || (pd <= opt.pHashThreshold * 2
                              && dd <= opt.dHashThreshold * 2);
    if (!orbWorthTrying && !x.orbFingerprints.isEmpty() && !y.orbFingerprints.isEmpty()) {
        const QVector<quint32>& left = x.orbFingerprints;
        const QVector<quint32>& right = y.orbFingerprints;
        size_t a = 0, b = 0;
        while (a < size_t(left.size()) && b < size_t(right.size())) {
            if (left[int(a)] == right[int(b)]) {
                orbWorthTrying = true;
                break;
            }
            if (left[int(a)] < right[int(b)])
                ++a;
            else
                ++b;
        }
    }
    if (opt.orbMatch && orbWorthTrying) {
        const OrbMatch om = opt.orbMatch(ia, ib);
        if (om.inliers >= opt.orbMinInliers && om.inlierRatio >= opt.orbMinRatio)
            return 2.0 + std::min(1.0, std::max(0.0, om.inlierRatio));
    }

    if (!pHit && !dHit)
        return 0.0;

    const double score = std::max(1.0 - double(pd) / 64.0, 1.0 - double(dd) / 64.0);
    return 1.0 + std::min(1.0, std::max(0.0, score));
}

namespace {

/*
 * Greedy one-to-one matching: For each picture in from, find the most similar picture in to that is not occupied.
 * The order is fixed (the given order of from) to ensure that the results are reproducible.
 */
MatchStats matchDirs(const DirEntry &to, const DirEntry &from,
                     const QVector<ImageItem> &images, const Options &opt)
{
    MatchStats s;
    s.nA = to.count();
    s.nB = from.count();
    if (to.images.isEmpty() || from.images.isEmpty())
        return s;

    QVector<bool> used(to.images.size(), false);

    double qa = 0, qb = 0, sa = 0, sb = 0, pa = 0, pb = 0;
    double wa = 0, wb = 0, ha = 0, hb = 0;

    for (int bi : from.images) {
        int bestSlot = -1;
        double bestScore = 0.0;
        bool bestIdentical = false;

        for (int slot = 0; slot < to.images.size(); ++slot) {
            if (used[slot]) continue;
            bool identical = false;
            const double score = imageSimilarity(images, to.images[slot], bi, opt, &identical);
            if (score > bestScore) {
                bestScore = score;
                bestSlot = slot;
                bestIdentical = identical;
            }
        }

        if (bestSlot < 0)
            continue;

        used[bestSlot] = true;
        ++s.matched;
        if (bestIdentical) ++s.identical;

        const ImageItem &A = images[to.images[bestSlot]];
        const ImageItem &B = images[bi];
        qa += A.quality;   qb += B.quality;
        sa += A.filesize;  sb += B.filesize;
        pa += double(A.pixels()); pb += double(B.pixels());
        wa += A.width;  wb += B.width;
        ha += A.height; hb += B.height;
    }

    if (s.matched > 0) {
        const double n = double(s.matched);
        s.avgQualityA = qa / n;
        s.avgQualityB = qb / n;
        s.avgSizeA = sa / n / (1024.0 * 1024.0);
        s.avgSizeB = sb / n / (1024.0 * 1024.0);
        s.avgPixelsA = pa / n;
        s.avgPixelsB = pb / n;
        s.avgWidthA = wa / n;  s.avgWidthB = wb / n;
        s.avgHeightA = ha / n; s.avgHeightB = hb / n;
    }
    return s;
}

/* "Whether the small directory (subset) is included in the large directory" */
bool contained(const MatchStats &s, const Options &opt, QString *why)
{
    const int nSmall = s.nB;
    const int nBig   = s.nA;
    if (nSmall <= 0 || nBig <= 0)
        return false;

    if (nSmall <= opt.smallDirMax) {
        // Less than 4 cards: at most 1 card is allowed to be dissimilar; if there is only 1 card, all must be successful
        const int unmatched = nSmall - s.matched;
        const bool ok = (nSmall == 1) ? (unmatched == 0 && nBig - nSmall > 1)
                                      : (unmatched <= 1 && nBig - nSmall > 1);
        if (why && ok) {
            *why = QStringLiteral("Small directory %1 sheets / Large directory %2 sheets, hit %3 sheets")
                       .arg(nSmall).arg(nBig).arg(s.matched);
        }
        return ok;
    }

    if (nBig < nSmall)
        return false;

    const int need = int(std::ceil(double(nSmall) * opt.containRatio - 1e-9));
    const bool ok = s.matched >= need;
    if (why && ok) {
        *why = QStringLiteral("Similarity rate %1% (%2/%3, %4 pieces required)")
                   .arg(QString::number(100.0 * s.ratio(), 'f', 1))
                   .arg(s.matched).arg(nSmall).arg(need);
    }
    return ok;
}

bool qualityOk(const MatchStats &s, double ratio)
{
    auto notWorse = [ratio](double a, double b) {
        if (b <= 0.0) return true;         // If the other party does not have this data, it is not considered inferior.
        return a + 1e-9 >= b * ratio;
    };
    return notWorse(s.avgQualityA, s.avgQualityB)
        && notWorse(s.avgSizeA, s.avgSizeB)
        && notWorse(s.avgPixelsA, s.avgPixelsB);
}

QString qualityNote(const MatchStats &s)
{
    return QStringLiteral("Quality %1/%2, Size %3/%4 MB, Pixel %5/%6")
        .arg(formatDouble(s.avgQualityA, 1), formatDouble(s.avgQualityB, 1),
             formatDouble(s.avgSizeA, 6), formatDouble(s.avgSizeB, 6),
             formatDouble(s.avgPixelsA, 0), formatDouble(s.avgPixelsB, 0));
}

/* A portrait of the "whole package" of a directory (does not rely on matching results, purely counts based on all pictures in the directory) */
struct DirProfile {
    double quality = 0.0;
    double pixels = 0.0;
    double sizeMB = 0.0;
};

DirProfile profileOf(const DirEntry &d, const QVector<ImageItem> &images)
{
    DirProfile p;
    if (d.images.isEmpty())
        return p;
    double q = 0, px = 0, sz = 0;
    for (int idx : d.images) {
        const ImageItem &it = images[idx];
        q += it.quality;
        px += double(it.pixels());
        sz += double(it.filesize);
    }
    const double n = double(d.images.size());
    p.quality = q / n;
    p.pixels = px / n;
    p.sizeMB = sz / n / (1024.0 * 1024.0);
    return p;
}

/*
 * Who is "more like a collection": used to determine the display order (left/right) for a pair of directories.
 *
 * This item **does not participate** in the determination of the inclusion relationship (the determination is made based on the content in decide()), it only determines
 * Who is the A column in FolderCompareWidget, and who is written first in the log——
 * Otherwise, the user will see that the one "more likely to be a collection and with better image quality" is ranked to the right.
 * You can't understand it just by looking at the picture.
 *
 * Sequence: Number of recursive pictures > Directory depth > Average quality > Average pixels > Average volume > Directory name (stable guarantee)
 */
bool looksMoreLikeCollection(const DirEntry &x, const DirProfile &px,
                             const DirEntry &y, const DirProfile &py)
{
    if (x.count() != y.count()) return x.count() > y.count();
    if (x.depth != y.depth) return x.depth > y.depth;
    if (!qFuzzyCompare(px.quality + 1.0, py.quality + 1.0)) return px.quality > py.quality;
    if (!qFuzzyCompare(px.pixels + 1.0, py.pixels + 1.0)) return px.pixels > py.pixels;
    if (!qFuzzyCompare(px.sizeMB + 1.0, py.sizeMB + 1.0)) return px.sizeMB > py.sizeMB;
    return x.name.compare(y.name, Qt::CaseInsensitive) < 0;
}

} // namespace

ExactDupAction decideExactDupRestore(int deletedFromA, int deletedFromB, bool folderKeepIsA)
{
    if (deletedFromA > deletedFromB)
        return ExactDupAction::RestoreToSubset;   // A has been deleted -> retain B
    if (deletedFromA < deletedFromB)
        return ExactDupAction::KeepCurrent;       // B has been deleted -> retain A
    return folderKeepIsA ? ExactDupAction::KeepCurrent : ExactDupAction::RestoreToSubset;
}

QString formatDouble(double v, int decimals)
{
    return QString::number(v, 'f', decimals);
}

QString folderPairSortKey(const QString &dirA, const QString &dirB)
{
    auto norm = [](const QString &p) {
        return QDir::cleanPath(QDir::fromNativeSeparators(p)).toLower();
    };
    QString a = norm(dirA);
    QString b = norm(dirB);
    if (a > b)
        std::swap(a, b);
    if (a.isEmpty() && b.isEmpty())
        return QString();
    return a + QLatin1Char('\n') + b;
}

MatchStats matchForTest(const DirEntry &collection, const DirEntry &subset,
                        const QVector<ImageItem> &images, const Options &opt)
{
    return matchDirs(collection, subset, images, opt);
}

Comparison decide(const DirEntry &dirA, const DirEntry &dirB,
                  const QVector<ImageItem> &images, const Options &opt)
{
    Comparison c;
    c.bToA = matchDirs(dirA, dirB, images, opt);   // How many pictures can be found in A in B
    c.aToB = matchDirs(dirB, dirA, images, opt);   // How many pictures can be found in B in A

    const int nA = c.bToA.nA;
    const int nB = c.bToA.nB;
    if (nA <= 0 || nB <= 0) {
        c.decision = Decision::None;
        c.note = QStringLiteral("There is no picture on one side");
        return c;
    }

    QString whyBA, whyAB;
    const bool bInA = contained(c.bToA, opt, &whyBA);
    const bool aInB = contained(c.aToB, opt, &whyAB);

    /* ----Auto direction ---- */
    if (bInA || aInB) {
        const bool nearEqual = std::abs(nA - nB) <= 1;

        /*
         * The content on both sides is exactly the same (the number is the same and all matched binaries are the same): this is "the same set of works"
         * "Two copies", just keep A in the default stable order, there is no need to do it manually every time.
         * Prompt word §2.1 allows this "process B/C first" default order.
         */
        if (nearEqual && nA == nB && bInA && aInB
            && c.aToB.identical >= nA && c.bToA.identical >= nB) {
            c.decision = Decision::KeepA;
            c.note = QStringLiteral("Two identical copies (%1), A is retained by default").arg(nA);
            return c;
        }

        if (nearEqual) {
            /*
             * The number is the same/only differs by 1: Distinguish the direction according to "the number of nesting levels of the candidate collection is larger".
             * The depth on both sides is the same and left to manual work - in this case, there are usually two identical directories.
             */
            if (bInA && dirA.depth > dirB.depth) {
                c.decision = Decision::KeepA;
                c.note = QStringLiteral("Quantity is close, depth %1 > %2").arg(dirA.depth).arg(dirB.depth);
            } else if (aInB && dirB.depth > dirA.depth) {
                c.decision = Decision::KeepB;
                c.note = QStringLiteral("Quantity is close, depth %1 > %2").arg(dirB.depth).arg(dirA.depth);
            } else {
                c.decision = Decision::Manual;
                c.reason = ManualReason::EqualSizeSameDepth;
                /*
                 * There are two real situations here. The prompts must be able to distinguish, otherwise the user will not understand why he is asked to choose:
                 * a) are similar in number and depth (two almost identical catalogs);
                 * b) The depth is different, but only one side satisfies the inclusion relationship - the rule for prompt words is
                 * "When the numbers are close, use 'candidate set deeper' to distinguish the direction", this unilateral situation is not satisfied,
                 * You cannot guess a direction in the order of the path.
                 */
                c.note = QStringLiteral("The quantity is close to (%1/%2), the depth %3/%4 cannot distinguish the direction, and manual work is required")
                             .arg(nA).arg(nB).arg(dirA.depth).arg(dirB.depth);
                return c;
            }
        } else if (bInA && aInB) {
            // Both sides are satisfied: the one with more is a collection
            c.decision = (nA > nB) ? Decision::KeepA : Decision::KeepB;
            c.note = QStringLiteral("Two-way included, direction determined by quantity %1/%2").arg(nA).arg(nB);
        } else if (bInA) {
            c.decision = Decision::KeepA;
            c.note = whyBA;
        } else {
            c.decision = Decision::KeepB;
            c.note = whyAB;
        }

        /*
         * There are also exclusive images on both sides: neither one is a clean superset of the other.
         * The fact that the similarity rate meets the standard only proves "most overlap" and cannot be used to judge the other party's unique works as redundant content——
         * This situation must be looked at (prompt word supplementary rules, see Options::bothUniqueMin for thresholds).
         */
        const int uniqA = nA - c.aToB.matched;
        const int uniqB = nB - c.bToA.matched;
        if (uniqA >= opt.bothUniqueMin && uniqB >= opt.bothUniqueMin) {
            c.decision = Decision::Manual;
            c.reason = ManualReason::BothSidesUnique;
            c.note = QStringLiteral("The similarity rate reaches the standard, but there are %1/%2 unique pictures on each side, and the directions need to be manually confirmed.")
                         .arg(uniqA).arg(uniqB);
            return c;
        }

        /* Quality threshold: All three indicators on the collection side must be >= 98% on the subset side */
        const MatchStats &st = c.activeStats();
        if (!qualityOk(st, opt.qualityRatio)) {
            c.decision = Decision::Manual;
            c.reason = ManualReason::QualityBelow;
            c.note += QStringLiteral("/ but") + qualityNote(st) + QStringLiteral("Less than 98%");
            return c;
        }
        c.note += QStringLiteral(" / ") + qualityNote(st);
        return c;
    }

    /* ---- When the automatic conditions are not met, determine whether to enter the manual queue ---- */
    const double rBA = c.bToA.ratio();
    const double rAB = c.aToB.ratio();
    const double maxRatio = std::max(rBA, rAB);
    const int maxIdentical = std::max(c.bToA.identical, c.aToB.identical);

    if (maxIdentical >= opt.manualIdenticalMin) {
        c.decision = Decision::Manual;
        c.reason = ManualReason::IdenticalDuplicates;
        c.note = QStringLiteral("Exactly duplicates %1 sheets, but contains insufficient conditions").arg(maxIdentical);
        return c;
    }
    if (maxRatio >= opt.manualRatio) {
        c.decision = Decision::Manual;
        c.reason = ManualReason::RatioInRange;
        c.note = QStringLiteral("The similarity rate %1% falls within the artificial range")
                     .arg(QString::number(100.0 * maxRatio, 'f', 1));
        return c;
    }

    c.decision = Decision::None;
    c.note = QStringLiteral("Insufficient similarity rate (%1%)")
                 .arg(QString::number(100.0 * maxRatio, 'f', 1));
    return c;
}

Analysis analyze(const QStringList &rootsIn, const QVector<ImageItem> &images, const Options &opt)
{
    Analysis out;
    out.images = images;

    /*
     * Root directory normalization + deduplication (cases/separators/ending slashes should not produce two roots).
     * For comparison, use lower, and keep the display as it is.
     */
    QStringList roots;
    QHash<QString, QString> rootByKey;   // lower(abs) -> as is abs
    for (const QString &r : rootsIn) {
        if (r.trimmed().isEmpty()) continue;
        const QString abs = QDir::cleanPath(QFileInfo(r.trimmed()).absoluteFilePath());
        const QString key = abs.toLower();
        if (rootByKey.contains(key)) continue;
        rootByKey.insert(key, abs);
        roots << abs;
    }
    out.rootDir = roots.value(0);

    if (roots.isEmpty())
        return out;

    QHash<QString, int> slotByDirKey;    // Absolute path of top-level directory (lower) -> dirs subscript
    QHash<int, QStringList> relByDir;    // dirs subscript -> relative path (used to calculate depth)

    for (int i = 0; i < images.size(); ++i) {
        const QString abs = QDir::cleanPath(QFileInfo(images[i].path).absoluteFilePath());

        /*
         * Find the root that wraps this file - take the longest one:
         * In theory, multiple root directories will not include each other (input verification will block it), but if it does occur, the most specific calculation will be used.
         * Depth is "relative to the root to which it belongs."
         */
        QString ownerRoot;
        QString rel;
        for (auto it = rootByKey.constBegin(); it != rootByKey.constEnd(); ++it) {
            const QString &rootAbs = it.value();
            const QString tmpRel = QDir(rootAbs).relativeFilePath(abs);
            if (tmpRel.startsWith(QStringLiteral("..")) || QDir::isAbsolutePath(tmpRel))
                continue;   // Not under this root
            if (tmpRel.length() >= rel.length() && !ownerRoot.isEmpty())
                continue;   // Already have a longer relative path = more specific root
            ownerRoot = rootAbs;
            rel = tmpRel;
        }
        if (ownerRoot.isEmpty())
            continue;   // Not in any root directory: ignore it directly

        const QStringList parts = rel.split(QLatin1Char('/'), Qt::SkipEmptyParts);
        if (parts.size() < 2)
            continue;   // Files placed directly in the root directory do not belong to any top-level subdirectory

        const QString name = parts.first();
        const QString dirPath = QDir::cleanPath(ownerRoot + QLatin1Char('/') + name);
        const QString dirKey = dirPath.toLower();

        int slot;
        auto it = slotByDirKey.constFind(dirKey);
        if (it == slotByDirKey.constEnd()) {
            DirEntry d;
            d.path = dirPath;
            d.name = name;          // For display only; the same name across roots does not represent the same directory
            slot = out.dirs.size();
            out.dirs << d;
            slotByDirKey.insert(dirKey, slot);
        } else {
            slot = it.value();
        }

        out.dirs[slot].images << i;
        if (parts.size() == 2)
            out.dirs[slot].directImages << i;
        relByDir[slot] << rel;
    }

    /* Matching must be independent of traversal order: images within each directory are sorted by path */
    for (DirEntry &d : out.dirs) {
        std::sort(d.images.begin(), d.images.end(), [&images](int x, int y) {
            return images[x].path < images[y].path;
        });
        std::sort(d.directImages.begin(), d.directImages.end(), [&images](int x, int y) {
            return images[x].path < images[y].path;
        });
    }

    /* Depth = relative level of the deepest image in the directory (directly placed inside = 1) */
    for (auto it = relByDir.constBegin(); it != relByDir.constEnd(); ++it) {
        int depth = 1;
        for (const QString &rel : it.value())
            depth = std::max(depth, int(rel.count(QLatin1Char('/'))));
        out.dirs[it.key()].depth = depth;
    }

    /* Pre-sort: Put the one that is "more like a collection" first, so that the order of the interface and logs will not be counter-intuitive. */
    QVector<DirProfile> profiles;
    profiles.reserve(out.dirs.size());
    for (const DirEntry &d : std::as_const(out.dirs))
        profiles << profileOf(d, images);

    for (int i = 0; i < out.dirs.size(); ++i) {
        for (int j = i + 1; j < out.dirs.size(); ++j) {
            int ia = i, ib = j;
            if (looksMoreLikeCollection(out.dirs[ib], profiles[ib],
                                        out.dirs[ia], profiles[ia])) {
                std::swap(ia, ib);
            }
            Comparison c = decide(out.dirs[ia], out.dirs[ib], images, opt);
            // The subscript must be added here: the caller relies on a/b to find the directory. If it is missing, the entire pair will be skipped.
            c.a = ia;
            c.b = ib;
            out.comparisons << c;
        }
    }

    return out;
}

QStringList previewPaths(const DirEntry &dir, const Analysis &analysis)
{
    QStringList all;
    all.reserve(dir.images.size());
    for (int idx : dir.images)
        all << analysis.images[idx].path;
    all.sort(Qt::CaseInsensitive);

    QStringList out;
    const int n = all.size();
    if (n == 0)
        return out;
    if (n <= 4) {
        out = all;
        return out;
    }

    // The first picture/the middle two pictures/the last picture
    out << all.at(0)
        << all.at(n / 2 - 1)
        << all.at(n / 2)
        << all.at(n - 1);
    return out;
}

CompareView makeView(const Comparison &cmp, const DirEntry &dirA, const DirEntry &dirB,
                     const Analysis &analysis)
{
    CompareView v;
    v.dirA = dirA.path;
    v.dirB = dirB.path;
    v.countA = dirA.count();
    v.countB = dirB.count();
    v.note = cmp.note;

    switch (cmp.decision) {
    case Decision::KeepA: v.keepHint = QStringLiteral("A"); break;
    case Decision::KeepB: v.keepHint = QStringLiteral("B"); break;
    default: break;
    }

    /*
     * A/B of MatchStats is the "collection side/subset side" caliber, not the "catalog A / catalog B".
     * When the collection is B (KeepB), activeStats() falls on aToB, and avg*A* in that structure is stored
     * Directory B data - copying directly will reverse the mean/size/pixel values of the two columns A and B on the interface.
     * (Even "who is greener" will be countered). Explicitly mapped here once.
     */
    const MatchStats &st = cmp.activeStats();
    const bool sideSwapped = (cmp.decision == Decision::KeepB);
    v.qualityA = sideSwapped ? st.avgQualityB : st.avgQualityA;
    v.qualityB = sideSwapped ? st.avgQualityA : st.avgQualityB;
    v.sizeA    = sideSwapped ? st.avgSizeB    : st.avgSizeA;
    v.sizeB    = sideSwapped ? st.avgSizeA    : st.avgSizeB;
    v.pixelsA  = sideSwapped ? st.avgPixelsB  : st.avgPixelsA;
    v.pixelsB  = sideSwapped ? st.avgPixelsA  : st.avgPixelsB;
    v.widthA   = sideSwapped ? st.avgWidthB   : st.avgWidthA;
    v.widthB   = sideSwapped ? st.avgWidthA   : st.avgWidthB;
    v.heightA  = sideSwapped ? st.avgHeightB  : st.avgHeightA;
    v.heightB  = sideSwapped ? st.avgHeightA  : st.avgHeightB;
    /*
     * The caliber of lb_duplicate_count: "Number of image pairs judged to be similar/duplicate" in the current direction
     * (matched is the number of pictures matched on the subset side, one-to-one matching, so the two are equal).
     * These two items have nothing to do with the direction: the A column is always "how many pictures were hit in the directory A", and the B column is the same.
     */
    v.duplicateA = cmp.aToB.matched;   // The number of pictures matched by B on the A side
    v.duplicateB = cmp.bToA.matched;   // The number of pictures matched by A on the B side
    /* When there is no match even once, the quality/size/resolution have no statistical significance -> the interface displays N/A */
    v.hasMatch = (cmp.bToA.matched > 0 || cmp.aToB.matched > 0);

    v.previewA = previewPaths(dirA, analysis);
    v.previewB = previewPaths(dirB, analysis);
    return v;
}

} // namespace foldercompare
