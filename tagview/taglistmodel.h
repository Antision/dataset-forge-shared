#ifndef TAGLISTMODEL_H
#define TAGLISTMODEL_H
#include "tag.h"
#include "suggestionedit.h"
#include <QAbstractItemView>
#include <QPointer>
#include <QStyledItemDelegate>
#include <functional>

class QLineEdit;

/**
 * @brief QAbstractListModel over a teTagList: one row per tag.
 *
 * This is the data layer of the model/view based tag list - the replacement for
 * "one teTag widget per tag" plus the widget pool. It is usable on its own
 * (the regression check drives it directly, including with
 * QAbstractItemModelTester), which is why it does not depend on the widget that
 * will host it.
 *
 * Mutation contract
 * -----------------
 * Structural changes must go through the model so the views receive proper
 * begin/end notifications: insertTag(), eraseTag(), eraseRows(), moveTag() and
 * setTagText().
 *
 * The tag list can also be changed by other parts of the program: editing a
 * multi selection inserts a tag into every selected image, and a rename erases
 * the tag it merged into. Those changes arrive through the teTagList signals;
 * the model answers a structural one with a model reset, after which the view
 * restores its selection by tag core (see
 * teTagListWidgetBase::setSelectCurrentCore()). That is affordable because
 * those changes happen in the multi selection mode, in which the single image
 * tag list is not even visible.
 */
class TagListModel : public QAbstractListModel
{
    Q_OBJECT
public:
    /// Role carrying the teTagCore* behind a row.
    ///
    /// DisplayRole/EditRole carry the tag *text*, as Qt expects them to (and as
    /// QAbstractItemModelTester insists on), so the tag object itself needs a
    /// role of its own.
    enum { TagCoreRole = Qt::UserRole + 1 };

    explicit TagListModel(QObject* parent=nullptr);
    ~TagListModel() override;

    /// Starts showing `list` (nullptr empties the model).
    void setTagList(teTagList* list);
    teTagList* tagList() const { return m_list; }

    int rowCount(const QModelIndex& parent=QModelIndex()) const override;
    QVariant data(const QModelIndex& index,int role=Qt::DisplayRole) const override;
    bool setData(const QModelIndex& index,const QVariant& value,int role=Qt::EditRole) override;
    Qt::ItemFlags flags(const QModelIndex& index) const override;
    bool removeRows(int row,int count,const QModelIndex& parent=QModelIndex()) override;
    bool moveRows(const QModelIndex& sourceParent,int sourceRow,int count,
                  const QModelIndex& destinationParent,int destinationRow) override;
    /**
     * @brief Moves several rows (a drag & drop) to `destination`.
     *
     * `destination` is an index in the list *before* the rows are taken out and
     * the rows need not be contiguous. Modelled on the multi tag list, which does
     * the same: Qt's own internal move removes the dragged rows a second time
     * when the drag ends with MoveAction, which made rows disappear.
     */
    bool moveTags(const QVector<int>& rows,int destination);
    /// Dragging a row has to carry data, otherwise Qt never starts the drag;
    /// the payload is the row number (an internal move needs nothing more).
    QMimeData* mimeData(const QModelIndexList& indexes) const override;
    Qt::DropActions supportedDropActions() const override { return Qt::MoveAction; }
    QStringList mimeTypes() const override;

    /// Tag shown in `row`, or nullptr when the row does not exist.
    teTag* tagAt(int row) const;
    /// Row of `tag`, or -1.
    int rowOf(teTag* tag) const;

    /// Inserts `tag` at `row`. Returns -1 when it was refused as a duplicate.
    /// `removeDuplicate`: 0 = allow duplicates, 1 = refuse, 2 = merge (the tags
    /// already there are erased first, so the result is a single tag).
    int insertTag(int row,std::shared_ptr<teTag> tag,int removeDuplicate=1);
    /// Erases one row (and the tag behind it).
    bool eraseTag(int row);
    /// Erases `count` rows starting at `row`.
    bool eraseRows(int row,int count);
    /// Moves one row onto another position.
    bool moveTag(int from,int to);
    /// Replaces the text of one row (dedupe, undo record and the editors are
    /// all handled by teTagList::edit()).
    bool setTagText(int row,const QString& text);

