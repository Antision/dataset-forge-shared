#ifndef DATASETGRIDMODEL_H
#define DATASETGRIDMODEL_H

/**
 * @file datasetgridmodel.h
 * @brief The grid's rows: filter, search and sort over a DatasetIndex (DS-03).
 *
 * The model never owns the index: the browser keeps it alive and replaces the
 * whole model content after a rescan.
 *
 * Two kinds of "not a picture" rows exist:
 *  - **folder header** (recursive scan): a full-width divider drawn between the
 *    pictures of one folder and the next, carrying the relative folder path in
 *    the middle of the line. Without it the flattened grid gave no hint at all
 *    about where an image came from;
 *  - **folder card** (non-recursive scan): the subfolder itself is a clickable
 *    row, so the tree can be walked one level at a time.
 */

#include "datasetindex.h"

#include <QAbstractListModel>
#include <QCollator>
#include <QVector>

namespace datasetkit {

class DatasetThumbnailCache;

class DatasetGridModel : public QAbstractListModel
{
    Q_OBJECT
public:
    enum Filter {
        AllImages,
        MissingCaptionFilter,
        EmptyCaptionFilter,
        HasCaptionFilter
    };
    enum Sort {
        SortByName,
        SortBySize,
        SortByModified
    };
    enum CaptionState {
        CaptionPresent = 0,
        CaptionMissing = 1,
        CaptionEmpty = 2
    };
    enum Roles {
        ImageIndexRole = Qt::UserRole + 1,
        CaptionStateRole,
        RelativePathRole,
        /// True for the full-width divider between two folders.
        FolderHeaderRole,
        /// Text of that divider (relative folder path).
        FolderHeaderTextRole,
        /// True for a subfolder card of the non-recursive mode.
        FolderRole,
        FolderIndexRole,
        FolderPathRole
    };

    explicit DatasetGridModel(QObject* parent = nullptr);

    /// Installs the index (not owned) and rebuilds the visible rows.
    void setIndex(const DatasetIndex* index);
    void setThumbnailCache(DatasetThumbnailCache* cache);
    void setThumbnailSize(int pixels);
    int thumbnailSize() const { return m_thumbnailSize; }

    void setFilter(Filter filter);
    void setSearch(const QString& text);
    void setSort(Sort sort);
    Filter filter() const { return m_filter; }
    Sort sort() const { return m_sort; }

    /// Re-applies filter/search/sort and resets the view.
    void rebuild();
    /// Repaints one row (after a thumbnail arrived, a caption was saved, ...).
    void refreshPath(const QString& path);

    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    Qt::ItemFlags flags(const QModelIndex& index) const override;

    /// Entry shown at `row`, or nullptr (headers and folder cards).
    const DatasetEntry* entryAt(int row) const;
    /// Subfolder shown at `row`, or nullptr.
    const DatasetFolder* folderAt(int row) const;
    int imageIndexAt(int row) const;
    int folderIndexAt(int row) const;
    bool isHeaderRow(int row) const;
    int rowForPath(const QString& path) const;
    int rowForFolder(const QString& path) const;
    QModelIndex indexForPath(const QString& path) const;
    QModelIndex indexForFolder(const QString& path) const;
    /// Image rows only (headers / folder cards excluded).
    int visibleCount() const { return m_imageRows; }
    int folderCount() const { return m_folderRows; }
    int totalCount() const;

signals:
    void countChanged(int visible, int total);

private:
    struct Row {
        int imageIndex = -1;
        int folderIndex = -1;
        QString header;
        bool isHeader() const { return imageIndex < 0 && folderIndex < 0; }
    };

    bool matchesFilter(const DatasetEntry& entry) const;
    bool matchesSearch(const DatasetEntry& entry) const;
    bool lessThan(const DatasetEntry& a, const DatasetEntry& b) const;
    QString folderLabel(const QString& relativeFolder) const;

    const DatasetIndex* m_index = nullptr;
    DatasetThumbnailCache* m_cache = nullptr;
    QVector<Row> m_rows;
    Filter m_filter = AllImages;
    Sort m_sort = SortByName;
    QString m_search;
    int m_thumbnailSize = 128;
    int m_imageRows = 0;
    int m_folderRows = 0;
    QCollator m_collator;
};

} // namespace datasetkit

#endif // DATASETGRIDMODEL_H
