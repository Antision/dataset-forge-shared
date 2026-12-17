#include "datasetops.h"

#include "datasetmanifest.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QSet>

#ifdef Q_OS_WIN
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

namespace datasetkit {

namespace {

const char* const kIllegalChars = "<>:\"/\\|?*";

QString joinPath(const QString& dir, const QString& name)
{
    return QDir(dir).absoluteFilePath(name);
}

bool hasIllegalChars(const QString& name)
{
    for (const QChar ch : name) {
        if (ch.unicode() < 0x20)
            return true;
        if (QString::fromLatin1(kIllegalChars).contains(ch))
            return true;
    }
    return false;
}

bool isReservedDeviceName(const QString& base)
{
    static const QSet<QString> names = {
        QStringLiteral("CON"), QStringLiteral("PRN"), QStringLiteral("AUX"),
        QStringLiteral("NUL"),
        QStringLiteral("COM1"), QStringLiteral("COM2"), QStringLiteral("COM3"),
        QStringLiteral("COM4"), QStringLiteral("COM5"), QStringLiteral("COM6"),
        QStringLiteral("COM7"), QStringLiteral("COM8"), QStringLiteral("COM9"),
        QStringLiteral("LPT1"), QStringLiteral("LPT2"), QStringLiteral("LPT3"),
        QStringLiteral("LPT4"), QStringLiteral("LPT5"), QStringLiteral("LPT6"),
        QStringLiteral("LPT7"), QStringLiteral("LPT8"), QStringLiteral("LPT9")
    };
    return names.contains(base.toUpper());
}

QString relativeToRoot(const QString& root, const QString& path)
{
    return QDir::fromNativeSeparators(QDir(root).relativeFilePath(path));
}

QString win32ErrorText(DWORD code)
{
#ifdef Q_OS_WIN
    wchar_t* buffer = nullptr;
    const DWORD length = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM
            | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&buffer), 0, nullptr);
    QString message;
    if (length && buffer)
        message = QString::fromWCharArray(buffer, int(length)).trimmed();
    if (buffer)
        LocalFree(buffer);
    while (message.endsWith(QLatin1Char('.')) || message.endsWith(QLatin1Char('\n')))
        message.chop(1);
    return message.isEmpty() ? QStringLiteral("error %1").arg(code) : message;
#else
    Q_UNUSED(code);
    return QStringLiteral("unknown error");
#endif
}

QString extendedPath(const QString& path)
{
#ifdef Q_OS_WIN
    QString native = QDir::toNativeSeparators(QDir(path).absolutePath());
    if (native.length() < 240 || native.startsWith(QStringLiteral("\\\\?\\")))
        return native;
    if (native.startsWith(QStringLiteral("\\\\")))
        return QStringLiteral("\\\\?\\UNC\\") + native.mid(2);
    return QStringLiteral("\\\\?\\") + native;
#else
    return path;
#endif
}

/// Checks one candidate target against the disk and the names this plan already
/// uses. A target that exists is a conflict, even when another group of the same
/// plan would move it away: the plan and apply() then agree, and the user sees a
/// clear error instead of a rename order that depends on internals.
bool candidateIsFree(const QString& source, const QString& target,
                     QSet<QString>* planned, QString* reason)
{
    const QString key = QDir::cleanPath(target).toCaseFolded();
    if (planned->contains(key)) {
        if (reason)
            *reason = QStringLiteral("another group already uses %1")
                          .arg(QDir::toNativeSeparators(target));
        return false;
    }
    if (QFileInfo::exists(target) && !isCaseOnlyRename(source, target)) {
        if (reason)
            *reason = QStringLiteral("%1 already exists")
                          .arg(QDir::toNativeSeparators(target));
        return false;
    }
    return true;
}

QString withSuffix(const QString& base, const QString& suffix)
{
    return suffix.isEmpty() ? base : base + QLatin1Char('.') + suffix;
}

bool pathFits(const QString& path, QString* reason)
{
    if (path.length() < 260)
        return true;
    if (reason)
        *reason = QStringLiteral("path is %1 characters (limit 260): %2")
                      .arg(path.length())
                      .arg(QDir::toNativeSeparators(path));
    return false;
}

