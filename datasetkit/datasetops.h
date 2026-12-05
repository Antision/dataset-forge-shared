#ifndef DATASETOPS_H
#define DATASETOPS_H

/**
 * @file datasetops.h
 * @brief Group file operations: rename / move one image with its caption (DS-02).
 *
 * Everything is planned first and applied second. A plan contains the exact
 * source/target pair of every file, so the caller can show it, and apply() can
 * verify every step. Rules that keep user data safe:
 *
 *  - only the image and same-stem `.txt` files of a group are ever touched;
 *  - nothing is overwritten: an existing target is a conflict (Abort) or the
 *    base name gets `_1`/`_2` (AppendSuffix);
 *  - the whole group is one item: when the caption cannot be moved, the image
 *    is moved back before the error is reported;
 *  - a batch is capped at 500 groups (DS-02).
 */

#include "datasettypes.h"

#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVector>

namespace datasetkit {

enum class ConflictPolicy {
    Abort,        ///< refuse the plan when any target is taken
    AppendSuffix  ///< choose `_1`, `_2`, ... instead
};

constexpr int kMaxGroupsPerBatch = 500;

struct FileMove {
    QString source;
    QString target;
    qint64 size = 0;
};

struct GroupOperation {
    QString imagePath;      ///< original image
    QString captionPath;    ///< original caption, empty when there is none
    QString newBase;        ///< the base name this group will have
    QString newSuffix;      ///< empty means "keep the original extension"
    QString targetDir;
    QString targetImage;
    QString targetCaption;
    QVector<FileMove> moves;
    QStringList notes;
};

struct GroupPlan {
    QString root;
    QString operation;      ///< "rename" or "move"
    QVector<GroupOperation> groups;
    QStringList skipped;
    bool isEmpty() const { return groups.isEmpty(); }
};

struct MoveRequest {
    QString imagePath;
    QString newBase;        ///< empty = keep the current base name
    QString newSuffix;      ///< empty = keep the current extension
    QString targetDir;
};

class DatasetGroupOps
{
public:
    /// The image followed by every `<same stem>.txt` in its folder.
    static QStringList groupFilesForImage(const QString& imagePath);

    /// Legal Windows base name: non-empty, no illegal chars, no reserved device
    /// name, no leading/trailing dot or space.
    static bool validateBaseName(const QString& base, QString* error);
    /// Empty (keep) or 1..8 alphanumeric characters.
    static bool validateSuffix(const QString& suffix, QString* error);

    /// Renames every selected image to `newBase` (DS-05/DS-07 "rename in place").
    static GroupPlan planRename(const QString& root, const QStringList& imagePaths,
                                const QString& newBase, const QString& newSuffix,
                                ConflictPolicy policy, QString* error);

    /// Moves every group to its target folder, optionally renaming it on the way.
    static GroupPlan planMove(const QString& root, const QVector<MoveRequest>& requests,
                              ConflictPolicy policy, QString* error);

    /**
     * @brief Executes a plan.
     *
     * Each group is all-or-nothing and is rolled back on failure; the remaining
     * groups still run, so one bad row does not discard a 200-file move. Returns
     * false when any group failed and fills `error` with the first failure.
     * `manifest` receives the JSON written next to the source root.
     */
    static bool apply(const GroupPlan& plan, QJsonObject* manifest,
                      QString* error = nullptr);

    /**
     * @brief Copies image groups into `targetDir` without overwriting anything.
     *
     * The image keeps its same-stem `.txt`; a taken name gets `_1`, `_2`, ...
     * for both files together. The batch is all-or-nothing: on any failure the
     * files already copied by this call are removed again. `copiedImages`
     * receives the *target* image paths (for selecting the pasted rows).
     */
    static bool copyGroupsTo(const QStringList& imagePaths, const QString& targetDir,
                             QStringList* copiedImages, QStringList* skipped = nullptr,
                             QString* error = nullptr);

    /// Copies plain files (an orphan .txt, ...) with the same `_1` rule.
    static bool copyFilesTo(const QStringList& filePaths, const QString& targetDir,
                            QStringList* copiedFiles, QString* error = nullptr);

    /// One file, never overwriting, cross-volume allowed, verified afterwards.
    static bool moveFileNoReplace(const QString& source, const QString& target,
                                  QString* error = nullptr);

    /**
     * @brief Renames a folder in place (non-recursive browse mode).
     *
     * Same rules as a file rename: the new name is validated first, an existing
     * target is a conflict (only a case-only rename is allowed), the result is
     * verified with fileExistsExact(), and a manifest is written under the
     * parent folder. Nothing inside the folder is touched.
     */
    static bool renameFolder(const QString& folderPath, const QString& newName,
                             QString* error = nullptr);
};

} // namespace datasetkit

#endif // DATASETOPS_H
