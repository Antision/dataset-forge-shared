#ifndef DATASETBROWSERWINDOW_H
#define DATASETBROWSERWINDOW_H

/**
 * @file datasetbrowserwindow.h
 * @brief The dataset manager window: a grid of a folder's images (DS-03).
 *
 * gi opens it from `btn_dataset_manage`, tqe from Tools. It shows image + caption
 * state (red frame for a missing/empty caption), filters/searches/sorts, and
 * keeps a companion viewer (DS-04) for the actual tag editing. File actions work
 * on the item under the cursor without opening the big image: rename, move,
 * remove, open in viewer, locate in Explorer.
 *
 * Two browse modes:
 *  - **expanded** (default when a dataset folder is opened): every image below
 *    the folder, grouped by folder with a divider that carries the relative
 *    folder path;
 *  - **non-recursive**: subfolders are cards, images only from this level. Going
 *    up (`Escape` / the arrow button) enters this mode, so walking the tree never
 *    loads a whole library.
 */

#include "datasetgridmodel.h"
#include "datasetindex.h"
#include "litewindow.h"

#include <QPointer>
#include <QVector>

class QComboBox;
class QLabel;
class QLineEdit;
class QListView;
class QPushButton;
class QSlider;
class QTimer;
class QToolButton;

namespace datasetkit {

class DatasetGridDelegate;
class DatasetThumbnailCache;
class DatasetViewerWindow;

class DatasetBrowserWindow : public LiteWindow
{
    Q_OBJECT
public:
    explicit DatasetBrowserWindow(QWidget* parent = nullptr);
    ~DatasetBrowserWindow() override;

    /**
     * @brief Scans `path` and shows it. False when the folder cannot be read.
     *
     * `expand` selects the recursive mode; opening a dataset folder from the
     * path box / Browse expands, the up button does not.
     */
    bool openDirectory(const QString& path, bool expand = true);
    /// Rescans the current folder, keeping selection and the viewer in sync.
    void refresh();
    QString directory() const { return m_index.root(); }
    bool expanded() const { return m_expanded; }
    /// Switches the recursive mode for the current folder (expand toggle).
    void setExpanded(bool on);

    DatasetViewerWindow* viewer() const { return m_viewer; }
    DatasetGridModel* gridModel() const { return m_model; }
    const DatasetIndex& index() const { return m_index; }
    QListView* gridView() const { return m_grid; }

    /// The rename dialog's "auto paste" state; the host stores it.
    void setAutoPastePreference(bool on) { m_autoPaste = on; }
    bool autoPastePreference() const { return m_autoPaste; }

    /// Test hooks: activate a row the way a click does, and read the card layout.
    bool activateRowForTest(int row);
    void setFilterForTest(DatasetGridModel::Filter filter);
    void setSearchForTest(const QString& text);
    /// Goes to the parent folder in the non-recursive mode (same as Escape).
    bool goUpForTest() { return goUp(); }

signals:
    void directoryOpened(const QString& root);
    void autoPastePreferenceChanged(bool on);
    /// An image group was renamed on disk (grid, viewer or F2): the host can
    /// follow the new path in any other file list it shows.
    void imageRenamed(const QString& oldPath, const QString& newPath);
    /// A folder was renamed on disk: pictures below it keep their relative paths.
    void folderRenamed(const QString& oldPath, const QString& newPath);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void closeEvent(QCloseEvent* event) override;
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dragMoveEvent(QDragMoveEvent* event) override;
    void dropEvent(QDropEvent* event) override;

private:
    void buildUi();
    void updateNavigationState();
    void setPathText(const QString& path);
    void openFromEdit();
    void browseFolder();
    bool goUp();
    void updateStatus();
    void runIssueScan();
    void activateRow(const QModelIndex& index);
    void activateFolder(const DatasetFolder& folder);
    void showContextMenu(const QPoint& pos);
    void renameEntry(const DatasetEntry& entry);
    void renameFolderEntry(const DatasetFolder& folder);
    void moveEntries(const QStringList& imagePaths);
    /// Removes image groups plus extra paths (folders and orphan captions),
    /// with the recycle-bin rules of DS-08: the bin is tried first, a refused
    /// bin is a red warning and a second confirmation before a permanent delete.
    void removePaths(const QStringList& imagePaths, const QStringList& extraPaths);
    /// Removes every selected row: image groups and (non-recursive) folders.
    void removeSelection();
    void locateInExplorer(const QString& path);
    void showMultiTags(bool activate = true);
    void syncMultiTagSelection();
    QStringList allImagePaths() const;
    void ensureViewer();
    void syncViewerPlaylist(const QString& keepPath);
    QStringList visiblePaths() const;
    QStringList selectedImagePaths() const;
    QStringList selectedCaptionPaths() const;
    QStringList selectedFolderPaths() const;
    /// Ctrl+C / Ctrl+X: image groups + orphan captions, as file URLs.
    void copySelectionToClipboard(bool cut);
    /// Ctrl+V: into the folder of the current selection (one folder only).
    void pasteClipboard();
    QString pasteTargetFolder(QString* error) const;
    void flashStatus(const QString& text);
    int firstSelectedRow() const;
    void selectRow(int row);
    void updateSelectionStatus();

    DatasetIndex m_index;
    DatasetGridModel* m_model = nullptr;
    DatasetGridDelegate* m_delegate = nullptr;
    DatasetThumbnailCache* m_thumbs = nullptr;
    DatasetViewerWindow* m_viewer = nullptr;

    QLineEdit* m_pathEdit = nullptr;
    QToolButton* m_upButton = nullptr;
    QPushButton* m_goButton = nullptr;
    QPushButton* m_browseButton = nullptr;
    QToolButton* m_expandButton = nullptr;
    QToolButton* m_tagsButton = nullptr;
    QSlider* m_sizeSlider = nullptr;
    QLabel* m_sizeLabel = nullptr;
    QComboBox* m_filterCombo = nullptr;
    QComboBox* m_sortCombo = nullptr;
    QLineEdit* m_searchEdit = nullptr;
    QLabel* m_status = nullptr;
    QListView* m_grid = nullptr;
    QTimer* m_searchTimer = nullptr;

    /// Where the viewer should land after the next rescan (rename/move/remove).
    QString m_viewerKeepHint;
    QString m_baseStatus;
    int m_issueCount = 0;
    int m_issueErrors = 0;
    bool m_expanded = true;
    bool m_multiTagAutoOpened = false;
    /// The user closed the multi tag window; do not pop it up again by
    /// selecting more images until it is asked for explicitly.
    bool m_multiTagDismissed = false;
    bool m_autoPaste = true;
    bool m_scanning = false;
    bool m_inCloseEvent = false;

    /// Our own clipboard content: image groups stay grouped on paste.
    QStringList m_clipboardImagePaths;
    QStringList m_clipboardFiles;
    bool m_clipboardCut = false;
};

} // namespace datasetkit

#endif // DATASETBROWSERWINDOW_H
