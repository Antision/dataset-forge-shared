#ifndef DIRTREEMODEL_H
#define DIRTREEMODEL_H

/**
 * @file dirtreemodel.h
 * @brief Lazy directory tree for the move dialog (DS-07).
 *
 * Only folders are listed, one level at a time, through `FindFirstFileExW`
 * (`FIND_FIRST_EX_LARGE_FETCH`): no MFT scan, no administrator rights, no
 * `SHBrowseForFolder`. Hidden/system folders and reparse points are skipped, so
 * a junction can never make the tree loop.
 */

#include <QAbstractItemModel>
#include <QStringList>

#include <memory>
#include <vector>

namespace datasetkit {

class DirectoryTreeModel : public QAbstractItemModel
{
    Q_OBJECT
public:
    explicit DirectoryTreeModel(QObject* parent = nullptr);
    ~DirectoryTreeModel() override;

    QModelIndex index(int row, int column,
                      const QModelIndex& parent = QModelIndex()) const override;
    QModelIndex parent(const QModelIndex& child) const override;
    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    int columnCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    bool hasChildren(const QModelIndex& parent = QModelIndex()) const override;
    bool canFetchMore(const QModelIndex& parent) const override;
    void fetchMore(const QModelIndex& parent) override;

    /// Absolute folder path of an index ("" for the invisible root).
    QString pathForIndex(const QModelIndex& index) const;
    /// Walks down from the drive, loading each level. Invalid when not found.
    QModelIndex indexForPath(const QString& path);
    /// Drops the cached children of an index (after creating a folder).
    void refresh(const QModelIndex& index);

private:
    struct Node {
        QString path;      ///< "C:/" for a drive, "C:/foo/bar" otherwise
        QString name;      ///< what the tree shows
        Node* parent = nullptr;
        std::vector<std::unique_ptr<Node>> children;
        bool loaded = false;
        bool isDrive = false;
    };

    Node* nodeFor(const QModelIndex& index) const;
    QModelIndex indexForNode(Node* node) const;
    QStringList scanFolders(const QString& path) const;
    void loadDrives();

    std::unique_ptr<Node> m_root;
};

} // namespace datasetkit

#endif // DIRTREEMODEL_H
