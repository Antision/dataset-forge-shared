#ifndef DATASETMULTITAGPANEL_H
#define DATASETMULTITAGPANEL_H

/**
 * @file datasetmultitagpanel.h
 * @brief The multi-image tag list of the dataset manager (a panel, not a window).
 *
 * A multi tag is one text plus every tag core that carries it, across the images
 * in scope. Editing a row renames that tag in **every** image; deleting a row
 * removes it from every image. The two scopes are the current selection and all
 * images of the dataset - the latter is the "global" list tqe keeps in its own
 * window.
 *
 * It lives in the viewer's tag panel: selecting more than one image in the grid
 * switches that panel from the single image's tag list to this one, the way tqe's
 * tag list switches to its selection list. It used to be a window of its own,
 * which put the tags the user was editing *somewhere else* than the image.
 *
 * Unlike tqe's `teSelectionTagModel` this version does not own editors and does
 * not link tag lists of pictures that are still being edited: it reads each
 * caption into a private `teTagList`, applies the change to those copies, writes
 * them back, and lets the viewer reload. That keeps the "one list per image"
 * ownership rule of `DatasetCaptionSource` intact (no second cache, no LRU
 * evicting a list that someone still points at).
 */

#include <QWidget>

#include <QAbstractTableModel>
#include <QPair>
#include <QSet>
#include <QStringList>
#include <QVector>

#include <functional>
#include <memory>

class QComboBox;
class QLabel;
class QTableView;
class QToolButton;
class teTag;
class teTagList;

namespace datasetkit {

/// One multi tag: its text and every tag core that carries it.
struct MultiTagRow {
    QString text;
    QVector<QPair<teTagList*, std::shared_ptr<teTag>>> links;
};

class DatasetMultiTagModel : public QAbstractTableModel
{
    Q_OBJECT
public:
    enum Column {
        TextColumn = 0,
        CountColumn,
        ColumnCount
    };
    enum Roles {
        TagTextRole = Qt::UserRole + 1,
        CountRole
    };

    explicit DatasetMultiTagModel(QObject* parent = nullptr);

    void setRows(const QVector<MultiTagRow>& rows);
    const MultiTagRow* rowAt(int row) const;

    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    int columnCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation orientation,
                        int role = Qt::DisplayRole) const override;
    Qt::ItemFlags flags(const QModelIndex& index) const override;
    bool setData(const QModelIndex& index, const QVariant& value,
                 int role = Qt::EditRole) override;

    /// Renames a tag everywhere; set by the window.
    void setRenameHandler(
        std::function<bool(const QString& oldText, const QString& newText, QString* error)> handler)
    {
        m_renameHandler = std::move(handler);
    }
    /// Removes these tags everywhere; set by the window.
    void setRemoveHandler(
        std::function<bool(const QStringList& texts, QString* error)> handler)
    {
        m_removeHandler = std::move(handler);
    }
    bool removeTagRows(const QVector<int>& rows, QString* error);

private:
    QVector<MultiTagRow> m_rows;
    std::function<bool(const QString&, const QString&, QString*)> m_renameHandler;
    std::function<bool(const QStringList&, QString*)> m_removeHandler;
};

class DatasetMultiTagPanel : public QWidget
{
    Q_OBJECT
public:
    enum Scope {
        SelectionScope = 0,
        AllScope
    };

    explicit DatasetMultiTagPanel(QWidget* parent = nullptr);
    ~DatasetMultiTagPanel() override;

    /**
     * @brief Loads the tags of `scope` for these images.
     *
     * `selection` and `all` are image paths. Selection falls back to `all` when
     * nothing is selected. Returns false when no caption list could be loaded.
     */
    bool load(const QStringList& selection, const QStringList& all, Scope scope);
    /// Scope currently shown (selection-driven refresh keeps the user's choice).
    Scope scope() const { return m_scope; }
    /// Re-reads every caption in the current scope (browser rescanned).
    void reload();
    /// New selection / dataset content from the browser. Reloads in place.
    void updateScopes(const QStringList& selection, const QStringList& all);
    /// Only the selection changed (keeps the All scope from reloading).
    void setSelection(const QStringList& selection);
    /// Current image paths of the scope.
    QStringList scopePaths() const;

signals:
    /// Captions of these images were rewritten; the viewer may reload them.
    void captionsChanged(const QStringList& imagePaths);

private:
    void buildUi();
    void loadScope(Scope scope, const QStringList& selection, const QStringList& all);
    void loadPaths(const QStringList& imagePaths);
    void rebuild();
    bool renameTag(const QString& oldText, const QString& newText, QString* error);
    bool removeTags(const QStringList& texts, QString* error);
    bool saveLists(const QSet<QString>& imagePaths, QString* error);
    void applyScopeFromUi();
    void updateStatus();
    void renameSelected();
    void removeSelected();

    QVector<QPair<QString, std::shared_ptr<teTagList>>> m_lists;
    QStringList m_selection;
    QStringList m_all;
    Scope m_scope = SelectionScope;
    bool m_sortByOccurrence = false;
    bool m_loading = false;

    DatasetMultiTagModel* m_model = nullptr;
    QTableView* m_table = nullptr;
    QComboBox* m_scopeCombo = nullptr;
    QComboBox* m_sortCombo = nullptr;
    QToolButton* m_reloadButton = nullptr;
    QLabel* m_status = nullptr;
};

} // namespace datasetkit

#endif // DATASETMULTITAGWINDOW_H
