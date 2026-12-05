#include "datasetindex.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSet>

#ifdef Q_OS_WIN
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

namespace datasetkit {

namespace {

constexpr int kMaxScanDepth = 64;

bool isReparsePoint(const QString& path)
{
#ifdef Q_OS_WIN
    const QString native = QDir::toNativeSeparators(path);
    const DWORD attributes = GetFileAttributesW(reinterpret_cast<LPCWSTR>(native.utf16()));
    return attributes != INVALID_FILE_ATTRIBUTES
           && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
    Q_UNUSED(path);
    return false;
#endif
}

bool shouldSkipDirectory(const QFileInfo& info)
{
    const QString name = info.fileName();
    if (name.startsWith(QLatin1Char('.')))
        return true;                       // .git, .dataset_forge, hidden folders
    if (name.compare(QStringLiteral("__pycache__"), Qt::CaseInsensitive) == 0)
        return true;
    return isReparsePoint(info.absoluteFilePath());
}

QString stemMapKey(const QString& folderKey, const QString& stemKey)
{
    return folderKey + QLatin1Char('\x1f') + stemKey;
}

} // namespace

bool DatasetIndex::captionTextIsEmpty(const QString& captionPath)
{
    QFile file(captionPath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return false;                      // unreadable is not "empty": never auto-fix it
    // Captions are short; reading a bounded prefix is enough to decide whether
    // anything visible is in there and keeps a damaged multi-megabyte .txt from
    // being pulled into memory during a scan.
    const QByteArray head = file.read(64 * 1024);
    return QString::fromUtf8(head).trimmed().isEmpty();
}

void DatasetIndex::clear()
{
    m_root.clear();
    m_folders.clear();
    m_entries.clear();
    m_images.clear();
    m_captions.clear();
    m_captionByStem.clear();
    m_imageByStem.clear();
    m_imageByPath.clear();
}

bool DatasetIndex::scan(const QString& root, bool recursive, QString* error)
{
    // Copy first: callers pass index.root(), and clear() below empties it.
    const QString requestedRoot = normalizedPath(root);
    clear();

    const QFileInfo rootInfo(requestedRoot);
    if (!rootInfo.exists() || !rootInfo.isDir()) {
        if (error)
            *error = QStringLiteral("Not a directory: %1").arg(root);
        return false;
    }

    m_root = rootInfo.absoluteFilePath();
    m_recursive = recursive;
    QString scanError;
    scanDirectory(m_root, QString(), nullptr, &scanError, 0);
    pairCaptions();

    if (error)
        *error = scanError;
    return true;
}

void DatasetIndex::scanDirectory(const QString& dir, const QString& relFolder,
                                 QHash<QString, int>* dirSeen, QString* error,
                                 int depth)
{
    Q_UNUSED(dirSeen);
    if (depth > kMaxScanDepth) {
        if (error && error->isEmpty())
            *error = QStringLiteral("Directory nesting is too deep at %1").arg(dir);
        return;
    }

    QDir directory(dir);
    if (!directory.exists()) {
        if (error && error->isEmpty())
            *error = QStringLiteral("Cannot read directory: %1").arg(dir);
        return;
    }

    const QFileInfoList infos =
        directory.entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot,
                                QDir::Name | QDir::DirsFirst | QDir::IgnoreCase);

    for (const QFileInfo& info : infos) {
        if (info.isDir()) {
            if (shouldSkipDirectory(info))
                continue;
            const QString childRel = relFolder.isEmpty()
                                         ? info.fileName()
                                         : relFolder + QLatin1Char('/') + info.fileName();
            if (depth == 0 && !m_recursive) {
                // Non-recursive: the subfolder itself is the content.
                DatasetFolder folder;
                folder.path = info.absoluteFilePath();
                folder.name = info.fileName();
                folder.relPath = childRel;
                m_folders.append(folder);
                continue;
            }
            scanDirectory(info.absoluteFilePath(), childRel, dirSeen, error, depth + 1);
            continue;
        }

        if (info.isSymLink())
            continue;

        const QString suffix = info.suffix();
        DatasetEntry entry;
        entry.path = info.absoluteFilePath();
        entry.relPath = relFolder.isEmpty()
                            ? info.fileName()
                            : relFolder + QLatin1Char('/') + info.fileName();
        entry.folder = relFolder;
        entry.name = info.fileName();
        entry.size = info.size();
        entry.modified = info.lastModified();
        entry.stemKey = stemKeyOf(entry.name);

        if (suffix.compare(QStringLiteral("txt"), Qt::CaseInsensitive) == 0) {
            entry.kind = EntryKind::Caption;
            const int captionIndex = m_captions.size();
            m_captions.append(entry);
            const QString key = stemMapKey(folderKeyOf(relFolder), entry.stemKey);
            if (!m_captionByStem.contains(key))
                m_captionByStem.insert(key, captionIndex);
        } else if (isImageExtension(suffix)) {
            entry.kind = EntryKind::Image;
            const int imageIndex = m_images.size();
            m_images.append(entry);
            const QString key = stemMapKey(folderKeyOf(relFolder), entry.stemKey);
            if (!m_imageByStem.contains(key))
                m_imageByStem.insert(key, imageIndex);
            m_imageByPath.insert(entry.path.toCaseFolded(), imageIndex);
        } else {
            // Deliberately not stored: .npz and every other file type are outside
            // this module. Nothing downstream can report, move or delete them.
            continue;
        }
        m_entries.append(entry);
    }
}

void DatasetIndex::pairCaptions()
{
    // One caption file can only be owned by one image. When two images share a
    // stem (a.jpg + a.png) the first one owns it and the other is reported as
    // missing a caption - the SameStemSameFolder issue is what tells the user
    // the pair is ambiguous.
    QSet<int> usedCaptions;
    for (int i = 0; i < m_images.size(); ++i) {
        DatasetEntry& image = m_images[i];
        const QString key = stemMapKey(folderKeyOf(image.folder), image.stemKey);
        const auto it = m_captionByStem.constFind(key);
        if (it == m_captionByStem.constEnd())
            continue;
        if (usedCaptions.contains(it.value()))
            continue;
        usedCaptions.insert(it.value());
        const DatasetEntry& caption = m_captions.at(it.value());
        image.captionPath = caption.path;
        image.captionEmpty = caption.size == 0 || captionTextIsEmpty(caption.path);
    }
}

int DatasetIndex::missingCaptionCount() const
{
    int count = 0;
    for (const DatasetEntry& image : m_images)
        if (image.captionPath.isEmpty())
            ++count;
    return count;
}

int DatasetIndex::emptyCaptionCount() const
{
    int count = 0;
    for (const DatasetEntry& image : m_images)
        if (image.hasCaption() && image.captionEmpty)
            ++count;
    return count;
}

const DatasetEntry* DatasetIndex::captionAt(int index) const
{
    if (index < 0 || index >= m_captions.size())
        return nullptr;
    return &m_captions.at(index);
}

bool DatasetIndex::captionIsOrphan(const DatasetEntry& caption) const
{
    return caption.kind == EntryKind::Caption
           && imageForCaption(caption.path) == nullptr;
}

int DatasetIndex::orphanCaptionCount() const
{
    int count = 0;
    for (const DatasetEntry& caption : m_captions)
        if (captionIsOrphan(caption))
            ++count;
    return count;
}

const DatasetEntry* DatasetIndex::imageAt(int index) const
{
    if (index < 0 || index >= m_images.size())
        return nullptr;
    return &m_images.at(index);
}

int DatasetIndex::imageIndexForPath(const QString& path) const
{
    return m_imageByPath.value(normalizedPath(path).toCaseFolded(), -1);
}

const DatasetEntry* DatasetIndex::captionFor(const DatasetEntry& image) const
{
    if (image.captionPath.isEmpty())
        return nullptr;
    const QString key = normalizedPath(image.captionPath).toCaseFolded();
    for (const DatasetEntry& caption : m_captions)
        if (caption.path.toCaseFolded() == key)
            return &caption;
    return nullptr;
}

QStringList DatasetIndex::captionPathsForImage(const QString& imagePath) const
{
    QStringList out;
    const QFileInfo image(imagePath);
    const QString base = image.completeBaseName();
    const QDir dir(image.absolutePath());
    const QFileInfoList files =
        dir.entryInfoList(QDir::Files | QDir::NoDotAndDotDot, QDir::Name);
    for (const QFileInfo& file : files) {
        if (file.suffix().compare(QStringLiteral("txt"), Qt::CaseInsensitive) != 0)
            continue;
        if (file.completeBaseName().compare(base, Qt::CaseInsensitive) == 0)
            out.append(file.absoluteFilePath());
    }
    return out;
}

const DatasetEntry* DatasetIndex::imageForCaption(const QString& captionPath) const
{
    const QFileInfo caption(captionPath);
    QString relFolder = QDir(m_root).relativeFilePath(caption.absolutePath());
    if (relFolder == QLatin1String("."))
        relFolder.clear();
    const QString key = stemMapKey(folderKeyOf(relFolder), stemKeyOf(caption.fileName()));
    const auto it = m_imageByStem.constFind(key);
    if (it == m_imageByStem.constEnd())
        return nullptr;
    return &m_images.at(it.value());
}

bool DatasetIndex::hasImageStem(const QString& folderKey, const QString& stemKey) const
{
    return m_imageByStem.contains(stemMapKey(folderKey, stemKey));
}

} // namespace datasetkit
