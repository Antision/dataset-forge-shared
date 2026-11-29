#include "datasetfixer.h"

#include "datasetmanifest.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>

namespace datasetkit {

namespace {

QString relativeToRoot(const QString& root, const QString& path)
{
    QString rel = QDir(root).relativeFilePath(path);
    return QDir::fromNativeSeparators(rel);
}

QString trimmedTrailingName(const QString& fileName)
{
    QString trimmed = fileName;
    while (!trimmed.isEmpty()
           && (trimmed.endsWith(QLatin1Char('.')) || trimmed.endsWith(QLatin1Char(' ')))) {
        trimmed.chop(1);
    }
    if (trimmed.isEmpty())
        return QString();

    // Keep the extension when the trailing characters were part of it ("a.jpg ").
    if (!trimmed.contains(QLatin1Char('.'))) {
        QString suffix = QFileInfo(fileName).suffix();
        while (!suffix.isEmpty()
               && (suffix.endsWith(QLatin1Char('.')) || suffix.endsWith(QLatin1Char(' ')))) {
            suffix.chop(1);
        }
        if (!suffix.isEmpty())
            trimmed += QLatin1Char('.') + suffix;
    }
    return trimmed;
}

bool targetIsFree(const QString& source, const QString& target,
                  QSet<QString>* plannedTargets)
{
    if (QFileInfo::exists(target) && !isCaseOnlyRename(source, target))
        return false;
    const QString key = QDir::cleanPath(target).toCaseFolded();
    if (plannedTargets->contains(key))
        return false;
    plannedTargets->insert(key);
    return true;
}

bool sameDirectory(const QString& a, const QString& b)
{
    return QFileInfo(a).absolutePath().compare(QFileInfo(b).absolutePath(),
                                               Qt::CaseInsensitive) == 0;
}

} // namespace

FixPlan DatasetFixer::plan(const DatasetIndex& index, const QVector<Issue>& issues)
{
    FixPlan plan;
    plan.root = index.root();

    QSet<QString> plannedTargets;

    for (const Issue& issue : issues) {
        if (!issue.autoFixable || issue.paths.isEmpty())
            continue;

        switch (issue.kind) {
        case IssueKind::NonStandardImageExt: {
            const QFileInfo source(issue.paths.first());
            const QString target = source.absolutePath() + QLatin1Char('/')
                                   + source.completeBaseName() + QStringLiteral(".jpg");
            if (!targetIsFree(source.absoluteFilePath(), target, &plannedTargets)) {
                plan.skipped.append(QStringLiteral("%1: target already exists")
                                        .arg(QDir::toNativeSeparators(target)));
                continue;
            }
            plan.actions.append({issue.kind, source.absoluteFilePath(), target});
            break;
        }
        case IssueKind::CaptionCaseMismatch: {
            // paths = {caption, image}
            if (issue.paths.size() < 2)
                continue;
            const QFileInfo caption(issue.paths.first());
            const QFileInfo image(issue.paths.at(1));
            const QString target = caption.absolutePath() + QLatin1Char('/')
                                   + image.completeBaseName() + QStringLiteral(".txt");
            if (!targetIsFree(caption.absoluteFilePath(), target, &plannedTargets)) {
                plan.skipped.append(QStringLiteral("%1: target already exists")
                                        .arg(QDir::toNativeSeparators(target)));
                continue;
            }
            plan.actions.append({issue.kind, caption.absoluteFilePath(), target});
            break;
        }
        case IssueKind::NameWithTrailingDotOrSpace: {
            const QFileInfo source(issue.paths.first());
            const QString targetName = trimmedTrailingName(source.fileName());
            if (targetName.isEmpty()) {
                plan.skipped.append(QStringLiteral("%1: nothing left after trimming")
                                        .arg(QDir::toNativeSeparators(source.absoluteFilePath())));
                continue;
            }
            if (isImageExtension(source.suffix()) && !targetName.contains(QLatin1Char('.'))) {
                plan.skipped.append(QStringLiteral("%1: trimming would drop the extension")
                                        .arg(QDir::toNativeSeparators(source.absoluteFilePath())));
                continue;
            }
            const QString target = source.absolutePath() + QLatin1Char('/') + targetName;
            if (!targetIsFree(source.absoluteFilePath(), target, &plannedTargets)) {
                plan.skipped.append(QStringLiteral("%1: target already exists")
                                        .arg(QDir::toNativeSeparators(target)));
                continue;
            }
            plan.actions.append({issue.kind, source.absoluteFilePath(), target});
            break;
        }
        default:
            break;
        }
    }

    return plan;
}

bool DatasetFixer::renameFile(const QString& source, const QString& target, QString* error)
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
    if (!QFile::rename(source, target)) {
        if (error)
            *error = QStringLiteral("Could not rename %1 to %2")
                         .arg(QDir::toNativeSeparators(source),
                              QDir::toNativeSeparators(target));
        return false;
    }
    if (!fileExistsExact(target) || fileExistsExact(source)) {
        if (error)
            *error = QStringLiteral("Rename verification failed for %1")
                         .arg(QDir::toNativeSeparators(target));
        return false;
    }
    return true;
}

