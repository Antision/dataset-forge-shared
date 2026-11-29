#ifndef DATASETISSUES_H
#define DATASETISSUES_H

/**
 * @file datasetissues.h
 * @brief The legality report of a scanned dataset (DS-02).
 *
 * `DatasetScanner::issues()` only *reports*. Nothing here writes, renames or
 * deletes; `DatasetFixer` turns the subset that is provably safe into a plan.
 * A dataset without npz support means every check below looks at images and
 * `<stem>.txt` only.
 */

#include "datasetindex.h"

#include <QVector>

namespace datasetkit {

enum class IssueKind {
    NonStandardImageExt,      ///< .jpe/.jfif/.jif/.jfi that really is a JPEG
    SameStemSameFolder,       ///< a.jpg + a.png in one folder (one caption, two images)
    SameStemAcrossFolders,    ///< a.jpg in several folders
    OrphanCaption,            ///< a.txt without any image of that stem
    ImageWithoutCaption,      ///< image with no .txt
    EmptyCaption,             ///< .txt exists but has no visible text
    EmptyFile,                ///< an image of 0 bytes
    CaptionCaseMismatch,      ///< IMG_1.jpg + img_1.txt
    NameWithTrailingDotOrSpace,
    ReservedDeviceName,       ///< CON, PRN, AUX, NUL, COM1..9, LPT1..9
    IllegalChars,
    PathTooLong               ///< >= 260 characters
};

enum class Severity {
    Info,
    Warning,
    Error
};

struct Issue {
    IssueKind kind = IssueKind::ImageWithoutCaption;
    Severity severity = Severity::Warning;
    QStringList paths;      ///< absolute paths the issue is about
    QString detail;         ///< one line, English, for the log
    QString suggestedFix;   ///< what the fixer would do, empty when there is no safe fix
    bool autoFixable = false;
};

class DatasetScanner
{
public:
    /// Every issue of the dataset, in a stable order (by kind, then path).
    static QVector<Issue> issues(const DatasetIndex& index);

    /// Human readable kind name (for logs, manifests and tests).
    static QString kindName(IssueKind kind);
    static QString severityName(Severity severity);
};

} // namespace datasetkit

#endif // DATASETISSUES_H