    /// Announces an order change that happened behind the model's back (used by
    /// undo/redo, which reorders teTagList directly).
    void notifyExternalReorder();
    /// Repaints every row (the display data of the tags changed without the text
    /// changing: the decoration overrides were edited).
    void refreshAll();

private slots:
    void onListInserted(std::shared_ptr<teTag> tag);
    void onListErased(std::shared_ptr<teTag> tag);
    void onListEdited(std::shared_ptr<teTag> tag);

private:
    void connectList(teTagList* list);
    void disconnectList();
    /// True while this model itself changes the list, so its own signals are not
    /// mistaken for an external change.
    bool m_selfMutation=false;
    /**
     * @brief Re-entrancy protection for structural changes.
     *
     * eraseTag()/insertTag() announce the change to the *editors* once the model
     * is consistent again, and an editor (the clothes or hair control) may merge
     * while doing so - which erases another tag. Such a nested structural change
     * inside beginRemoveRows()/endRemoveRows() corrupts Qt's persistent index
     * bookkeeping: it used to end in
     * "Q_ASSERT_X(removed == 1, ...persistent model indexes corrupted)" as soon
     * as a tag was deleted after a merge. The nested request is queued here and
     * run by flushPendingMutations() once the outermost change has finished.
     */
    int m_mutationDepth=0;
    bool m_pendingReset=false;
    QVector<std::function<void()>> m_pendingMutations;
    /**
     * @brief RAII counter for one structural change.
     *
     * A nested class, so it can touch the counters above without widening the
     * model's API. The outermost guard flushes whatever the change queued.
     */
    struct MutationGuard{
        explicit MutationGuard(TagListModel* model)
            :m(model),nested(model->m_mutationDepth>0){ ++m->m_mutationDepth; }
        ~MutationGuard(){
            --m->m_mutationDepth;
            if(!nested)
                m->flushPendingMutations();
        }
        TagListModel* m;
        bool nested;
    };
    void flushPendingMutations();
    teTagList* m_list=nullptr;
};

/**
 * @brief Draws and edits one tag of TagListModel.
 *
 * The colours mirror the sheets the widget based tag list used
 * (teTagBase::setStyle()), and the inline editor is the same
 * SuggestionEdit the rest of the program uses, so tag completion keeps
 * working.
 */
class TagDelegate : public QStyledItemDelegate
{
    Q_OBJECT
public:
    explicit TagDelegate(QWidget* parent=nullptr);
    ~TagDelegate() override;

    /// Height of one row; 30 matches the multi tag list.
    int rowHeight() const { return m_rowHeight; }
    void setRowHeight(int height){ m_rowHeight=height; }
    /// True while the inline editor is shown over `row` (and therefore its text
    /// is not painted).
    bool isEditingRow(int row) const {
        return m_activeEditor&&m_activeEditor->isVisible()&&m_editingRow==row;
    }
    /// The row the delegate has an editor for, visible or not (-1 for none).
    /// createEditor() sets it before the editor is shown, which is what the view
    /// needs to know right after QListView decided to start an edit.
    int editingRow() const { return m_editingRow; }
    /// The reused inline editor (nullptr before the first edit). Tests drive the
    /// selection through it; the view never needs it.
    QLineEdit* activeEditor() const;
    /// Ends editing right now: hides the editor - and with it the suggestion box,
    /// see SuggestionEdit::hideEvent - and forgets the row.
    void stopEditing() const {
        if(m_editor)
            m_editor->hide();
        m_editingRow=-1;
        m_activeEditor=nullptr;
        m_editorInitialized=false;
    }

    /// Row painted with the main-selection (Shift range start) colours; -1 when
    /// there is none. The view keeps this in step with its own anchor.
    int anchorRow() const { return m_anchorRow; }
    void setAnchorRow(int row){ m_anchorRow=row; }
    /// Row the keyboard cursor (Ctrl+↑/↓) sits on. It is painted with the
    /// selection look even when it is not selected - that is how the user sees
    /// where the cursor went without the selection moving with it.
    int cursorRow() const { return m_cursorRow; }
    void setCursorRow(int row){ m_cursorRow=row; }

    void paint(QPainter* painter,const QStyleOptionViewItem& option,const QModelIndex& index) const override;
    QSize sizeHint(const QStyleOptionViewItem& option,const QModelIndex& index) const override;

    /**
     * @brief Swallows the hover "help" event, i.e. shows no tooltip.
     *
     * Qt answers a ToolTip event by asking the delegate for help, and
     * QStyledItemDelegate falls back on the item text, so every tag grew a small
     * light grey box (the default QToolTip look, on top of this dark window)
     * repeating the very text the row already shows. Reporting the event as
     * handled without showing anything is how a delegate says "no tooltip";
     * removing the model's Qt::ToolTipRole alone would not be enough, because
     * the fallback would still fire whenever the row's text is too wide to fit.
     */
    bool helpEvent(QHelpEvent* event,QAbstractItemView* view,
                   const QStyleOptionViewItem& option,const QModelIndex& index) override {
        Q_UNUSED(event); Q_UNUSED(view); Q_UNUSED(option); Q_UNUSED(index);
        return true;
    }