/// QFile::copy() plus a size check; a half-written target is removed again so a
/// failed paste never leaves a truncated picture behind.
bool copyFileVerified(const QString& source, const QString& target, QString* error)
{
    const QFileInfo sourceInfo(source);
    if (!sourceInfo.exists() || !sourceInfo.isFile()) {
        if (error)
            *error = QStringLiteral("Source does not exist: %1")
                         .arg(QDir::toNativeSeparators(source));
        return false;
    }
    if (QFileInfo::exists(target)) {
        if (error)
            *error = QStringLiteral("Target already exists: %1")
                         .arg(QDir::toNativeSeparators(target));
        return false;
    }
    if (!QFile::copy(source, target)) {
        if (error)
            *error = QStringLiteral("Could not copy %1 to %2")
                         .arg(QDir::toNativeSeparators(source),
                              QDir::toNativeSeparators(target));
        return false;
    }
    const QFileInfo targetInfo(target);
    if (targetInfo.exists() && targetInfo.size() == sourceInfo.size())
        return true;
    QFile::remove(target);
    if (error)
        *error = QStringLiteral("Verification failed after copying %1")
                     .arg(QDir::toNativeSeparators(source));
    return false;
}

/// Builds one group, resolving target-name conflicts according to `policy`.
bool buildGroup(const QString& imagePath, const QString& captionPath,
                const QString& requestedBase, const QString& requestedSuffix,
                const QString& targetDir, ConflictPolicy policy,
                QSet<QString>* planned, GroupOperation* out, QString* error)
{
    const QFileInfo image(imagePath);
    const QString oldBase = image.completeBaseName();
    const QString oldSuffix = image.suffix();
    const QString suffix = requestedSuffix.isEmpty() ? oldSuffix : requestedSuffix;

    if (requestedBase == oldBase
        && suffix.compare(oldSuffix, Qt::CaseInsensitive) == 0
        && targetDir.compare(image.absolutePath(), Qt::CaseInsensitive) == 0) {
        return false;                       // nothing to do, caller records a note
    }

    QString base = requestedBase;
    QString targetImage;
    QString targetCaption;
    QString reason;

    for (int attempt = 0; attempt < 1000; ++attempt) {
        const QString candidateBase =
            attempt == 0 ? base : QStringLiteral("%1_%2").arg(base).arg(attempt);
        const QString imageTarget =
            joinPath(targetDir, withSuffix(candidateBase, suffix));
        const QString captionTarget =
            captionPath.isEmpty() ? QString()
                                  : joinPath(targetDir, candidateBase + QStringLiteral(".txt"));

        if (!pathFits(imageTarget, &reason)) {
            if (policy == ConflictPolicy::Abort) {
                if (error)
                    *error = reason;
                return false;
            }
            continue;
        }
        if (!captionTarget.isEmpty() && !pathFits(captionTarget, &reason)) {
            if (policy == ConflictPolicy::Abort) {
                if (error)
                    *error = reason;
                return false;
            }
            continue;
        }
        if (!candidateIsFree(imagePath, imageTarget, planned, &reason)
            || (!captionTarget.isEmpty()
                && !candidateIsFree(captionPath, captionTarget, planned, &reason))) {
            if (policy == ConflictPolicy::Abort) {
                if (error)
                    *error = reason;
                return false;
            }
            continue;
        }

        targetImage = imageTarget;
        targetCaption = captionTarget;
        base = candidateBase;
        break;
    }

    if (targetImage.isEmpty()) {
        if (error)
            *error = QStringLiteral("Could not find a free name for %1")
                         .arg(QDir::toNativeSeparators(imagePath));
        return false;
    }

    planned->insert(QDir::cleanPath(targetImage).toCaseFolded());
    if (!targetCaption.isEmpty())
        planned->insert(QDir::cleanPath(targetCaption).toCaseFolded());

    GroupOperation group;
    group.imagePath = image.absoluteFilePath();
    group.captionPath = captionPath;
    group.newBase = base;
    group.newSuffix = suffix;
    group.targetDir = targetDir;
    group.targetImage = targetImage;
    group.targetCaption = targetCaption;
    group.moves.append({group.imagePath, targetImage, image.size()});
    if (!captionPath.isEmpty())
        group.moves.append({captionPath, targetCaption,
                            QFileInfo(captionPath).size()});
    *out = group;
    return true;
}