bool DatasetFixer::apply(const FixPlan& plan, bool dryRun, QJsonObject* manifest,
                         QString* error)
{
    QSet<QString> seenSources;
    for (const FixAction& action : plan.actions) {
        if (action.source.isEmpty() || action.target.isEmpty()) {
            if (error)
                *error = QStringLiteral("Fix plan contains an empty path");
            return false;
        }
        if (!QFileInfo::exists(action.source) || !QFileInfo(action.source).isFile()) {
            if (error)
                *error = QStringLiteral("Source does not exist: %1")
                             .arg(QDir::toNativeSeparators(action.source));
            return false;
        }
        if (QFileInfo::exists(action.target)
            && !isCaseOnlyRename(action.source, action.target)) {
            if (error)
                *error = QStringLiteral("Target already exists: %1")
                             .arg(QDir::toNativeSeparators(action.target));
            return false;
        }
        if (!sameDirectory(action.source, action.target)) {
            if (error)
                *error = QStringLiteral("Auto fixes only rename inside one folder: %1")
                             .arg(QDir::toNativeSeparators(action.source));
            return false;
        }
        const QString key = action.source.toCaseFolded();
        if (seenSources.contains(key)) {
            if (error)
                *error = QStringLiteral("Two fixes target the same file: %1")
                             .arg(QDir::toNativeSeparators(action.source));
            return false;
        }
        seenSources.insert(key);
    }

    QJsonObject body;
    body.insert(QStringLiteral("dryRun"), dryRun);
    body.insert(QStringLiteral("started"),
                QDateTime::currentDateTime().toString(Qt::ISODate));
    QJsonArray actions;
    QVector<FixAction> done;

    for (const FixAction& action : plan.actions) {
        QJsonObject item;
        item.insert(QStringLiteral("kind"), DatasetScanner::kindName(action.kind));
        item.insert(QStringLiteral("source"), relativeToRoot(plan.root, action.source));
        item.insert(QStringLiteral("target"), relativeToRoot(plan.root, action.target));
        if (!dryRun) {
            QString renameError;
            if (!renameFile(action.source, action.target, &renameError)) {
                // Roll back everything this plan already did: a half-applied fix
                // plan is harder to reason about than "it did not run".
                QStringList rollbackFailures;
                for (int i = done.size() - 1; i >= 0; --i) {
                    const FixAction& undo = done.at(i);
                    QString undoError;
                    if (!renameFile(undo.target, undo.source, &undoError))
                        rollbackFailures.append(undoError);
                }
                item.insert(QStringLiteral("ok"), false);
                item.insert(QStringLiteral("error"), renameError);
                actions.append(item);
                body.insert(QStringLiteral("actions"), actions);
                body.insert(QStringLiteral("rolledBack"), !done.isEmpty());
                if (!rollbackFailures.isEmpty())
                    body.insert(QStringLiteral("rollbackFailures"),
                                QJsonArray::fromStringList(rollbackFailures));
                if (manifest)
                    *manifest = body;
                if (!rollbackFailures.isEmpty() && error)
                    *error = renameError + QStringLiteral("\nRollback failed: ")
                             + rollbackFailures.join(QStringLiteral("; "));
                else if (error)
                    *error = renameError;
                return false;
            }
            done.append(action);
        }
        item.insert(QStringLiteral("ok"), true);
        actions.append(item);
    }

    body.insert(QStringLiteral("actions"), actions);
    if (!plan.skipped.isEmpty())
        body.insert(QStringLiteral("skipped"), QJsonArray::fromStringList(plan.skipped));
    if (manifest)
        *manifest = body;

    if (!dryRun) {
        QString manifestPath;
        QString manifestError;
        if (!writeManifest(plan.root, QStringLiteral("fix"), body, &manifestPath,
                           &manifestError)) {
            // The renames are done and verified; a missing audit file must not
            // turn that into "failed". The caller can log the warning.
            if (manifest)
                manifest->insert(QStringLiteral("manifestError"), manifestError);
        } else if (manifest) {
            manifest->insert(QStringLiteral("manifest"), manifestPath);
        }
    }
    return true;
}

} // namespace datasetkit
