#include "datasetgridmodel.h"

#include "datasetthumbnailcache.h"

#include <QDir>
#include <QFileInfo>
#include <QHash>

#include <algorithm>

namespace datasetkit {

DatasetGridModel::DatasetGridModel(QObject* parent)
    : QAbstractListModel(parent)
{
    m_collator.setNumericMode(true);
    m_collator.setCaseSensitivity(Qt::CaseInsensitive);
    m_collator.setIgnorePunctuation(false);
}

void DatasetGridModel::setIndex(const DatasetIndex* index)
{
    m_index = index;
    rebuild();
}

void DatasetGridModel::setThumbnailCache(DatasetThumbnailCache* cache)
{
    if (m_cache == cache)
        return;
    if (m_cache)
        disconnect(m_cache, nullptr, this, nullptr);
    m_cache = cache;
    if (m_cache) {
        connect(m_cache, &DatasetThumbnailCache::ready, this,
                [this](const QString& path, int size) {
                    if (size == m_thumbnailSize)
                        refreshPath(path);
                });
    }
}

void DatasetGridModel::setThumbnailSize(int pixels)
{
    pixels = qBound(64, pixels, 320);
    if (m_thumbnailSize == pixels)
        return;
    m_thumbnailSize = pixels;
    // The delegate's sizeHint depends on it; every row changes height.
    if (!m_rows.isEmpty())
        emit dataChanged(index(0, 0), index(m_rows.size() - 1, 0),
                         {Qt::SizeHintRole, Qt::DisplayRole});
}

void DatasetGridModel::setFilter(Filter filter)
{
    if (m_filter == filter)
        return;
    m_filter = filter;
    rebuild();
}

void DatasetGridModel::setSearch(const QString& text)
{
    const QString trimmed = text.trimmed();
    if (m_search == trimmed)
        return;
    m_search = trimmed;
    rebuild();
}

void DatasetGridModel::setSort(Sort sort)
{
    if (m_sort == sort)
        return;
    m_sort = sort;
    rebuild();
}

int DatasetGridModel::totalCount() const
{
    if (!m_index)
        return 0;
    return m_filter == CaptionOnlyFilter ? m_index->orphanCaptionCount()
                                         : m_index->imageCount();
}

bool DatasetGridModel::matchesFilter(const DatasetEntry& entry) const
{
    switch (m_filter) {
    case AllImages:
        return true;
    case NoCaptionFilter:
        // Missing and empty captions used to be two entries in the filter
        // combo; both mean "there is no caption text to show".
        return entry.captionPath.isEmpty() || entry.captionEmpty;
    case HasCaptionFilter:
        return entry.hasCaption() && !entry.captionEmpty;
    case CaptionOnlyFilter:
        return false;                      // this mode only lists caption files
    }
    return true;
}

bool DatasetGridModel::matchesCaptionFilter(const DatasetEntry& caption) const
{
    return m_filter == CaptionOnlyFilter && m_index
           && m_index->captionIsOrphan(caption);
}

bool DatasetGridModel::matchesSearch(const DatasetEntry& entry) const
{
    if (m_search.isEmpty())
        return true;
    return entry.name.contains(m_search, Qt::CaseInsensitive)
           || entry.relPath.contains(m_search, Qt::CaseInsensitive);
}

bool DatasetGridModel::lessThan(const DatasetEntry& a, const DatasetEntry& b) const
{
    switch (m_sort) {
    case SortByName: {
        const int byName = m_collator.compare(a.name, b.name);
        if (byName != 0)
            return byName < 0;
        return a.relPath.compare(b.relPath, Qt::CaseInsensitive) < 0;
    }
    case SortBySize:
        if (a.size != b.size)
            return a.size < b.size;
        return m_collator.compare(a.name, b.name) < 0;
    case SortByModified:
        if (a.modified != b.modified)
            return a.modified > b.modified;   // newest first
        return m_collator.compare(a.name, b.name) < 0;
    }
    return false;
}

QString DatasetGridModel::folderLabel(const QString& relativeFolder) const
{
    if (!relativeFolder.isEmpty())
        return relativeFolder;
    if (!m_index)
        return QStringLiteral(".");
    const QString rootName = QFileInfo(m_index->root()).fileName();
    // A drive root ("M:/") has no file name; show the drive path instead.
    return rootName.isEmpty() ? QDir::toNativeSeparators(m_index->root()) : rootName;
}

void DatasetGridModel::rebuild()
{
    beginResetModel();
    m_rows.clear();
    m_imageRows = 0;
    m_captionRows = 0;
    m_folderRows = 0;
    if (m_index) {
        const QVector<DatasetEntry>& images = m_index->images();
        QVector<int> visibleImages;
        visibleImages.reserve(images.size());
        for (int i = 0; i < images.size(); ++i) {
            const DatasetEntry& entry = images.at(i);
            if (matchesFilter(entry) && matchesSearch(entry))
                visibleImages.append(i);
        }
        std::stable_sort(visibleImages.begin(), visibleImages.end(),
                         [this](int lhs, int rhs) {
            return lessThan(*m_index->imageAt(lhs), *m_index->imageAt(rhs));
        });

        // "Caption only" is a separate list of orphan .txt files, not a second
        // filter on images: the two kinds of rows never mix in one rebuild.
        QVector<int> visibleCaptions;
        if (m_filter == CaptionOnlyFilter) {
            const QVector<DatasetEntry>& captions = m_index->captions();
            visibleCaptions.reserve(captions.size());
            for (int i = 0; i < captions.size(); ++i) {
                const DatasetEntry& caption = captions.at(i);
                if (matchesCaptionFilter(caption) && matchesSearch(caption))
                    visibleCaptions.append(i);
            }
            std::stable_sort(visibleCaptions.begin(), visibleCaptions.end(),
                             [this](int lhs, int rhs) {
                return lessThan(*m_index->captionAt(lhs), *m_index->captionAt(rhs));
            });
        }

        // One grouping rule for both kinds of file, so a caption-only view
        // keeps the same folder dividers as the picture view.
        auto appendGrouped = [this](const QVector<DatasetEntry>& all,
                                    const QVector<int>& visible, bool captions) {
            QHash<QString, QVector<int>> byFolder;
            QStringList order;
            for (int itemIndex : visible) {
                const QString folder = all.at(itemIndex).folder;
                if (!byFolder.contains(folder)) {
                    order.append(folder);
                    byFolder.insert(folder, {});
                }
                byFolder[folder].append(itemIndex);
            }
            std::stable_sort(order.begin(), order.end(), [this](const QString& a,
                                                                const QString& b) {
                return m_collator.compare(a, b) < 0;
            });
            // A single root-only group needs no divider; anything below the root
            // does, because that is exactly the information the flat grid lost.
            const bool withHeaders = order.size() > 1
                                     || (!order.isEmpty() && !order.first().isEmpty());
            for (const QString& folder : order) {
                if (withHeaders) {
                    Row header;
                    header.header = folderLabel(folder);
                    m_rows.append(header);
                }
                for (int itemIndex : byFolder.value(folder)) {
                    Row row;
                    if (captions)
                        row.captionIndex = itemIndex;
                    else
                        row.imageIndex = itemIndex;
                    m_rows.append(row);
                    if (captions)
                        ++m_captionRows;
                    else
                        ++m_imageRows;
                }
            }
        };

        if (!m_index->recursive()) {
            // Folder cards first, then the files that sit directly here.
            QVector<int> folders;
            const QVector<DatasetFolder>& all = m_index->folders();
            folders.reserve(all.size());
            for (int i = 0; i < all.size(); ++i)
                folders.append(i);
            std::stable_sort(folders.begin(), folders.end(), [this](int lhs, int rhs) {
                return m_collator.compare(m_index->folders().at(lhs).name,
                                          m_index->folders().at(rhs).name) < 0;
            });
            for (int folderIndex : folders) {
                Row row;
                row.folderIndex = folderIndex;
                m_rows.append(row);
                ++m_folderRows;
            }
            if (m_filter == CaptionOnlyFilter)
                appendGrouped(m_index->captions(), visibleCaptions, true);
            else
                appendGrouped(images, visibleImages, false);
        } else if (m_filter == CaptionOnlyFilter) {
            appendGrouped(m_index->captions(), visibleCaptions, true);
        } else {
            appendGrouped(images, visibleImages, false);
        }
    }
    endResetModel();
    emit countChanged(visibleCount(), totalCount());
}

void DatasetGridModel::refreshPath(const QString& path)
{
    if (!m_index)
        return;
    const int imageIndex = m_index->imageIndexForPath(path);
    const QString key = normalizedPath(path).toCaseFolded();
    int captionIndex = -1;
    for (int i = 0; i < m_index->captions().size(); ++i) {
        if (m_index->captions().at(i).path.toCaseFolded() == key) {
            captionIndex = i;
            break;
        }
    }
    if (imageIndex < 0 && captionIndex < 0)
        return;
    for (int row = 0; row < m_rows.size(); ++row) {
        const Row& candidate = m_rows.at(row);
        if ((imageIndex >= 0 && candidate.imageIndex == imageIndex)
            || (captionIndex >= 0 && candidate.captionIndex == captionIndex)) {
            emit dataChanged(index(row, 0), index(row, 0));
            return;
        }
    }
}

int DatasetGridModel::rowCount(const QModelIndex& parent) const
{
    if (parent.isValid())
        return 0;
    return m_rows.size();
}

int DatasetGridModel::imageIndexAt(int row) const
{
    if (row < 0 || row >= m_rows.size())
        return -1;
    return m_rows.at(row).imageIndex;
}

int DatasetGridModel::captionIndexAt(int row) const
{
    if (row < 0 || row >= m_rows.size())
        return -1;
    return m_rows.at(row).captionIndex;
}

const DatasetEntry* DatasetGridModel::captionAt(int row) const
{
    if (!m_index)
        return nullptr;
    return m_index->captionAt(captionIndexAt(row));
}

int DatasetGridModel::folderIndexAt(int row) const
{
    if (row < 0 || row >= m_rows.size())
        return -1;
    return m_rows.at(row).folderIndex;
}

bool DatasetGridModel::isHeaderRow(int row) const
{
    return row >= 0 && row < m_rows.size() && m_rows.at(row).isHeader();
}

const DatasetEntry* DatasetGridModel::entryAt(int row) const
{
    if (!m_index)
        return nullptr;
    return m_index->imageAt(imageIndexAt(row));
}

const DatasetFolder* DatasetGridModel::folderAt(int row) const
{
    if (!m_index)
        return nullptr;
    const int folderIndex = folderIndexAt(row);
    if (folderIndex < 0 || folderIndex >= m_index->folders().size())
        return nullptr;
    return &m_index->folders().at(folderIndex);
}

int DatasetGridModel::rowForPath(const QString& path) const
{
    const int imageIndex = m_index ? m_index->imageIndexForPath(path) : -1;
    if (imageIndex < 0)
        return -1;
    for (int row = 0; row < m_rows.size(); ++row)
        if (m_rows.at(row).imageIndex == imageIndex)
            return row;
    return -1;
}

int DatasetGridModel::rowForCaption(const QString& path) const
{
    if (!m_index)
        return -1;
    const QString key = normalizedPath(path).toCaseFolded();
    int captionIndex = -1;
    for (int i = 0; i < m_index->captions().size(); ++i) {
        if (m_index->captions().at(i).path.toCaseFolded() == key) {
            captionIndex = i;
            break;
        }
    }
    if (captionIndex < 0)
        return -1;
    for (int row = 0; row < m_rows.size(); ++row)
        if (m_rows.at(row).captionIndex == captionIndex)
            return row;
    return -1;
}

int DatasetGridModel::rowForFolder(const QString& path) const
{
    if (!m_index)
        return -1;
    const QString key = normalizedPath(path).toCaseFolded();
    for (int row = 0; row < m_rows.size(); ++row) {
        const DatasetFolder* folder = folderAt(row);
        if (folder && normalizedPath(folder->path).toCaseFolded() == key)
            return row;
    }
    return -1;
}

QModelIndex DatasetGridModel::indexForPath(const QString& path) const
{
    const int row = rowForPath(path);
    return row >= 0 ? index(row, 0) : QModelIndex();
}

QModelIndex DatasetGridModel::indexForCaption(const QString& path) const
{
    const int row = rowForCaption(path);
    return row >= 0 ? index(row, 0) : QModelIndex();
}

QModelIndex DatasetGridModel::indexForFolder(const QString& path) const
{
    const int row = rowForFolder(path);
    return row >= 0 ? index(row, 0) : QModelIndex();
}

QVariant DatasetGridModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_rows.size())
        return QVariant();
    const Row& row = m_rows.at(index.row());

    if (row.isHeader()) {
        switch (role) {
        case Qt::DisplayRole:
        case FolderHeaderTextRole:
            return row.header;
        case FolderHeaderRole:
            return true;
        default:
            return QVariant();
        }
    }

    if (const DatasetFolder* folder = folderAt(index.row())) {
        switch (role) {
        case Qt::DisplayRole:
            return folder->name;
        case Qt::ToolTipRole:
            return QDir::toNativeSeparators(folder->path);
        case FolderRole:
            return true;
        case FolderIndexRole:
            return row.folderIndex;
        case FolderPathRole:
            return folder->path;
        case RelativePathRole:
            return folder->relPath;
        default:
            return QVariant();
        }
    }

    if (const DatasetEntry* caption = captionAt(index.row())) {
        switch (role) {
        case Qt::DisplayRole:
            return caption->name;
        case Qt::ToolTipRole:
            return QDir::toNativeSeparators(caption->relPath);
        case CaptionIndexRole:
            return row.captionIndex;
        case RelativePathRole:
            return caption->relPath;
        case CaptionStateRole:
            return CaptionOnly;
        default:
            return QVariant();
        }
    }

    const DatasetEntry* entry = entryAt(index.row());
    if (!entry)
        return QVariant();

    switch (role) {
    case Qt::DisplayRole:
        return entry->name;
    case Qt::ToolTipRole:
        return QDir::toNativeSeparators(entry->relPath);
    case ImageIndexRole:
        return row.imageIndex;
    case RelativePathRole:
        return entry->relPath;
    case CaptionStateRole:
        if (entry->captionPath.isEmpty())
            return CaptionMissing;
        if (entry->captionEmpty)
            return CaptionEmpty;
        return CaptionPresent;
    default:
        return QVariant();
    }
}

Qt::ItemFlags DatasetGridModel::flags(const QModelIndex& index) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_rows.size())
        return Qt::NoItemFlags;
    if (m_rows.at(index.row()).isHeader())
        return Qt::NoItemFlags;          // a divider is not a row you can click
    return QAbstractListModel::flags(index);
}

} // namespace datasetkit