QStringList captionFilesFor(const QString& imagePath)
{
    const QFileInfo image(imagePath);
    const QDir dir(image.absolutePath());
    QStringList out;
    const QFileInfoList files = dir.entryInfoList(QDir::Files | QDir::NoDotAndDotDot,
                                                  QDir::Name);
    int siblingImages = 0;
    for (const QFileInfo& file : files) {
        if (file.absoluteFilePath().compare(image.absoluteFilePath(),
                                            Qt::CaseInsensitive) == 0)
            continue;
        if (file.completeBaseName().compare(image.completeBaseName(),
                                           Qt::CaseInsensitive) != 0)
            continue;
        if (file.suffix().compare(QStringLiteral("txt"), Qt::CaseInsensitive) == 0)
            out.append(file.absoluteFilePath());
        else if (isImageExtension(file.suffix()))
            ++siblingImages;
    }
    /*
     * Ambiguous ownership: DatasetIndex gives a shared caption to exactly one
     * image, but callers here only have a path. Moving / renaming / deleting a
     * "group" built from the filename alone would steal another image's caption
     * (a.jpg + a.png + a.txt: right-clicking a.png must not delete a.txt).
     * An ambiguous caption is never touched; the index issue list tells the
     * user to resolve the duplicate stem first.
     */
    if (out.size() != 1 || siblingImages > 0)
        return QStringList();
    return out;
}

} // namespace

QStringList DatasetGroupOps::groupFilesForImage(const QString& imagePath)
{
    QStringList out;
    const QFileInfo image(imagePath);
    if (!image.exists() || !image.isFile())
        return out;
    out.append(image.absoluteFilePath());
    out.append(captionFilesFor(image.absoluteFilePath()));
    return out;
}

bool DatasetGroupOps::validateBaseName(const QString& base, QString* error)
{
    if (base.isEmpty()) {
        if (error)
            *error = QStringLiteral("The base name is empty");
        return false;
    }
    if (base != base.trimmed()) {
        if (error)
            *error = QStringLiteral("The base name cannot start or end with a space");
        return false;
    }
    if (base == QLatin1String(".") || base == QLatin1String("..")) {
        if (error)
            *error = QStringLiteral("The base name cannot be . or ..");
        return false;
    }
    if (base.endsWith(QLatin1Char('.'))) {
        if (error)
            *error = QStringLiteral("The base name cannot end with a dot");
        return false;
    }
    if (hasIllegalChars(base)) {
        if (error)
            *error = QStringLiteral("The base name contains characters Windows does not allow");
        return false;
    }
    if (isReservedDeviceName(base)) {
        if (error)
            *error = QStringLiteral("%1 is a reserved Windows device name").arg(base);
        return false;
    }
    if (base.length() > 180) {
        if (error)
            *error = QStringLiteral("The base name is too long");
        return false;
    }
    return true;
}

bool DatasetGroupOps::validateSuffix(const QString& suffix, QString* error)
{
    if (suffix.isEmpty())
        return true;
    if (suffix.length() > 8) {
        if (error)
            *error = QStringLiteral("The extension can be at most 8 characters");
        return false;
    }
    for (const QChar ch : suffix) {
        if (!ch.isLetterOrNumber() || ch.unicode() > 0x7f) {
            if (error)
                *error = QStringLiteral("The extension can only contain letters and digits");
            return false;
        }
    }
    return true;
}

