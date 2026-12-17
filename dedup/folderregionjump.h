#ifndef FOLDERREGIONJUMP_H
#define FOLDERREGIONJUMP_H

/*
 * **Placement rules** for jumping between "directory comparison areas" (pure function, single test coverage).
 *
 * Why take it out separately:
 * After the judgment is extracted into a pure function, it can be directly tested individually, and it has two places that are easy to write in reverse:
 * · next request fell to **Pending** (the processed pair should not be stopped again);
 * · prev only requires **valid** (not invalid), Pending is not required - just look back.
 * The batch that has been processed;
 * Both also require that "the region key is different from the current row" (region = the immediate parent directory pair of A, B,
 * See pairDirSortKey / foldercompare::folderPairSortKey).
 * After extracting the pure function, what is given is a table (area key, status, failure bit), which is decoupled from the window.
 *
 * The row description only uses two fields state + invalidMask and does not touch the file/path, so this header file
 * Relying only on pairstate_math.h, the program can be independently tested directly on include.
 *
 * The access method uses template callback instead of QVector:. There may be tens of thousands of m_pairs in the QVector: window, and each jump
 * What really needs to be determined is only the lines "from the current line backward/forward to the target" - use rowAt (i) on demand
 * When reading, there is no need to count the area keys of the entire table just for one jump (pairDirSortKey requires path normalization).
 */

#include "pairstate_math.h"

#include <QString>

namespace folderregion {

/* One row = one pair. region is empty, which means "there is no area in this line" (empty pair / out of bounds / cannot get the directory on both sides) */
struct Row {
    QString  region;
    PairState state       = PairState::Pending;
    quint8    invalidMask = 0;
};

/*
 * Jump back: **First line Pending** in the next area.
 *
 * · The remaining pairs of the same directory in the current area are skipped directly - the ordinary next only moves one pair to one area
 * Dozens of pairs of pictures in the same directory need to be clicked dozens of times to get out;
 * · The drop point must be that Pending: has been dropped by remove / jump, not "the next thing to do";
 * In addition, files with non-zero failure bits will not be accepted (the files referenced by that pair have been moved by other pairs and remain there.
 * Nothing can be done);
 * · If the area key is the same as the current row, it is not counted as the "next area".
 *
 * When currentIndex < 0 (not yet started/out of bounds), it is processed as "empty area", that is, Pending falls for the first time.
 * Not found returns -1.
 */
template <typename RowFn>
inline int nextPendingRow(int rowCount, const RowFn &rowAt, int currentIndex)
{
    const Row cur = (currentIndex >= 0 && currentIndex < rowCount) ? rowAt(currentIndex) : Row{};

    for (int i = (currentIndex < 0 ? 0 : currentIndex + 1); i < rowCount; ++i) {
        const Row r = rowAt(i);
        if (r.region.isEmpty()) continue;                       // Empty lines have no area and are not counted as landing points.
        if (r.region == cur.region) continue;                   // Still in the current area
        if (r.state != PairState::Pending) continue;             // Stop only Pending
        if (pairLooksInvalid(r.state, r.invalidMask)) continue;  // Invalid Pending will not be accepted either.
        return i;
    }
    return -1;
}

/*
 * Jump forward: The lowest one in the previous area is effective against.
 *
 * · "Valid" = pairLooksInvalid() is false, regardless of whether it is Pending - when passing from back to front
 * What the user wants to see is the batch at the end of this area (usually just scanned in, or just processed),
 * Asking for Pending will make almost all lookbacks fail;
 * · "Bottom" instead of "Top": the landing point must be at the end of the area. Scanning is from the end to the beginning.
 * Therefore, you should stop when you encounter a valid pair for the first time - continuing to scan forward will only degenerate into the "first line in the area".
 * This is exactly what I wrote wrong before (the assignment was not break, and the minimum subscript was left at the end of the loop);
 * · When there is no valid pair in the entire area, retreat to the lowest row in the area: it is better to stop at one
 * If the connection fails, there will be no "no response after pressing it" (the user will regard it as a shortcut key that has not been connected).
 *
 * When currentIndex < 0, start searching from the end of the table. Not found (no other area in front) returns -1.
 */
template <typename RowFn>
inline int lastValidRowOfPreviousRegion(int rowCount, const RowFn &rowAt, int currentIndex)
{
    if (rowCount <= 0)
        return -1;

    const Row cur = (currentIndex >= 0 && currentIndex < rowCount) ? rowAt(currentIndex) : Row{};

    /* 1) Find the previous area: moving forward from the current line, the first line "region key is different from the current one" is the bottom line */
    QString prevRegion;
    int bottom = -1;
    for (int i = (currentIndex < 0 ? rowCount - 1 : currentIndex - 1); i >= 0; --i) {
        const Row r = rowAt(i);
        if (r.region.isEmpty()) continue;      // Empty lines neither participate in judgment nor serve as boundaries.
        if (r.region == cur.region) continue;  // Still in the current area
        prevRegion = r.region;
        bottom = i;
        break;
    }
    if (bottom < 0)
        return -1;

    /* 2) Find the first valid pair in this area from the end to the beginning; if not found, use the bottom row of the area. */
    for (int i = bottom; i >= 0; --i) {
        const Row r = rowAt(i);
        if (r.region.isEmpty()) continue;      // Empty lines within regions should not truncate the scan
        if (r.region != prevRegion) break;     // Get out of this area
        if (!pairLooksInvalid(r.state, r.invalidMask))
            return i;
    }
    return bottom;
}

} // namespace folderregion

#endif // FOLDERREGIONJUMP_H
