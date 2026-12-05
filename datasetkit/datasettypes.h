#ifndef DATASETTYPES_H
#define DATASETTYPES_H

/**
 * @file datasettypes.h
 * @brief The vocabulary of the dataset manager (DS-02): entries, extensions, paths.
 *
 * A "group" in this module is always **one image plus its same-stem caption**
 * (`<base>.txt`). Nothing else is ever part of a group: `.npz` files are not
 * scanned, not counted, not renamed and not moved (DS-13), and no other file
 * type is touched by a file operation.
 */

#include <QDateTime>
#include <QString>
#include <QStringList>

namespace datasetkit {

/// Extensions that the manager treats as "an image of the dataset", lower case,
/// without the dot. Includes the non-standard JPEG spellings, which are reported
/// as an issue (DS-02-1) instead of being silently accepted.
const QStringList& imageExtensions();

/// Extensions Windows understands but tools usually do not: reported and
/// fixable to `.jpg` after the file header proves it really is a JPEG.
bool isNonStandardJpegExtension(const QString& suffix);

/// True for any image extension, case insensitive, with or without the dot.
bool isImageExtension(const QString& suffixOrName);

/// True for a caption (.txt) name or suffix, case insensitive.
bool isCaptionExtension(const QString& suffixOrName);

/**
 * @brief Reads a bounded prefix of a text file for previews.
 *
 * Captions are usually short, but a damaged file can be huge: only `maxChars`
 * characters are decoded so the grid / viewer never pull the whole file in.
 */
QString readTextPrefix(const QString& path, int maxChars);

/// True when the file starts with FF D8 FF (JPEG SOI + APP marker).
bool hasJpegHeader(const QString& path);

/// `<dir>/<completeBaseName>.txt` of an image path.
QString captionPathFor(const QString& imagePath);

/// The part of a file name that pairs an image with its caption: the complete
/// base name (so `a.b.jpg` pairs with `a.b.txt`), case folded.
QString stemKeyOf(const QString& fileNameOrPath);

/// Folder key used to keep pairing inside one directory: relative path with
/// '/' separators, case folded.
QString folderKeyOf(const QString& relativeFolder);

/// Absolute path in Qt form ('/' separators, no trailing slash).
QString normalizedPath(const QString& path);

/**
 * @brief True when `target` is the same file as `source`, only spelled with a
 *        different case.
 *
 * Windows resolves both names to the same file, so "target exists" would be
 * true for a case-only rename; every conflict check in this module has to ask
 * this question before refusing the operation.
 */
bool isCaseOnlyRename(const QString& source, const QString& target);

/// True when that exact spelling exists (QFileInfo::exists() is case blind on
/// Windows and would still find `img.txt` after renaming it to `IMG.txt`).
bool fileExistsExact(const QString& path);

enum class EntryKind {
    Image,
    Caption,
    Other
};

/// One file found by DatasetIndex::scan().
struct DatasetEntry {
    QString path;        ///< absolute
    QString relPath;     ///< relative to the scanned root, '/' separators
    QString folder;      ///< relative folder, "" at the root
    QString name;        ///< file name incl. extension
    QString stemKey;     ///< see stemKeyOf()
    qint64 size = 0;
    QDateTime modified;
    EntryKind kind = EntryKind::Other;

    /// Only meaningful for images: the caption found on disk (actual case), if any.
    QString captionPath;
    bool captionEmpty = false;   ///< caption exists but contains no visible text

    bool hasCaption() const { return kind == EntryKind::Image && !captionPath.isEmpty(); }
    bool captionMissing() const { return kind == EntryKind::Image && captionPath.isEmpty(); }
};

/// One subfolder listed by a non-recursive scan.
struct DatasetFolder {
    QString path;      ///< absolute
    QString name;      ///< folder name only
    QString relPath;   ///< relative to the scanned root, '/' separators
};

/// The two extensions a group is made of; used by the fixer and the move dialog.
QString suffixOf(const QString& fileName);

} // namespace datasetkit

#endif // DATASETTYPES_H