GroupPlan DatasetGroupOps::planRename(const QString& root, const QStringList& imagePaths,
                                      const QString& newBase, const QString& newSuffix,
                                      ConflictPolicy policy, QString* error)
{
    GroupPlan plan;
    plan.root = normalizedPath(root);
    plan.operation = QStringLiteral("rename");

    QString validationError;
    if (!validateBaseName(newBase, &validationError)
        || !validateSuffix(newSuffix, &validationError)) {
        if (error)
            *error = validationError;
        return plan;
    }
    if (imagePaths.size() > kMaxGroupsPerBatch) {
        if (error)
            *error = QStringLiteral("Only %1 images can be renamed at once")
                         .arg(kMaxGroupsPerBatch);
        return plan;
    }

    // Deduplicate and collect every source first: a target may reuse a name that
    // another selected group is about to free.
    QStringList uniqueImages;
    QSet<QString> seen;
    for (const QString& path : imagePaths) {
        const QString absolute = QFileInfo(path).absoluteFilePath();
        const QString key = absolute.toCaseFolded();
        if (seen.contains(key))
            continue;
        seen.insert(key);
        uniqueImages.append(absolute);
    }

    if (uniqueImages.isEmpty()) {
        if (error)
            *error = QStringLiteral("No image was selected");
        return plan;
    }

    QSet<QString> planned;
    for (const QString& imagePath : uniqueImages) {
        const QFileInfo image(imagePath);
        if (!image.exists() || !image.isFile()) {
            if (error)
                *error = QStringLiteral("Image does not exist: %1")
                             .arg(QDir::toNativeSeparators(imagePath));
            return GroupPlan{plan.root, plan.operation, {}, {}};
        }
        const QStringList captions = captionFilesFor(imagePath);
        const QString caption = captions.isEmpty() ? QString() : captions.first();
        if (captions.size() > 1)
            plan.skipped.append(QStringLiteral("%1 has %2 captions; only %3 is moved")
                                    .arg(image.fileName())
                                    .arg(captions.size())
                                    .arg(QFileInfo(captions.first()).fileName()));

        GroupOperation group;
        QString buildError;
        if (!buildGroup(imagePath, caption, newBase, newSuffix,
                        image.absolutePath(), policy, &planned, &group,
                        &buildError)) {
            if (buildError.isEmpty())
                plan.skipped.append(QStringLiteral("%1 is already named that way")
                                        .arg(image.fileName()));
            else {
                if (error)
                    *error = buildError;
                return GroupPlan{plan.root, plan.operation, {}, {}};
            }
            continue;
        }
        plan.groups.append(group);
    }
    return plan;
}

GroupPlan DatasetGroupOps::planMove(const QString& root, const QVector<MoveRequest>& requests,
                                    ConflictPolicy policy, QString* error)
{
    GroupPlan plan;
    plan.root = normalizedPath(root);
    plan.operation = QStringLiteral("move");

    if (requests.size() > kMaxGroupsPerBatch) {
        if (error)
            *error = QStringLiteral("Only %1 groups can be moved at once")
                         .arg(kMaxGroupsPerBatch);
        return plan;
    }

    QSet<QString> seen;
    QVector<MoveRequest> unique;
    for (const MoveRequest& request : requests) {
        const QString absolute = QFileInfo(request.imagePath).absoluteFilePath();
        const QString key = absolute.toCaseFolded();
        if (seen.contains(key))
            continue;
        seen.insert(key);
        MoveRequest copy = request;
        copy.imagePath = absolute;
        unique.append(copy);
    }

    if (unique.isEmpty()) {
        if (error)
            *error = QStringLiteral("No image was selected");
        return plan;
    }

    QSet<QString> planned;
    for (const MoveRequest& request : unique) {
        const QFileInfo image(request.imagePath);
        if (!image.exists() || !image.isFile()) {
            if (error)
                *error = QStringLiteral("Image does not exist: %1")
                             .arg(QDir::toNativeSeparators(request.imagePath));
            return GroupPlan{plan.root, plan.operation, {}, {}};
        }
        const QFileInfo targetInfo(request.targetDir);
        if (!targetInfo.exists() || !targetInfo.isDir()) {
            if (error)
                *error = QStringLiteral("Target folder does not exist: %1")
                             .arg(QDir::toNativeSeparators(request.targetDir));
            return GroupPlan{plan.root, plan.operation, {}, {}};
        }
        const QString base = request.newBase.isEmpty() ? image.completeBaseName()
                                                        : request.newBase;
        QString validationError;
        if (!validateBaseName(base, &validationError)
            || !validateSuffix(request.newSuffix, &validationError)) {
            if (error)
                *error = validationError;
            return GroupPlan{plan.root, plan.operation, {}, {}};
        }

        const QStringList captions = captionFilesFor(request.imagePath);
        const QString caption = captions.isEmpty() ? QString() : captions.first();
        GroupOperation group;
        QString buildError;
        if (!buildGroup(request.imagePath, caption, base, request.newSuffix,
                        targetInfo.absoluteFilePath(), policy, &planned,
                        &group, &buildError)) {
            if (buildError.isEmpty())
                plan.skipped.append(QStringLiteral("%1 is already there")
                                        .arg(image.fileName()));
            else {
                if (error)
                    *error = buildError;
                return GroupPlan{plan.root, plan.operation, {}, {}};
            }
            continue;
        }
        plan.groups.append(group);
    }
    return plan;
}

