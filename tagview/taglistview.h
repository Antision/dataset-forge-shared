#ifndef TAGLISTVIEW_H
#define TAGLISTVIEW_H

/**
 * @file taglistview.h
 * @brief The model/view based tag list: one row per tag, drawn by TagDelegate.
 *
 * Program-specific behaviour arrives through interfaces (CaptionSource,
 * TagEditorHost, TagViewHost), so the list itself is shared with gallery_info.
 */

#include "taglistmodel.h"
#include "tagviewcontracts.h"
#include "type_search.h"

#include <QListView>

#include <cstddef>

class QAction;
class QMenu;
class QTimer;

/**
 * @brief The tag list of one picture: a QListView that owns its tags.
 *
 * There is no wrapper widget and no separate controller any more. This class is
 * what mainwindow.ui puts in the window, and it is also the thing the editors,
 * the undo/redo actions and the magnified popup talk to: it holds the tag list,
 * the model, the delegate, the selection (addressed by tag core), the context
 * menu and (when the host supplies one) the popup.
 *
 * The tags are drawn by TagListModel + TagDelegate, one row per tag and no
 * widget per tag, which is what makes switching from one image to the next cheap.
 *
 * Qt's InternalMove would need mime data and a model that accepts drops; the row
 * move is expressed directly through TagListModel::moveRows() instead, which is
 * also what the undo records expect.
 */
class TagListView : public QListView, public TagDisplayOwner, public TagListHost, virtual public teObject
{
    Q_OBJECT
public:
    /// The trigger-less overloads stay reachable: the three-argument edit() below
    /// hides them otherwise.
    using QListView::edit;

    explicit TagListView(QWidget* parent=nullptr);
    ~TagListView();
    /**
     * @brief Installs the program-specific pieces (popup, long-text window).
     *
     * Safe to call with nullptr: the view then simply has no popup and leaves
     * sentence tags to the delegate (a program that does not set a host is one
     * that does not offer those two editors).
     */
    void setViewHost(TagViewHost* host);

    teTagList* showing_list=nullptr;///< the teTagList which is displaying
    /// Where the list came from and where the editors are told about it. Both
    /// are interfaces (TV-03): this view must not know what a picture file or an
    /// editor list is, or it cannot move into the shared library.
    CaptionSource* m_captionSource=nullptr;
    TagEditorHost* m_editorHost=nullptr;
    /// Image the shown caption belongs to (empty when nothing is shown).
    QString m_imagePath;
    /// The magnified popup (created by the host, may stay null).
    TagDisplay* tagDisplay=nullptr;

    /**
     * @brief Moves the selected rows to where a drop at `viewportPos` would go.
     *
     * dropEvent() is only the plumbing around this; separating the two keeps the
     * placement rule testable without a real drag (a synthetic QDropEvent sent to
     * the viewport never reaches dropEvent()).
     *
     * @return false when there is nothing to move or the move changed nothing.
     */
    bool dropRowsAt(const QPoint& viewportPos);
    /// The model behind the rows.
    TagListModel* tagModel() const { return m_model; }
    /**
     * @brief A model/view list has no widget per tag, so this is always nullptr.
     *
     * This is the whole reason tag and widget can be decoupled: the editor code
     * asks the *list* for a tag's widget, and the only list that has widgets is
     * the editors' own widget based one. Nothing can leak a widget onto these
     * rows, and no "is this tag view owned" flag is needed to prevent it.
     */
    /// The widget showing `core` in this list, or nullptr. A view based list draws
    /// rows and has no widget per tag, so this is where "there is none" is decided.
    teTagWidgetBase* widgetForCore(const std::shared_ptr<teTag>& core) const {
        Q_UNUSED(core);
        return nullptr;
    }
    teTagWidgetBase* ensureWidgetFor(std::shared_ptr<teTag> core) override {
        Q_UNUSED(core);
        return nullptr;
    }
    void releaseWidgetFor(std::shared_ptr<teTag> core) override {
        Q_UNUSED(core);
    }
    /// The delegate that draws and edits the rows.
    TagDelegate* delegate() const { return m_delegate; }
    size_t size()const;
    /// Tag of the current row, or nullptr.
    std::shared_ptr<teTag> currentCore() const;
    /// Selects every row (Ctrl+A).
    void selectAllRows();

