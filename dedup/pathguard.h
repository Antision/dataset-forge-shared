#ifndef PATHGUARD_H
#define PATHGUARD_H

/*
 * Defensive verification of input paths (pure function, with single test).
 *
 * "Enter multiple paths when deduplicating" is dangerous in itself: if the same file belongs to two input directories at the same time,
 * It will be scanned twice, depth will be counted once by each of the two roots, and it will automatically belong to the two sides fighting for complete repetition——
 * And these actions will actually move files. So block it at the entrance instead of fixing it after going in.
 */

#include <QDir>
#include <QFileInfo>
#include <QString>
#include <QStringList>

namespace pathguard {

/* Standardization: unified delimiter, trailing slash removal, lowercase (Windows path is case-insensitive) */
inline QString norm(const QString &p)
{
    QString s = QDir::cleanPath(QDir::toNativeSeparators(p.trimmed()));
    s.replace(QLatin1Char('\\'), QLatin1Char('/'));
    while (s.endsWith(QLatin1Char('/')) && s.size() > 1) s.chop(1);
    return s.toLower();
}

/* Whether child is equal to parent, or below parent. Determine boundaries based on path separators, not string prefixes */
inline bool isUnder(const QString &child, const QString &parent)
{
    const QString c = norm(child);
    const QString p = norm(parent);
    if (c.isEmpty() || p.isEmpty()) return false;
    if (p == QLatin1String(".")) return false;   // Do not use it as the root when the empty path is changed to "." by cleanPath
    return c == p || c.startsWith(p + QLatin1Char('/'));
}

/*
 * Multiple input paths are not allowed to include each other.
 * Return an empty string = passed; otherwise, return the reason that can be directly displayed to the user (including the two paths where the problem occurred).
 */
inline QString checkNoNested(const QStringList &paths)
{
    for (int i = 0; i < paths.size(); ++i) {
        if (paths[i].trimmed().isEmpty()) continue;
        for (int j = i + 1; j < paths.size(); ++j) {
            if (paths[j].trimmed().isEmpty()) continue;
            const QString a = paths[i].trimmed();
            const QString b = paths[j].trimmed();
            if (norm(a).isEmpty() || norm(b).isEmpty()) continue;
            if (isUnder(a, b)) {
                return QStringLiteral("There is an inclusion relationship in the input directory, and the same batch of files will be scanned repeatedly: \n\n"
                                      "%1\n included in %2\n\n"
                                      "Please keep only the outermost directory, or remove the nested level.").arg(a, b);
            }
            if (isUnder(b, a)) {
                return QStringLiteral("There is an inclusion relationship in the input directory, and the same batch of files will be scanned repeatedly: \n\n"
                                      "%1\n included in %2\n\n"
                                      "Please keep only the outermost directory, or remove the nested level.").arg(b, a);
            }
        }
    }
    return QString();
}

} // namespace pathguard

#endif // PATHGUARD_H