bool DatasetGroupOps::renameFolder(const QString& folderPath, const QString& newName,
                                   QString* error)
{
    const QFileInfo folder(QDir::cleanPath(QDir::fromNativeSeparators(folderPath)));
    if (!folder.exists() || !folder.isDir()) {
        if (error)
            *error = QStringLiteral("Not a folder: %1")
                         .arg(QDir::toNativeSeparators(folder.filePath()));
        return false;
    }
    const QString cleanName = newName.trimmed();
    if (!validateBaseName(cleanName, error))
        return false;
    if (cleanName.compare(folder.fileName(), Qt::CaseSensitive) == 0) {
        if (error)
            *error = QStringLiteral("The name did not change.");
        return false;
    }

    const QString source = folder.absoluteFilePath();
    const QString target = joinPath(folder.absolutePath(), cleanName);
    if (!isCaseOnlyRename(source, target) && QFileInfo::exists(target)) {
        if (error)
            *error = QStringLiteral("A folder with that name already exists: %1")
                         .arg(QDir::toNativeSeparators(target));
        return false;
    }

    if (!QFile::rename(source, target)) {
        if (error)
            *error = QStringLiteral("Could not rename %1 to %2")
                         .arg(QDir::toNativeSeparators(source),
                              QDir::toNativeSeparators(target));
        return false;
    }
    if (!QDir(target).exists() || fileExistsExact(source)) {
        // Try to put it back before reporting: a half-renamed folder is worse
        // than no rename at all.
        QFile::rename(target, source);
        if (error)
            *error = QStringLiteral("Rename verification failed: %1")
                         .arg(QDir::toNativeSeparators(target));
        return false;
    }

    QJsonObject body;
    body.insert(QStringLiteral("from"), QDir::toNativeSeparators(source));
    body.insert(QStringLiteral("to"), QDir::toNativeSeparators(target));
    QString ignored;
    writeManifest(folder.absolutePath(), QStringLiteral("rename-folder"), body, nullptr,
                  &ignored);
    return true;
}

bool DatasetGroupOps::moveFileNoReplace(const QString& source, const QString& target,
                                        QString* error)
{
    const QFileInfo sourceInfo(source);
    if (!sourceInfo.exists() || !sourceInfo.isFile()) {
        if (error)
            *error = QStringLiteral("Source does not exist: %1")
                         .arg(QDir::toNativeSeparators(source));
        return false;
    }
    if (QFileInfo::exists(target) && !isCaseOnlyRename(source, target)) {
        if (error)
            *error = QStringLiteral("Target already exists: %1")
                         .arg(QDir::toNativeSeparators(target));
        return false;
    }
    const QDir targetDir(QFileInfo(target).absolutePath());
    if (!targetDir.exists()) {
        if (error)
            *error = QStringLiteral("Target folder does not exist: %1")
                         .arg(QDir::toNativeSeparators(targetDir.absolutePath()));
        return false;
    }

    const qint64 expectedSize = sourceInfo.size();
#ifdef Q_OS_WIN
    // MOVEFILE_COPY_ALLOWED handles a move between volumes; without
    // MOVEFILE_REPLACE_EXISTING it can never overwrite an existing file.
    if (!MoveFileExW(reinterpret_cast<LPCWSTR>(extendedPath(source).utf16()),
                     reinterpret_cast<LPCWSTR>(extendedPath(target).utf16()),
                     MOVEFILE_COPY_ALLOWED)) {
        const DWORD code = GetLastError();
        if (error) {
            QString text = QStringLiteral("Could not move %1 to %2: %3")
                               .arg(QDir::toNativeSeparators(source),
                                    QDir::toNativeSeparators(target), win32ErrorText(code));
            if (QFileInfo::exists(target)) {
                // MOVEFILE_COPY_ALLOWED may leave a partial copy when a
                // cross-volume copy fails. We never delete it here: telling the
                // user is safer than guessing that it is ours.
                text += QStringLiteral("\nA partial copy may remain at %1")
                            .arg(QDir::toNativeSeparators(target));
            }
            *error = text;
        }
        return false;
    }
#else
    if (!QFile::rename(source, target)) {
        if (error)
            *error = QStringLiteral("Could not move %1 to %2")
                         .arg(QDir::toNativeSeparators(source),
                              QDir::toNativeSeparators(target));
        return false;
    }
#endif

    const QFileInfo moved(target);
    if (!fileExistsExact(target) || fileExistsExact(source)
        || moved.size() != expectedSize) {
        if (error)
            *error = QStringLiteral("Verification failed after moving %1 (target %2)")
                         .arg(QDir::toNativeSeparators(source),
                              QDir::toNativeSeparators(target));
        return false;
    }
    return true;
}

