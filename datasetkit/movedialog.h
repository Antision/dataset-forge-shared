#ifndef MOVEDIALOG_H
#define MOVEDIALOG_H

/**
 * @file movedialog.h
 * @brief Move (and optionally rename) a batch of dataset groups (DS-07).
 *
 * Left: a built-in folder chooser (`DirectoryTreeModel`, no `SHBrowseForFolder`)
 * with a drive list, a path field and `New folder`. Right: the groups that will
 * move, each with an editable base name. Conflicts are resolved with `_1`, `_2`
 * (AppendSuffix); nothing is ever overwritten, and the browser stays in its
 * current folder afterwards (the caller only removes the moved rows).
 */

#include "litewindow.h"

#include <QPoint>
#include <QStringList>

class QComboBox;
class QLabel;
class QLineEdit;
class QToolButton;
class QTimer;
class QPushButton;
class QTableWidget;
class QTreeView;

namespace datasetkit {

class DirectoryTreeModel;

class MoveDialog : public LiteWindow
{
    Q_OBJECT
public:
    explicit MoveDialog(QWidget* parent = nullptr);

    /// `root` is where the manifest is written; `imagePaths` the selected groups.
    void setup(const QString& root, const QStringList& imagePaths);

    /// Shows the dialog and waits; true when at least one group was moved.
    bool run();

    bool moved() const { return m_moved; }
    QString destination() const;

    /// Test hooks (no dialogs involved).
    bool selectFolderForTest(const QString& path);
    void setDestinationForTest(const QString& path) { setDestination(path); }
    /// Test hooks: rows currently in the list and a programmatic row removal.
    int rowCountForTest() const;
    bool removeRowForTest(int row);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void buildUi();
    void fillTable();
    void refreshDriveCombo();
    void setDestination(const QString& path);
    void navigateTo(const QString& path);
    void createFolder();
    void acceptMove();
    QString currentBaseName(int row) const;
    void removeRow(int row);
    void beginEditingAt(const QModelIndex& index, const QPoint& viewportPos);
    void refreshMoveButton();

    DirectoryTreeModel* m_model = nullptr;
    QComboBox* m_driveCombo = nullptr;
    QLineEdit* m_pathEdit = nullptr;
    QTreeView* m_tree = nullptr;
    QTableWidget* m_table = nullptr;
    QLabel* m_hint = nullptr;
    QLabel* m_error = nullptr;
    QPushButton* m_moveButton = nullptr;

    QString m_root;
    QStringList m_images;
    bool m_moved = false;
    bool m_updatingDestination = false;
    QPoint m_editClickPos;
    QTimer* m_editCursorTimer = nullptr;
};

} // namespace datasetkit

#endif // MOVEDIALOG_H