    void clear(teTagList* in=nullptr);
    void load(teTagList* newlist=nullptr);
    /// Sets where loadCaption() gets its tags from. Not owned; may be null.
    void setCaptionSource(CaptionSource* source);
    /// Sets who is told when a list was loaded or went away. Not owned.
    void setEditorHost(TagEditorHost* host){ m_editorHost=host; }
    /**
     * @brief Shows the caption of `imagePath`.
     *
     * Loads the list from the caption source (the same list every time, so the
     * undo history of a picture survives switching away and back). A path whose
     * source has nothing to offer empties the view; that is the "no caption
     * file yet" case, not an error.
     */
    void loadCaption(const QString& imagePath);
    /// Drops the shown caption and forgets which image it belonged to.
    void closeCaption();
    /// Image currently shown, or an empty string.
    QString captionImagePath() const { return m_imagePath; }
    /**
     * @brief Rebuilds every row's decoration from the current rules/overrides.
     *
     * Called after the settings dialog changed the per-tag overrides: the text
     * did not change, so nothing else would repaint the rows.
     */
    void refreshDecorations();
    /// True when the shown list has changes the caption file does not have yet.
    /// The host decides what to do with it (save prompt, flash, ...); the view
    /// deliberately knows nothing about a save button.
    bool isDirty() const { return showing_list&&!showing_list->isSaved; }
    /// Called by the host after it wrote the caption: clears the dirty state.
    /// (CaptionSource::save() already does this; this is for hosts that write
    /// through another path.)
    void markSaved(){ if(showing_list) showing_list->isSaved=true; emit dirtyChanged(false); }
    void onTagEdited(std::shared_ptr<teTag>tag);
    /**
     * @brief Replaces the shown list's content and makes everyone re-read it.
     *
     * Only undo/redo uses it; it is the equivalent of loading the picture again,
     * with the tags taken from the snapshot instead of the caption file.
     */
    void applySnapshot(const teTagSnapshotList& snapshot);
    void undo();
    void redo();
    bool canUndo() const;
    bool canRedo() const;
    void tagErase(int index);
    void tagErase(std::shared_ptr<teTag> tag=nullptr);
    /**
     * @brief The one way to say "this tag is going away" (see teTagList::retire).
     *
     * Marks the tag and erases it from the list in one step.
     */
    void retire(std::shared_ptr<teTag> tag);
    void tagEdit(std::shared_ptr<teTag>tag, QString text,int removeDuplicate=1,bool ifemit=true);
    void tagEditCore(std::shared_ptr<teTag> core);
    /// Inserts a tag as a row. Returns nullptr: this list has no tag widgets, the
    /// signature is kept because the editors call it.
    teTagWidgetBase* taginsert(int index,std::shared_ptr<teTag> in_tag,int removeDuplicate=1,bool select=true);
    void tagInsertAbove(bool edit=true,std::shared_ptr<teTag>newtag=nullptr,int removeDuplicate=1);
    void tagInsertBelow(bool edit=true,std::shared_ptr<teTag>newtag=nullptr,int removeDuplicate=1);

    // -- clipboard -------------------------------------------------------------
    void copy();
    void cut();
    void paste();