bool DatasetGroupOps::copyGroupsTo(const QStringList& imagePaths, const QString& targetDir,
                                   QStringList* copiedImages, QStringList* skipped,
                                   QString* error)
{
    const QFileInfo targetInfo(QDir::cleanPath(QDir::fromNativeSeparators(targetDir)));
    if (!targetInfo.exists() || !targetInfo.isDir()) {
        if (error)
            *error = QStringLiteral("Target folder does not exist: %1")
                         .arg(QDir::toNativeSeparators(targetDir));
        return false;
    }

    QStringList unique;
    QSet<QString> seen;
    for (const QString& path : imagePaths) {
        const QString absolute = QFileInfo(path).absoluteFilePath();
        const QString key = absolute.toCaseFolded();
        if (seen.contains(key))
            continue;
        seen.insert(key);
        unique.append(absolute);
    }
    if (unique.isEmpty()) {
        if (error)
            *error = QStringLiteral("No image was selected");
        return false;
    }
    if (unique.size() > kMaxGroupsPerBatch) {
        if (error)
            *error = QStringLiteral("Only %1 groups can be copied at once")
                         .arg(kMaxGroupsPerBatch);
        return false;
    }

    QStringList copiedTargets;
    QStringList copiedFiles;
    QSet<QString> planned;
    const QString dir = targetInfo.absoluteFilePath();
    auto rollback = [&copiedFiles] {
        for (const QString& file : copiedFiles)
            if (QFileInfo::exists(file))
                QFile::remove(file);
    };

    for (const QString& imagePath : unique) {
        const QFileInfo image(imagePath);
        if (!image.exists() || !image.isFile()) {
            rollback();
            if (error)
                *error = QStringLiteral("Image does not exist: %1")
                             .arg(QDir::toNativeSeparators(imagePath));
            return false;
        }
        const QStringList captions = captionFilesFor(imagePath);
        if (captions.size() > 1 && skipped)
            skipped->append(QStringLiteral("%1 has %2 captions; only %3 is copied")
                                .arg(image.fileName())
                                .arg(captions.size())
                                .arg(QFileInfo(captions.first()).fileName()));
        const QString caption = captions.isEmpty() ? QString() : captions.first();
        const QString base = image.completeBaseName();
        const QString suffix = image.suffix();

        QString targetImage;
        QString targetCaption;
        for (int attempt = 0; attempt < 10000; ++attempt) {
            const QString candidate =
                attempt == 0 ? base : QStringLiteral("%1_%2").arg(base).arg(attempt);
            const QString candidateImage = joinPath(dir, withSuffix(candidate, suffix));
            const QString candidateCaption =
                caption.isEmpty() ? QString()
                                  : joinPath(dir, candidate + QStringLiteral(".txt"));
            if (!pathFits(candidateImage, nullptr))
                continue;
            if (!candidateCaption.isEmpty() && !pathFits(candidateCaption, nullptr))
                continue;
            if (planned.contains(QDir::cleanPath(candidateImage).toCaseFolded()))
                continue;
            if (!candidateCaption.isEmpty()
                && planned.contains(QDir::cleanPath(candidateCaption).toCaseFolded()))
                continue;
            if (QFileInfo::exists(candidateImage))
                continue;
            if (!candidateCaption.isEmpty() && QFileInfo::exists(candidateCaption))
                continue;
            targetImage = candidateImage;
            targetCaption = candidateCaption;
            break;
        }
        if (targetImage.isEmpty()) {
            rollback();
            if (error)
                *error = QStringLiteral("Could not find a free name for %1")
                             .arg(QDir::toNativeSeparators(imagePath));
            return false;
        }

        QString copyError;
        if (!copyFileVerified(imagePath, targetImage, &copyError)) {
            rollback();
            if (error)
                *error = copyError;
            return false;
        }
        copiedFiles.append(targetImage);
        planned.insert(QDir::cleanPath(targetImage).toCaseFolded());
        if (!targetCaption.isEmpty()) {
            if (!copyFileVerified(caption, targetCaption, &copyError)) {
                rollback();
                if (error)
                    *error = copyError;
                return false;
            }
            copiedFiles.append(targetCaption);
            planned.insert(QDir::cleanPath(targetCaption).toCaseFolded());
        }
        copiedTargets.append(targetImage);
    }

    if (copiedImages)
        *copiedImages = copiedTargets;
    return true;
}

