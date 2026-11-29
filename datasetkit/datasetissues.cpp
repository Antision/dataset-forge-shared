#include "datasetissues.h"

#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QMap>
#include <QSet>

namespace datasetkit {

namespace {

const char* const kIllegalChars = "<>:\"/\\|?*";

QString baseNameWithoutExtension(const QString& fileName)
{
    const int dot = fileName.lastIndexOf(QLatin1Char('.'));
    return dot > 0 ? fileName.left(dot) : fileName;
}

bool isReservedDeviceName(const QString& fileName)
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
    return names.contains(baseNameWithoutExtension(fileName).toUpper());
}

bool hasIllegalChars(const QString& fileName)
{
    for (const QChar ch : fileName) {
        if (ch.unicode() < 0x20)
            return true;
        if (QString::fromLatin1(kIllegalChars).contains(ch))
            return true;
    }
    return false;
}

QString stemKeyWithFolder(const DatasetEntry& entry)
{
    return folderKeyOf(entry.folder) + QLatin1Char('\x1f') + entry.stemKey;
}

QString folderOfEntry(const DatasetEntry& entry)
{
    return folderKeyOf(entry.folder);
}

QString shortenedList(const QStringList& paths, int maxItems = 12)
{
    QStringList shown;
    const int count = qMin(paths.size(), maxItems);
    for (int i = 0; i < count; ++i)
        shown.append(QDir::toNativeSeparators(paths.at(i)));
    if (paths.size() > count)
        shown.append(QStringLiteral("... and %1 more").arg(paths.size() - count));
    return shown.join(QStringLiteral(", "));
}

} // namespace

QString DatasetScanner::kindName(IssueKind kind)
{
    switch (kind) {
    case IssueKind::NonStandardImageExt:    return QStringLiteral("NonStandardImageExt");
    case IssueKind::SameStemSameFolder:     return QStringLiteral("SameStemSameFolder");
    case IssueKind::SameStemAcrossFolders:  return QStringLiteral("SameStemAcrossFolders");
    case IssueKind::OrphanCaption:          return QStringLiteral("OrphanCaption");
    case IssueKind::ImageWithoutCaption:    return QStringLiteral("ImageWithoutCaption");
    case IssueKind::EmptyCaption:           return QStringLiteral("EmptyCaption");
    case IssueKind::EmptyFile:              return QStringLiteral("EmptyFile");
    case IssueKind::CaptionCaseMismatch:    return QStringLiteral("CaptionCaseMismatch");
    case IssueKind::NameWithTrailingDotOrSpace:
        return QStringLiteral("NameWithTrailingDotOrSpace");
    case IssueKind::ReservedDeviceName:     return QStringLiteral("ReservedDeviceName");
    case IssueKind::IllegalChars:           return QStringLiteral("IllegalChars");
    case IssueKind::PathTooLong:            return QStringLiteral("PathTooLong");
    }
    return QStringLiteral("Unknown");
}

QString DatasetScanner::severityName(Severity severity)
{
    switch (severity) {
    case Severity::Info:    return QStringLiteral("info");
    case Severity::Warning: return QStringLiteral("warning");
    case Severity::Error:   return QStringLiteral("error");
    }
    return QStringLiteral("warning");
}