    // -- selection, addressed by tag core --------------------------------------
    void setSelectCurrentCore(std::shared_ptr<teTag> core,bool ifclear=true);
    void setSelectCore(std::shared_ptr<teTag> core);
    int setUnselectCore(std::shared_ptr<teTag> core=nullptr);
    int setSelectRangeCore(std::shared_ptr<teTag> core,bool ifclear=true);
    bool isCoreSelected(std::shared_ptr<teTag> core) const;
    void ensureCoreVisible(std::shared_ptr<teTag> core);
    /// F5: re-read the list in the editors (runs the merge the editors would do
    /// on a freshly opened picture) without touching the caption file.
    void rereadListForMerge();
    /// Shift+F5 / Ctrl+F5: discard the in-memory edits and read the caption text
    /// file again (a missing file leaves the list empty).
    void rereadCaptionFile();
    /// Scrolls back to the top of the list.
    void scrollToTop();
    /**
     * @brief Moves the current row by `delta` and selects it (↑ / ↓).
     *
     * The view never called the base class's key handler, so the arrow keys did
     * nothing at all. Down/Up walk the list one tag at a time, clamped at both
     * ends, and keep the row visible.
     */
    void moveCurrentRow(int delta);
    /**
     * @brief Ctrl+↑/↓: the cursor moves, the selection stays where it was.
     */
    void moveCursorRow(int delta);
    /**
     * @brief Shift+↑/↓: every row from the main selection to the new one is
     *        added to the selection (rows are added, never removed).
     */
    void extendCurrentRow(int delta);
    /// Row the Shift range starts at (painted with the main-selection colours).
    int anchorRow() const { return m_anchorRow; }
    void setAnchorRow(int row);

    // -- the magnified popup ---------------------------------------------------
    /// TagDisplayOwner: the tag list currently shown.
    teTagList* shownList() const override { return showing_list; }
    /// TagDisplayOwner: a click inside the view keeps the popup open.
    bool ownsWidget(QWidget* widget) const override {
        return widget&&(widget==this||isAncestorOf(widget));
    }
    /// Right edge of the row showing `core`.
    QPoint tagDisplayAnchor(std::shared_ptr<teTag> core) const;
    void showTagDisplayCore(std::shared_ptr<teTag> core);
    void hideTagDisplay();
    /// Keeps the popup following the current row while it is up.
    void followTagDisplayCore(std::shared_ptr<teTag> core);
    /// Esc closes the popup (returns true when it consumed the key).
    bool handleTagDisplayEscape(QKeyEvent* event);