bool DatasetGroupOps::copyFilesTo(const QStringList& filePaths, const QString& targetDir,
                                  QStringList* copiedFiles, QString* error)
{
    const QFileInfo targetInfo(QDir::cleanPath(QDir::fromNativeSeparators(targetDir)));
    if (!targetInfo.exists() || !targetInfo.isDir()) {
        if (error)
            *error = QStringLiteral("Target folder does not exist: %1")
                         .arg(QDir::toNativeSeparators(targetDir));
        return false;
    }

    QStringList unique;
    QSet<QString> seen;
    for (const QString& path : filePaths) {
        const QString absolute = QFileInfo(path).absoluteFilePath();
        const QString key = absolute.toCaseFolded();
        if (seen.contains(key))
            continue;
        seen.insert(key);
        unique.append(absolute);
    }
    if (unique.isEmpty())
        return true;
    if (unique.size() > kMaxGroupsPerBatch) {
        if (error)
            *error = QStringLiteral("Only %1 files can be copied at once")
                         .arg(kMaxGroupsPerBatch);
        return false;
    }

    QStringList written;
    QSet<QString> planned;
    const QString dir = targetInfo.absoluteFilePath();
    auto rollback = [&written] {
        for (const QString& file : written)
            if (QFileInfo::exists(file))
                QFile::remove(file);
    };

    for (const QString& filePath : unique) {
        const QFileInfo file(filePath);
        if (!file.exists() || !file.isFile()) {
            rollback();
            if (error)
                *error = QStringLiteral("File does not exist: %1")
                             .arg(QDir::toNativeSeparators(filePath));
            return false;
        }
        const QString base = file.completeBaseName();
        const QString suffix = file.suffix();
        QString target;
        for (int attempt = 0; attempt < 10000; ++attempt) {
            const QString candidate =
                attempt == 0 ? base : QStringLiteral("%1_%2").arg(base).arg(attempt);
            const QString candidatePath = joinPath(dir, withSuffix(candidate, suffix));
            if (!pathFits(candidatePath, nullptr))
                continue;
            if (planned.contains(QDir::cleanPath(candidatePath).toCaseFolded()))
                continue;
            if (QFileInfo::exists(candidatePath))
                continue;
            target = candidatePath;
            break;
        }
        if (target.isEmpty()) {
            rollback();
            if (error)
                *error = QStringLiteral("Could not find a free name for %1")
                             .arg(QDir::toNativeSeparators(filePath));
            return false;
        }
        QString copyError;
        if (!copyFileVerified(filePath, target, &copyError)) {
            rollback();
            if (error)
                *error = copyError;
            return false;
        }
        written.append(target);
        planned.insert(QDir::cleanPath(target).toCaseFolded());
    }

    if (copiedFiles)
        *copiedFiles = written;
    return true;
}

