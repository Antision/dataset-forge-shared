#ifndef DUPMOVE_H
#define DUPMOVE_H

/*
 * Universal implementation of file-level "move to duplicate / restore from duplicate" (does not rely on windows, can be tested off-screen).
 * Rules: Add _1/_2 suffix when the target already exists, and never overwrite it; return error on failure, and do not falsely report success.
 */
#include <QSet>
#include <QString>

namespace dupmove {

struct Result {
    bool    ok = false;
    QString targetPath;   // The true path after success
    QString error;
};

/* Find a non-conflicting name for fileName under dir (existence is _1, _2...) */
QString uniquePath(const QString &dir, const QString &fileName,
                   const QSet<QString> &reserved = QSet<QString>());

/* Move filePath into the duplicateDir subdirectory (create it if it does not exist) */
Result moveIntoDuplicate(const QString &filePath, const QString &duplicateDir);

/* Restore the files in duplicate to originalPath; if the original name is occupied, add _num and do not overwrite it. */
Result restoreFromDuplicate(const QString &pathInDuplicate, const QString &originalPath);

} // namespace dupmove

#endif // DUPMOVE_H