    /**
     * @brief Chip hit testing (MARK-05).
     *
     * Painting and hit testing both call layoutTagRow(), so a chip that is
     * drawn is exactly a chip that can be clicked. A press+release on the same
     * chip is swallowed (the row must not select or start editing) and emitted.
     */
    bool editorEvent(QEvent* event,QAbstractItemModel* model,
                     const QStyleOptionViewItem& option,const QModelIndex& index) override;
    /**
     * @brief The word the pointer is over, or (-1,-1) for none.
     *
     * The view computes it (it owns indexAt()/visualRect()) and the delegate only
     * draws the frame: with one row per tag there is no widget per word, so the
     * hover has to be geometry, see layoutTagWords().
     */
    void setHoverWord(int row,int wordStart);
    int hoverRow() const { return m_hoverWordRow; }
    int hoverWordStart() const { return m_hoverWordStart; }
    /**
     * @brief Character range the inline editor selects when it opens.
     *
     * A double click on a word selects that word (+ the space after it); a double
     * click anywhere else, and every other way of starting an edit, selects the
     * whole tag.
     */
    void setPendingWordSelection(int start,int length);
    QWidget* createEditor(QWidget* parent,const QStyleOptionViewItem& option,const QModelIndex& index) const override;
    void setEditorData(QWidget* editor,const QModelIndex& index) const override;
    void setModelData(QWidget* editor,QAbstractItemModel* model,const QModelIndex& index) const override;
    void updateEditorGeometry(QWidget* editor,const QStyleOptionViewItem& option,const QModelIndex& index) const override;
    /// The editor is reused for every row, so Qt must not delete it.
    void destroyEditor(QWidget* editor,const QModelIndex& index) const override {
        Q_UNUSED(editor); Q_UNUSED(index);
        // Editing ended (commit, Escape or focus loss): the row must be painted
        // normally again.
        m_editingRow=-1;
        m_activeEditor=nullptr;
        m_editorInitialized=false;
    }

signals:
    /// A chip was clicked. `core` is the tag of the row, `chipId` identifies the
    /// chip (see TagChip::id).
    void chipActivated(teTag* core,const QString& chipId);
    /**
     * @brief The pointer entered a merge chip (MERGE-10).
     *
     * `viewportPos` is the chip's centre in the view's viewport coordinates;
     * the view maps it to the screen and shows the provenance popup. Only merge
     * chips are reported - decorative icons have nothing to explain.
     */
    void mergeChipHovered(teTag* core,const QString& chipId,const QPoint& viewportPos);
    /// The pointer left the merge chip (or the row) - close the popup.
    void mergeChipLeft();

protected:
    bool eventFilter(QObject* watched,QEvent* event) override;

private:
    int m_rowHeight=30;
    /// Owned suggestion box + shared inline editor (same scheme as the multi tag
    /// list, so tag completion keeps working while editing inline).
    ///
    /// Both are QPointers: once the editor has been handed to a view, that view's
    /// viewport owns it, and the viewport may well be destroyed first.
    QPointer<QListWidget> m_suggestionBox;
    QPointer<SuggestionEdit> m_editor;
    mutable int m_editingRow=-1;
    /// The editor handed out by createEditor(); used by paint() to know whether
    /// the text is currently covered by it.
    mutable QPointer<QWidget> m_activeEditor;
    /// Chip hover / press state, per row (MARK-05).
    mutable int m_hoverRow=-1;
    mutable QString m_hoverChip;
    mutable int m_pressedRow=-1;
    mutable QString m_pressedChip;
    /// Word under the pointer, set by the view; -1 when the pointer is between
    /// words (or off the row). The frame is drawn on that word alone.
    int m_hoverWordRow=-1;
    int m_hoverWordStart=-1;
    /// Main-selection (anchor) and keyboard-cursor rows, kept in step by the
    /// view; see anchorRow()/cursorRow().
    int m_anchorRow=-1;
    int m_cursorRow=-1;
    /// Selection to apply the next time the inline editor opens (see
    /// setPendingWordSelection()).
    mutable int m_pendingSelectionStart=-1;
    mutable int m_pendingSelectionLength=0;
    /// setEditorData() runs more than once per edit (Qt re-applies the item data),
    /// and QLineEdit::setText() drops the selection, so only the first call may
    /// touch the text.
    mutable bool m_editorInitialized=false;
};

#endif // TAGLISTMODEL_H