bool DatasetGroupOps::apply(const GroupPlan& plan, QJsonObject* manifest, QString* error)
{
    // Validate the whole plan before touching anything: a stale plan (a file
    // deleted in Explorer) must not half-run.
    QSet<QString> plannedTargets;
    for (const GroupOperation& group : plan.groups) {
        for (const FileMove& move : group.moves) {
            if (!QFileInfo::exists(move.source) || !QFileInfo(move.source).isFile()) {
                if (error)
                    *error = QStringLiteral("Source disappeared: %1")
                                 .arg(QDir::toNativeSeparators(move.source));
                return false;
            }
            if (QFileInfo::exists(move.target)
                && !isCaseOnlyRename(move.source, move.target)) {
                if (error)
                    *error = QStringLiteral("Target already exists: %1")
                                 .arg(QDir::toNativeSeparators(move.target));
                return false;
            }
            const QString targetKey = QDir::cleanPath(move.target).toCaseFolded();
            if (plannedTargets.contains(targetKey)) {
                if (error)
                    *error = QStringLiteral("Two files would be written to %1")
                                 .arg(QDir::toNativeSeparators(move.target));
                return false;
            }
            plannedTargets.insert(targetKey);
        }
    }

    QJsonObject body;
    body.insert(QStringLiteral("operation"), plan.operation);
    body.insert(QStringLiteral("started"),
                QDateTime::currentDateTime().toString(Qt::ISODate));
    QJsonArray groupsJson;
    QStringList failures;
    int movedCount = 0;

    for (const GroupOperation& group : plan.groups) {
        QJsonObject groupJson;
        groupJson.insert(QStringLiteral("image"),
                         relativeToRoot(plan.root, group.imagePath));
        if (!group.captionPath.isEmpty())
            groupJson.insert(QStringLiteral("caption"),
                             relativeToRoot(plan.root, group.captionPath));
        groupJson.insert(QStringLiteral("targetFolder"),
                         relativeToRoot(plan.root, group.targetDir));
        groupJson.insert(QStringLiteral("newBase"), group.newBase);
        groupJson.insert(QStringLiteral("newSuffix"), group.newSuffix);

        QJsonArray movesJson;
        QVector<FileMove> done;
        bool groupFailed = false;
        QString groupError;

        for (const FileMove& move : group.moves) {
            QJsonObject moveJson;
            moveJson.insert(QStringLiteral("source"),
                            relativeToRoot(plan.root, move.source));
            moveJson.insert(QStringLiteral("target"),
                            relativeToRoot(plan.root, move.target));
            QString moveError;
            if (!moveFileNoReplace(move.source, move.target, &moveError)) {
                moveJson.insert(QStringLiteral("ok"), false);
                moveJson.insert(QStringLiteral("error"), moveError);
                movesJson.append(moveJson);
                groupFailed = true;
                groupError = moveError;
                break;
            }
            done.append(move);
            moveJson.insert(QStringLiteral("ok"), true);
            movesJson.append(moveJson);
        }

        if (groupFailed) {
            QStringList rollbackFailures;
            for (int i = done.size() - 1; i >= 0; --i) {
                const FileMove& undo = done.at(i);
                QString rollbackError;
                if (!moveFileNoReplace(undo.target, undo.source, &rollbackError))
                    rollbackFailures.append(rollbackError);
            }
            groupJson.insert(QStringLiteral("ok"), false);
            groupJson.insert(QStringLiteral("rolledBack"), rollbackFailures.isEmpty());
            groupJson.insert(QStringLiteral("error"), groupError);
            if (!rollbackFailures.isEmpty())
                groupJson.insert(QStringLiteral("rollbackFailures"),
                                 QJsonArray::fromStringList(rollbackFailures));
            failures.append(groupError);
        } else {
            groupJson.insert(QStringLiteral("ok"), true);
            movedCount += done.size();
        }
        groupJson.insert(QStringLiteral("moves"), movesJson);
        groupsJson.append(groupJson);
    }

    body.insert(QStringLiteral("groups"), groupsJson);
    body.insert(QStringLiteral("movedFiles"), movedCount);
    if (!plan.skipped.isEmpty())
        body.insert(QStringLiteral("skipped"), QJsonArray::fromStringList(plan.skipped));
    if (manifest)
        *manifest = body;

    QString manifestPath;
    QString manifestError;
    if (!writeManifest(plan.root, plan.operation, body, &manifestPath, &manifestError)) {
        if (manifest)
            manifest->insert(QStringLiteral("manifestError"), manifestError);
    } else if (manifest) {
        manifest->insert(QStringLiteral("manifest"), manifestPath);
    }

    if (!failures.isEmpty()) {
        if (error)
            *error = failures.first();
        return false;
    }
    return true;
}

} // namespace datasetkit
