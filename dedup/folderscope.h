#ifndef FOLDERSCOPE_H
#define FOLDERSCOPE_H

/*
 * Scope determination of directory-level operations (pure functions, single test coverage).
 *
 * "These two directories" = the **direct parent directories** of each of the two images. Jump These Folders and
 * Remove A/B/Both (directory level) share the same set of range definitions:
 * · Direction-independent: a pair (dirA, dirB) and (dirB, dirA) are the same directory pair;
 * · Only recognize layer relationships: subdirectories nested one level and other subdirectories on the same level are not counted.
 *
 * The reason for taking it out separately: It is wrong to delete files by "A/B bit of each pair" - positioning (collection priority)
 * The same picture will appear in A or B in different pairs. Bitwise deletion will delete the wrong edge.
 * The correct approach is "delete the one of these pairs that falls in a certain **directory**".
 */

#include <QDir>
#include <QSet>
#include <QString>

#include <utility>

namespace folderscope {

/*
 * Normalized keys for directory pairs: direction-independent, case-independent, delimiter-independent.
 *
 * There is only this implementation in the whole project (dirPairKeyOf in the window also transposes it), because
 * The key of m_folderKeep, the key of directory level remove/jump, the key of "directory pair by jump"
 * It must be the same thing - once there are two sets of writing methods, "jump is obviously there but it is still in the list" will appear.
 */
inline QString pairKey(const QString &a, const QString &b)
{
    if (a.isEmpty() || b.isEmpty())
        return QString();
    QString k1 = QDir::cleanPath(QDir::fromNativeSeparators(a)).toLower();
    QString k2 = QDir::cleanPath(QDir::fromNativeSeparators(b)).toLower();
    if (k1 == k2)
        return QString();
    if (k1 > k2)
        std::swap(k1, k2);
    return k1 + QLatin1Char('|') + k2;
}

/* Whether this pair falls between "these two directories" (regardless of direction) */
inline bool inFolderPair(const QString &dirA, const QString &dirB,
                         const QString &pairDirA, const QString &pairDirB)
{
    if (dirA.isEmpty() || dirB.isEmpty() || dirA == dirB)
        return false;
    if (pairDirA.isEmpty() || pairDirB.isEmpty())
        return false;
    return (pairDirA == dirA && pairDirB == dirB)
        || (pairDirA == dirB && pairDirB == dirA);
}

/*
 * Is this pair (two top-level subdirectories) one of the directory pairs dropped by jump.
 *
 * jump = There is no comparison between these two directories, so the similar pairs between them must be deleted entirely.
 * Instead of leaving it as "scatter pair without collection direction". The key writing method is unified by pairKey to avoid appearing
 * "jump is in the list but is still in the list" is a problem of mismatched keys.
 */
inline bool isJumpedPair(const QSet<QString> &jumped, const QString &dirA, const QString &dirB)
{
    const QString k = pairKey(dirA, dirB);
    return !k.isEmpty() && jumped.contains(k);
}

/*
 * Which side of the pair should be deleted. Return 0=A bit, 1=B bit, 2=both sides.
 * side: 0 = delete "the pictures in the target directory A", 1 = delete "the pictures in the target directory B", 2 = delete both sides
 * pairDirA: The directory where the A bit files of this pair are located
 */
inline int removeSideFor(const QString &targetDirA, const QString &targetDirB,
                         const QString &pairDirA, int side)
{
    if (side == 2) return 2;
    const QString target = (side == 0) ? targetDirA : targetDirB;
    if (target.isEmpty()) return -1;
    return (pairDirA == target) ? 0 : 1;
}

} // namespace folderscope

#endif // FOLDERSCOPE_H