    /// The text of the selected rows, in the caption's own format.
    QString getSelectText();
    /**
     * @brief What the right-hand popup is for (the Options menu switch).
     *
     * true: the popup follows the pointer for every row, like it always did.
     * false: it is only a preview for a row the list cannot show in full - a
     * sentence tag or one whose text is elided - and only while the pointer is
     * over that row *and* the row is selected.
     */
    void setEditPopupAlways(bool always);
    bool editPopupAlways() const { return m_editPopupAlways; }
    /// True when paint() has to elide this row's text (it does not fit).
    bool rowTextIsElided(const QModelIndex& index) const;
    /// The rule above, as one question - used by the click and hover paths.
    bool shouldShowEditPopup(const QModelIndex& index) const;
    /// Hides the magnified popup when the pointer really left it.
    bool eventFilter(QObject* watched,QEvent* event)override;
    /**
     * @brief Shows/hides the merge review entries in the context menu.
     *
     * The view has no merge policy, so the two entries only announce
     * "activate / deactivate the selected rows"; the host decides what that
     * means for `+ − M` (MERGE-07). Hidden by default, so gallery_info never
     * sees them.
     */
    void setMergeActionsVisible(bool visible);
    bool mergeActionsVisible() const { return m_mergeActionsVisible; }
    /**
     * @brief Shows/hides the wiki entries in the context menu.
     *
     * Like the merge entries, the view has no wiki policy: it only asks the
     * host to fetch or open the manager. Hidden by default so gallery_info never
     * sees them.
     */
    void setWikiActionsVisible(bool visible);
    bool wikiActionsVisible() const { return m_wikiActionsVisible; }
    /// Tag texts of the selected rows (or the current row when nothing is
    /// selected), top to bottom. Empty when the list shows nothing.
    QStringList selectedTagTexts() const;
public slots:
    void onViewClicked(const QModelIndex& index);
    void onViewDoubleClicked(const QModelIndex& index);
    void onViewContextMenu(const QPoint& pos);
    void onViewCurrentChanged(const QModelIndex& current,const QModelIndex& previous);
    void onModelReset();
signals:
    /// The shown caption went from saved to edited or back (DS-12).
    void dirtyChanged(bool dirty);
    /// One undo/redo step was applied (see teUndoStepInfo): the host can show
    /// the terse label and log the detail.
    void undoStepPerformed(bool redo,const QString& kind,const QString& label,const QString& detail);
    /**
     * @brief A merge chip (`+ − M`) was clicked (MERGE-07).
     *
     * The view has no merge policy - it only forwards what the delegate hit.
     * `core` is a raw pointer into the shown list; the host resolves it to the
     * shared_ptr through the list it already knows.
     */
    void mergeChipClicked(teTag* core,const QString& chipId);
    /// The pointer entered a merge chip; `globalPos` is its centre on screen.
    void mergeChipHovered(teTag* core,const QString& chipId,const QPoint& globalPos);
    /// The pointer left the merge chip (or the list) - close the popup.
    void mergeChipHoverLeft();
    /// The context menu asked to activate/deactivate the selected merge rows.
    void mergeActivateRequested(bool activate);
    /// Shift+F or the context menu asked to fetch wiki data. `full` is true for
    /// "fetch wiki"; thumbnail downloads are controlled by the Tag Wiki
    /// settings' "Don't fetch thumbnails".
    void wikiFetchRequested(bool full);
    /// The context menu asked to open the Tag Wiki manager at the clicked tag.
    void wikiOpenRequested(const QString& tag);
    /// Another row's wiki alias chip was clicked (`wiki:alias:*` or `wiki:more`).
    void wikiChipClicked(teTag* core,const QString& chipId);
    /// A row was clicked (the editor lists mirror the click into their reftag
    /// list so the same tag is scrolled to there).
    void tagClicked(teTag* core);
protected:
    void dropEvent(QDropEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    /// Hovering the list gives it the keyboard focus, so the list under the mouse
    /// is the one the keyboard talks to (its shortcuts and its type-to-search).
    /// This is how the widget based list behaved before the refactor.
    void enterEvent(QEnterEvent* event) override {
        setFocus();
        QListView::enterEvent(event);
    }
    /// Tracks the word under the pointer so the delegate can frame it.
    void mouseMoveEvent(QMouseEvent* event) override;
    /// The pointer left the list: no word is framed any more.
    void leaveEvent(QEvent* event) override;
    /**
     * @brief Remembers where the double click landed.
     *
     * QListView emits doubleClicked() from inside its own mouseDoubleClickEvent(),
     * so the position has to be recorded before the base class runs - by the time
     * the slot is called, the event is gone.
     */
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    /**
     * @brief Starts the inline editor, after deciding which word was hit.
     *
     * This is the only place every way into the editor goes through (the
     * DoubleClicked edit trigger, F2, "insert tag"), and it runs *before* the
     * delegate builds the editor - which is exactly when the preselection has to
     * be known. A view slot such as onViewDoubleClicked() runs after the editor
     * already exists, so it cannot influence its selection.
     */
    bool edit(const QModelIndex& index,EditTrigger trigger,QEvent* event) override;
    /// Moves the current row to the tag starting with what has been typed.
    /// Shared with the multi tag list, see type_search.h.
    void typeSearch(const QString& text);
    /// Draws its own drag pixmap and, more importantly, does not let Qt remove
    /// the dragged rows a second time (see the comment in the implementation).
    void startDrag(Qt::DropActions supportedActions) override;
private:
    static void sortRows(QVector<int>& rows);
    /// Selects the rows the moved tags live in now (drop bookkeeping): every
    /// moved core back into the selection, first one current and anchor.
    /// Returns the row of the first moved tag, or -1.
    int selectMovedCores(const QVector<std::shared_ptr<teTag>>& cores,int fallbackRow);
    /// Creates the model, delegate, menu, plain text window and popup.
    void createModelAndDelegate();
    /// Builds the context menu.
    void createMenu();
    /// Starts editing `row` (or opens the sentence window). `wordStart`/`wordLength`
    /// are the character range to preselect; negative means "select the whole tag".
    void startEditingRow(int row,int wordStart=-1,int wordLength=0);
    /// First character of the word under a viewport position, -1 when there is
    /// none (a gap between words, an elided text, or no row).
    int wordStartAt(const QModelIndex& index,const QPoint& pos) const;
    /// Stops framing the word of `row` (repaints the row it was on).
    void clearHoverWord();
    /// Erases every selected row.
    void eraseSelectedRows();
    /**
     * @brief Returns the viewport to `scroll` after a row change, keeping the
     *        current row visible with the least possible movement.
     *
     * Qt's currentChanged() calls scrollTo() with EnsureVisible whenever the
     * current row is reassigned, including the transient row a selection model
     * picks while a row is being removed and the row a snapshot re-selects
     * after an undo. Those calls run against a half-rebuilt layout and can
     * leave the view scrolled to the current row even though the user deleted
     * a tag at an unrelated offset. Restoring the offset first and then only
     * moving as far as the current row needs keeps deletion/undo in place.
     */
    void settleScrollToCurrent(int scroll);
    /// Repaints one row (delegate row-state changes do not repaint themselves).
    void repaintRow(int row);
    /// Drops a row that was left empty by the inline editor.
    void finishRowEdit(int row);
    /// Scrolls the popup away when the pointer left it (grace period).
    void scheduleTagDisplayHide();
    void tagDisplayHideTick();
    /// CaptionSource reports that a list it handed out is about to die.
    void onCaptionListGone(teTagList* list);

    TagListModel* m_model=nullptr;
    TagDelegate* m_delegate=nullptr;
    /// Context menu and its actions.
    QMenu* menu=nullptr;
    QAction *editAction=nullptr,*deleteAction=nullptr,*insertAction=nullptr,
            *insertBelowAction=nullptr,*cutAction=nullptr,*copyAction=nullptr,
            *pasteAction=nullptr;
    QAction* mergeActivateAction=nullptr;
    QAction* mergeDeactivateAction=nullptr;
    QAction* mergeSeparator=nullptr;
    bool m_mergeActionsVisible=false;
    QAction *fetchWikiAction=nullptr,*openWikiAction=nullptr,*wikiSeparator=nullptr;
    QString m_contextTagText;
    bool m_wikiActionsVisible=false;
    /// The popup's grace timer.
    QTimer* tagDisplayHideTimer=nullptr;
    /// Core that was current before a model reset (external changes rebuild the
    /// model, so the selection has to be restored by core).
    std::shared_ptr<teTag> m_currentCoreBeforeReset;
    /// Row to select as soon as the next list is loaded (kept across a reset).
    int m_pendingSelectionIndex=-1;
    /// Type-to-search state (see type_search.h).
    TypeSearch typeSearchState;
    /// See setEditPopupAlways(): false (the default) limits the popup to a
    /// preview of a selected sentence / elided tag; the program turns it on from
    /// its own setting.
    bool m_editPopupAlways=false;
    /// Set while the destructor runs: clear() must not emit dirtyChanged any more
    /// (the host may already be half destroyed and still connected).
    bool m_destructing=false;
    /// Row the Shift range starts at; painted with the main-selection colours.
    int m_anchorRow=-1;
    /// Where the last double click landed (viewport coordinates); (-1,-1) when
    /// there was none. Read by onViewDoubleClicked to preselect a word.
    QPoint m_doubleClickPos{-1,-1};
    /// Who builds the popup and the long-text window; may be null.
    TagViewHost* m_viewHost=nullptr;
};

#endif // TAGLISTVIEW_H