QVector<Issue> DatasetScanner::issues(const DatasetIndex& index)
{
    QVector<Issue> out;

    // -- per image -------------------------------------------------------------
    QHash<QString, QVector<const DatasetEntry*>> byFolderStem;
    QHash<QString, QVector<const DatasetEntry*>> byStem;
    QSet<QString> imageStems;

    for (const DatasetEntry& image : index.images()) {
        byFolderStem[stemKeyWithFolder(image)].append(&image);
        byStem[image.stemKey].append(&image);
        imageStems.insert(stemKeyWithFolder(image));

        const QFileInfo info(image.name);
        const QString suffix = info.suffix();

        if (suffix.compare(QLatin1String("txt"), Qt::CaseInsensitive) == 0)
            continue;

        if (isNonStandardJpegExtension(suffix)) {
            Issue issue;
            issue.kind = IssueKind::NonStandardImageExt;
            issue.severity = Severity::Warning;
            issue.paths = {image.path};
            if (hasJpegHeader(image.path)) {
                issue.detail = QStringLiteral("%1 is a JPEG with a non-standard extension")
                                   .arg(QDir::toNativeSeparators(image.path));
                issue.suggestedFix = QStringLiteral("Rename to .jpg");
                issue.autoFixable = true;
            } else {
                issue.detail = QStringLiteral("%1 has a non-standard extension but is not a JPEG")
                                   .arg(QDir::toNativeSeparators(image.path));
                issue.suggestedFix = QStringLiteral("Convert to a standard format");
                issue.autoFixable = false;
            }
            out.append(issue);
        }

        if (image.size == 0) {
            Issue issue;
            issue.kind = IssueKind::EmptyFile;
            issue.severity = Severity::Error;
            issue.paths = {image.path};
            issue.detail = QStringLiteral("%1 is 0 bytes")
                               .arg(QDir::toNativeSeparators(image.path));
            out.append(issue);
        }

        if (image.captionPath.isEmpty()) {
            Issue issue;
            issue.kind = IssueKind::ImageWithoutCaption;
            issue.severity = Severity::Warning;
            issue.paths = {image.path};
            issue.detail = QStringLiteral("%1 has no caption file")
                               .arg(QDir::toNativeSeparators(image.path));
            out.append(issue);
        } else if (image.captionEmpty) {
            Issue issue;
            issue.kind = IssueKind::EmptyCaption;
            issue.severity = Severity::Warning;
            issue.paths = {image.path, image.captionPath};
            issue.detail = QStringLiteral("%1 has an empty caption")
                               .arg(QDir::toNativeSeparators(image.path));
            out.append(issue);
        } else {
            const QFileInfo caption(image.captionPath);
            const QString imageBase = QFileInfo(image.name).completeBaseName();
            const QString captionBase = caption.completeBaseName();
            if (imageBase != captionBase) {
                Issue issue;
                issue.kind = IssueKind::CaptionCaseMismatch;
                issue.severity = Severity::Warning;
                issue.paths = {image.captionPath, image.path};
                issue.detail = QStringLiteral("%1 is paired with %2; the case differs")
                                   .arg(QDir::toNativeSeparators(image.captionPath),
                                        QDir::toNativeSeparators(image.path));
                issue.suggestedFix =
                    QStringLiteral("Rename the caption to %1.txt").arg(imageBase);
                issue.autoFixable = true;
                out.append(issue);
            }
        }

        if (image.name.endsWith(QLatin1Char('.')) || image.name.endsWith(QLatin1Char(' '))) {
            Issue issue;
            issue.kind = IssueKind::NameWithTrailingDotOrSpace;
            issue.severity = Severity::Error;
            issue.paths = {image.path};
            issue.detail = QStringLiteral("%1 ends with a dot or a space")
                               .arg(QDir::toNativeSeparators(image.path));
            issue.suggestedFix = QStringLiteral("Trim the trailing dot/space");
            issue.autoFixable = true;
            out.append(issue);
        }

        if (isReservedDeviceName(image.name)) {
            Issue issue;
            issue.kind = IssueKind::ReservedDeviceName;
            issue.severity = Severity::Error;
            issue.paths = {image.path};
            issue.detail = QStringLiteral("%1 uses a reserved device name")
                               .arg(QDir::toNativeSeparators(image.path));
            issue.suggestedFix = QStringLiteral("Rename with another base name");
            out.append(issue);
        }

        if (hasIllegalChars(image.name)) {
            Issue issue;
            issue.kind = IssueKind::IllegalChars;
            issue.severity = Severity::Error;
            issue.paths = {image.path};
            issue.detail = QStringLiteral("%1 contains characters Windows does not allow")
                               .arg(QDir::toNativeSeparators(image.path));
            issue.suggestedFix = QStringLiteral("Rename with legal characters");
            out.append(issue);
        }

        if (image.path.length() >= 260) {
            Issue issue;
            issue.kind = IssueKind::PathTooLong;
            issue.severity = Severity::Error;
            issue.paths = {image.path};
            issue.detail = QStringLiteral("%1 is %2 characters long")
                               .arg(QDir::toNativeSeparators(image.path))
                               .arg(image.path.length());
            issue.suggestedFix = QStringLiteral("Move the dataset closer to the drive root");
            out.append(issue);
        }
    }

    // -- same stem in one folder ----------------------------------------------
    for (auto it = byFolderStem.constBegin(); it != byFolderStem.constEnd(); ++it) {
        if (it.value().size() < 2)
            continue;
        Issue issue;
        issue.kind = IssueKind::SameStemSameFolder;
        issue.severity = Severity::Error;
        for (const DatasetEntry* entry : it.value())
            issue.paths.append(entry->path);
        issue.detail = QStringLiteral("%1 images share one caption stem: %2")
                           .arg(issue.paths.size())
                           .arg(shortenedList(issue.paths));
        issue.suggestedFix = QStringLiteral("Rename all but one to a unique base name");
        out.append(issue);
    }

    // -- same stem across folders ---------------------------------------------
    for (auto it = byStem.constBegin(); it != byStem.constEnd(); ++it) {
        QSet<QString> folders;
        for (const DatasetEntry* entry : it.value())
            folders.insert(folderOfEntry(*entry));
        if (folders.size() < 2)
            continue;
        Issue issue;
        issue.kind = IssueKind::SameStemAcrossFolders;
        issue.severity = Severity::Info;
        for (const DatasetEntry* entry : it.value())
            issue.paths.append(entry->path);
        issue.detail = QStringLiteral("Base name %1 appears in %2 folders")
                           .arg(QFileInfo(it.value().first()->name).completeBaseName())
                           .arg(folders.size());
        issue.suggestedFix = QStringLiteral("Keep the names if the folders are separate datasets");
        out.append(issue);
    }

    // -- captions --------------------------------------------------------------
    for (const DatasetEntry& caption : index.captions()) {
        const QString key = folderKeyOf(caption.folder) + QLatin1Char('\x1f')
                            + stemKeyOf(caption.name);
        if (!imageStems.contains(key)) {
            Issue issue;
            issue.kind = IssueKind::OrphanCaption;
            issue.severity = Severity::Warning;
            issue.paths = {caption.path};
            issue.detail = QStringLiteral("%1 has no image of the same base name")
                               .arg(QDir::toNativeSeparators(caption.path));
            issue.suggestedFix = QStringLiteral("Move it out of the dataset");
            out.append(issue);
        }

        if (caption.name.endsWith(QLatin1Char('.')) || caption.name.endsWith(QLatin1Char(' '))) {
            Issue issue;
            issue.kind = IssueKind::NameWithTrailingDotOrSpace;
            issue.severity = Severity::Error;
            issue.paths = {caption.path};
            issue.detail = QStringLiteral("%1 ends with a dot or a space")
                               .arg(QDir::toNativeSeparators(caption.path));
            issue.suggestedFix = QStringLiteral("Trim the trailing dot/space");
            issue.autoFixable = true;
            out.append(issue);
        }
        if (caption.path.length() >= 260) {
            Issue issue;
            issue.kind = IssueKind::PathTooLong;
            issue.severity = Severity::Error;
            issue.paths = {caption.path};
            issue.detail = QStringLiteral("%1 is %2 characters long")
                               .arg(QDir::toNativeSeparators(caption.path))
                               .arg(caption.path.length());
            issue.suggestedFix = QStringLiteral("Move the dataset closer to the drive root");
            out.append(issue);
        }
    }

    return out;
}

} // namespace datasetkit
