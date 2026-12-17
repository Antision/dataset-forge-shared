#include "dupmove.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>

namespace dupmove {
namespace {

QString uniqueInDir(const QString &dir, const QString &fileName)
{
    const QFileInfo fi(fileName);
    const QString base = fi.completeBaseName();
    const QString suffix = fi.suffix().isEmpty() ? QString()
                                                 : QLatin1Char('.') + fi.suffix();
    QString candidate = QDir(dir).filePath(fileName);
    if (!QFileInfo::exists(candidate))
        return candidate;

    for (int i = 1; i < 10000; ++i) {
        candidate = QDir(dir).filePath(QStringLiteral("%1_%2%3").arg(base).arg(i).arg(suffix));
        if (!QFileInfo::exists(candidate))
            return candidate;
    }
    return QString();
}

} // namespace

QString uniquePath(const QString &dir, const QString &fileName, const QSet<QString> &reserved)
{
    const QFileInfo fi(fileName);
    const QString base = fi.completeBaseName();
    const QString suffix = fi.suffix().isEmpty() ? QString()
                                                 : QLatin1Char('.') + fi.suffix();

    auto taken = [&](const QString &path) {
        return reserved.contains(QDir::cleanPath(path).toLower()) || QFileInfo::exists(path);
    };

    QString candidate = QDir(dir).filePath(fileName);
    if (!taken(candidate))
        return candidate;

    for (int i = 1; i < 10000; ++i) {
        candidate = QDir(dir).filePath(QStringLiteral("%1_%2%3").arg(base).arg(i).arg(suffix));
        if (!taken(candidate))
            return candidate;
    }
    return QString();
}

Result moveIntoDuplicate(const QString &filePath, const QString &duplicateDir)
{
    Result r;
    if (!QFileInfo(filePath).isFile()) {
        r.error = QStringLiteral("Source file does not exist: %1").arg(filePath);
        return r;
    }
    if (!QDir().mkpath(duplicateDir)) {
        r.error = QStringLiteral("Unable to create duplicate directory: %1").arg(duplicateDir);
        return r;
    }

    const QString target = uniquePath(duplicateDir, QFileInfo(filePath).fileName());
    if (target.isEmpty()) {
        r.error = QStringLiteral("Unable to generate non-conflicting filename for %1").arg(filePath);
        return r;
    }
    if (QFile::exists(target)) {
        r.error = QStringLiteral("The target already exists and overwrite is refused: %1").arg(target);
        return r;
    }
    if (!QFile::rename(filePath, target)) {
        r.error = QStringLiteral("Move failed: %1 -> %2").arg(filePath, target);
        return r;
    }

    r.ok = true;
    r.targetPath = target;
    return r;
}

Result restoreFromDuplicate(const QString &pathInDuplicate, const QString &originalPath)
{
    Result r;
    if (!QFileInfo(pathInDuplicate).isFile()) {
        r.error = QStringLiteral("File not found in duplicate: %1").arg(pathInDuplicate);
        return r;
    }

    const QFileInfo orig(originalPath);
    const QString dir = orig.absolutePath();
    if (!QDir().mkpath(dir)) {
        r.error = QStringLiteral("Unable to create directory: %1").arg(dir);
        return r;
    }
    // Restore the original name if it is available, otherwise _num (not overwritten)
    const QString target = uniquePath(dir, orig.fileName());
    if (target.isEmpty()) {
        r.error = QStringLiteral("Unable to generate non-conflicting filename for %1").arg(originalPath);
        return r;
    }
    if (!QFile::rename(pathInDuplicate, target)) {
        r.error = QStringLiteral("Recovery failed: %1 -> %2").arg(pathInDuplicate, target);
        return r;
    }

    r.ok = true;
    r.targetPath = target;
    return r;
}

} // namespace dupmove
