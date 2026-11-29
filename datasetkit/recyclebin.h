#ifndef RECYCLEBIN_H
#define RECYCLEBIN_H

/**
 * @file recyclebin.h
 * @brief The only way this code base deletes user files (DS-08, I-2).
 *
 * `trash()` uses `IFileOperation` with `FOF_ALLOWUNDO | FOF_WANTNUKEWARNING`:
 *  - the files go to the recycle bin and can be restored;
 *  - if the bin cannot take them, the shell asks before deleting permanently
 *    (we never pass FOF_NOCONFIRMATION, so there is no silent permanent delete).
 *
 * `isAvailableFor()` lets the UI warn *before* the operation (a red "this will
 * be deleted permanently" confirmation) when the volume has no recycle bin
 * (network shares, some removable media, a disabled bin).
 *
 * There is deliberately no "remove without confirmation": permanent deletion is
 * a separate, explicit call used only after the user confirmed the red warning.
 */

#include <QString>
#include <QStringList>

namespace datasetkit {

struct TrashResult {
    bool ok = false;
    bool recycleUnavailable = false;  ///< caller must confirm permanent deletion
    bool cancelled = false;           ///< the user said no in a shell prompt
    QString error;
    QStringList trashed;
};

class RecycleBin
{
public:
    /// True when files on this volume can go to the recycle bin.
    static bool isAvailableFor(const QString& path);

    /// Moves the files to the recycle bin. Never deletes permanently on its own.
    static TrashResult trash(const QStringList& paths);

    /**
     * @brief Deletes files for good.
     *
     * Only after the caller showed the red warning required by DS-08.
     */
    static TrashResult deletePermanently(const QStringList& paths);
};

} // namespace datasetkit

#endif // RECYCLEBIN_H
