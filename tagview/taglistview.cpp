#include "taglistview.h"
#include "menustyle.h"
#include "tag.h"
#include "taglistmodel.h"
#include "tagmarks.h"
#include "fonts.h"
#include "svgicon.h"

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QDrag>
#include <QDropEvent>
#include <QKeyEvent>
#include <QMenu>
#include <QMimeData>
#include <QMouseEvent>
#include <QScrollBar>
#include <QTimer>
#include <QFile>
#include <QTextStream>

size_t TagListView::size() const{
    if(showing_list)
        return showing_list->size();
    return 0;
}

std::shared_ptr<teTag> TagListView::currentCore() const
{
    if(!this)
        return nullptr;
    const QModelIndex index = this->currentIndex();
    if(!index.isValid())
        return nullptr;
    teTag* raw = index.data(TagListModel::TagCoreRole).value<teTag*>();
    if(!raw)
        return nullptr;
    // Recover the owning shared_ptr through the tag list itself, which is the
    // only place that owns these tags.
    if(showing_list){
        for(const std::shared_ptr<teTag>& core:*showing_list)
            if(core.get()==raw)
                return core;
    }
    return nullptr;
}

void TagListView::scrollToTop()
{
    if(this&&this->verticalScrollBar())
        this->verticalScrollBar()->setValue(0);
}

void TagListView::selectAllRows()
{
    if(this&&m_model&&m_model->rowCount()>0)
        this->selectAll();
}

void TagListView::moveCurrentRow(int delta)
{
    if(!this||!m_model||m_model->rowCount()<=0)
        return;
    const QModelIndex current=this->currentIndex();
    if(!current.isValid()){
        // Nothing is current yet: the first arrow press lands on an end row.
        const int row=delta>0?0:m_model->rowCount()-1;
        const QModelIndex index=m_model->index(row,0);
        this->setCurrentIndex(index);
        this->selectionModel()->select(index,QItemSelectionModel::ClearAndSelect|QItemSelectionModel::Rows);
        this->scrollTo(index,QAbstractItemView::EnsureVisible);
        return;
    }
    const int row=qBound(0,current.row()+delta,m_model->rowCount()-1);
    if(row==current.row())
        return;                             // already at that end
    const QModelIndex index=m_model->index(row,0);
    this->setCurrentIndex(index);
    this->selectionModel()->select(index,QItemSelectionModel::ClearAndSelect|QItemSelectionModel::Rows);
    this->scrollTo(index,QAbstractItemView::EnsureVisible);
    setAnchorRow(row);                      // a plain move restarts the range
}

void TagListView::setAnchorRow(int row)
{
    if(!m_delegate||!m_model||row==m_anchorRow)
        return;
    const int old=m_anchorRow;
    m_anchorRow=row;
    m_delegate->setAnchorRow(row);
    repaintRow(old);
    repaintRow(row);
}

void TagListView::repaintRow(int row)
{
    if(m_model&&row>=0&&row<m_model->rowCount())
        update(m_model->index(row,0));
}

/**
 * @brief Ctrl+↑/↓: the cursor walks, the selection stays where it was.
 *
 * The row that was selected before the move keeps its selection; only the
 * *current* row moves, so a following Shift+↑/↓ extends from the new position.
 * The anchor follows the cursor here: Ctrl jumps to a spot, Shift then selects
 * from there - and the previous cursor row just loses its highlight ("Ctrl
 * neither deselects the selected tags nor selects the one it left").
 */
void TagListView::moveCursorRow(int delta)
{
    if(!this||!m_model||m_model->rowCount()<=0)
        return;
    const QModelIndex current=this->currentIndex();
    int row;
    if(!current.isValid())
        row=delta>0?0:m_model->rowCount()-1;
    else
        row=qBound(0,current.row()+delta,m_model->rowCount()-1);
    const QModelIndex index=m_model->index(row,0);
    // Current command only: no row is selected or deselected by the move.
    this->selectionModel()->setCurrentIndex(index,QItemSelectionModel::Current);
    this->scrollTo(index,QAbstractItemView::EnsureVisible);
    setAnchorRow(row);
}

/**
 * @brief Shift+↑/↓: every row from the main selection to the new row joins in.
 *
 * Rows are added, never removed: holding the key walks a contiguous block, the
 * same way the widget based list's setSelectRange() behaves when it is fed one
 * row at a time.
 */
void TagListView::extendCurrentRow(int delta)
{
    if(!this||!m_model||m_model->rowCount()<=0)
        return;
    const QModelIndex current=this->currentIndex();
    if(!current.isValid()){
        moveCurrentRow(delta);              // no anchor yet: act like a plain move
        return;
    }
    if(m_anchorRow<0)
        setAnchorRow(current.row());        // first Shift press: anchor is here
    const int row=qBound(0,current.row()+delta,m_model->rowCount()-1);
    if(row==current.row())
        return;                             // already at that end
    const int step=delta>0?1:-1;
    QItemSelection added;
    for(int i=current.row()+step;i!=row+step;i+=step)
        added.select(m_model->index(i,0),m_model->index(i,0));
    this->selectionModel()->select(added,QItemSelectionModel::Select|QItemSelectionModel::Rows);
    const QModelIndex index=m_model->index(row,0);
    this->selectionModel()->setCurrentIndex(index,QItemSelectionModel::Current);
    this->scrollTo(index,QAbstractItemView::EnsureVisible);
    // The anchor stays where the range started: the main-selection look must
    // not walk to the moving end of the range.
}

// --------------------------------------------------------------- selection

void TagListView::setSelectCurrentCore(std::shared_ptr<teTag> core,bool ifclear)
{
    if(!m_model||!this)
        return;
    if(!core){
        // Same as setSelectCurrent(nullptr) in the widget based list: clear.
        // setCurrentIndex(invalid) is a no-op in Qt, so the current row is
        // cleared through the selection model.
        if(QItemSelectionModel* selection = this->selectionModel()){
            selection->clearCurrentIndex();
            selection->clearSelection();
        }
        return;
    }
    const int row = m_model->rowOf(core.get());
    if(row<0)
        return;                         // not in this list: leave the selection alone
    const QModelIndex index = m_model->index(row,0);
    if(ifclear){
        this->clearSelection();
        // setCurrentIndex() (QAbstractItemView) would clear the selection too;
        // set the current index only and let the select() below decide.
        this->selectionModel()->setCurrentIndex(index,QItemSelectionModel::NoUpdate);
        this->selectionModel()->select(index,QItemSelectionModel::ClearAndSelect|QItemSelectionModel::Rows);
    }else{
        // Same meaning as the widget based list: the previous current becomes an
        // additional selection, the new one is current, and the rest of the
        // selection is kept (Shift/Ctrl navigation depends on this).
        const QModelIndex old=this->currentIndex();
        if(old.isValid()&&old!=index)
            this->selectionModel()->select(old,QItemSelectionModel::Select|QItemSelectionModel::Rows);
        // NoUpdate only: setCurrentIndex() would clear the
        // selection, and a ref list mirroring a click into this list would drop the
        // Shift range.
        this->selectionModel()->setCurrentIndex(index,QItemSelectionModel::NoUpdate);
        this->selectionModel()->select(index,QItemSelectionModel::Select|QItemSelectionModel::Rows);
    }
    setAnchorRow(row);                  // the new current row is the new anchor
    this->scrollTo(index,QAbstractItemView::EnsureVisible);
}

void TagListView::settleScrollToCurrent(int scroll)
{
    if(!this||!verticalScrollBar())
        return;
    const QModelIndex index=currentIndex();
    if(!index.isValid())
        return;
    QScrollBar* bar=verticalScrollBar();
    bar->setValue(qBound(bar->minimum(),scroll,bar->maximum()));
    // visualRect() executes a pending items layout, so the rect describes the
    // list as it is now (after the removal/insertion/reorder) at this offset.
    const QRect rect=visualRect(index);
    if(!rect.isValid())
        return;
    const QRect area=viewport()->rect();
    int target=bar->value();
    if(rect.top()<area.top())
        target+=rect.top()-area.top();
    else if(rect.bottom()>area.bottom())
        target+=rect.bottom()-area.bottom()+1;
    bar->setValue(qBound(bar->minimum(),target,bar->maximum()));
}

void TagListView::setSelectCore(std::shared_ptr<teTag> core)
{
    if(!m_model||!this)
        return;
    const int row = m_model->rowOf(core.get());
    if(row<0)
        return;
    this->selectionModel()->select(m_model->index(row,0),
                                     QItemSelectionModel::Select|QItemSelectionModel::Rows);
}

int TagListView::setUnselectCore(std::shared_ptr<teTag> core)
{
    if(!m_model||!this)
        return 0;
    if(!core){
        const int count = int(this->selectionModel()->selectedRows().size());
        this->clearSelection();
        return count;
    }
    const int row = m_model->rowOf(core.get());
    if(row<0)
        return 0;
    this->selectionModel()->select(m_model->index(row,0),
                                     QItemSelectionModel::Deselect|QItemSelectionModel::Rows);
    return 1;
}

int TagListView::setSelectRangeCore(std::shared_ptr<teTag> core,bool ifclear)
{
    if(!m_model||!this)
        return 0;
    const int row = m_model->rowOf(core.get());
    const QModelIndex current = this->currentIndex();
    if(row<0||!current.isValid())
        return 0;
    if(ifclear)
        this->clearSelection();
    // Same as the widget based list: select from the current tag to this one.
    const int first = std::min(current.row(),row);
    const int last  = std::max(current.row(),row);
    QItemSelection selection;
    selection.select(m_model->index(first,0),m_model->index(last,0));
    this->selectionModel()->select(selection,QItemSelectionModel::Select|QItemSelectionModel::Rows);
    return last-first+1;
}

bool TagListView::isCoreSelected(std::shared_ptr<teTag> core) const
{
    if(!m_model||!this||!core)
        return false;
    const int row = m_model->rowOf(core.get());
    if(row<0)
        return false;
    return this->selectionModel()->isSelected(m_model->index(row,0));
}

void TagListView::ensureCoreVisible(std::shared_ptr<teTag> core)
{
    if(!m_model||!this||!core)
        return;
    const int row = m_model->rowOf(core.get());
    if(row<0)
        return;
    this->scrollTo(m_model->index(row,0),QAbstractItemView::EnsureVisible);
}

QPoint TagListView::tagDisplayAnchor(std::shared_ptr<teTag> core) const
{
    if(!m_model||!this||!core)
        return QCursor::pos();
    const int row = m_model->rowOf(core.get());
    if(row<0)
        return QCursor::pos();
    const QRect rect = this->visualRect(m_model->index(row,0));
    if(!rect.isValid()||rect.isEmpty())
        return QCursor::pos();
    // Right edge of the view, at the height of that row.
    return this->viewport()->mapToGlobal(QPoint(this->viewport()->width(),rect.center().y()));
}

QString TagListView::getSelectText(){
    // The clipboard has to carry exactly what saving the caption would write:
    // tags joined with ", ", sentences on their own line, brackets kept glued to
    // their word. Joining rows with newlines would lose all
    // of that; the widget based list uses the same serializer.
    QVector<std::shared_ptr<teTag>> cores;
    if(m_model&&this){
        QModelIndexList rows = this->selectionModel()->selectedRows();
        std::sort(rows.begin(),rows.end(),[](const QModelIndex&a,const QModelIndex&b){return a.row()<b.row();});
        if(rows.isEmpty()&&this->currentIndex().isValid())
            rows.append(this->currentIndex());    // nothing selected: the current row
        cores.reserve(rows.size());
        for(const QModelIndex& index:rows){
            if(teTag* raw = index.data(TagListModel::TagCoreRole).value<teTag*>())
                if(showing_list)
                    cores.push_back(showing_list->shareAt(index.row()));
        }
    }
    return serializePieces(cores.size(),[&](int i) -> std::shared_ptr<teTag> {
        return cores[i];
    },true);
}

void TagListView::tagErase(int index){    hideTagDisplay();
    if(!showing_list||!m_model||index<0||index>=int(showing_list->size())){
        telog(QString("[TagListView::tagErase] index %1 out of range").arg(index));
        return;
    }
    // The view keeps the current row on a neighbour of the erased one.
    const int scroll = verticalScrollBar()?verticalScrollBar()->value():0;
    const int current = this->currentIndex().isValid()?this->currentIndex().row():-1;
    if(!m_model->eraseTag(index))
        return;
    const int rows = m_model->rowCount();
    if(rows>0&&(current==index||current<0)){
        const int next = index<rows?index:rows-1;
        setSelectCurrentCore(showing_list->shareAt(next));
    }
    settleScrollToCurrent(scroll);
    // No scrollToTop() here: deleting a tag must not throw the list back to the
    // first row, which makes cleaning up a long caption impossible (the row the
    // user is working on is gone after every delete). The model removes its rows
    // through beginRemoveRows/endRemoveRows, so the viewport keeps its offset on
    // its own, and setSelectCurrentCore() only scrolls as far as the neighbour
    // needs (EnsureVisible).
}

void TagListView::tagErase(std::shared_ptr<teTag>tag){
    if(!showing_list||!m_model)
        return;
    const int scroll = verticalScrollBar()?verticalScrollBar()->value():0;
    const int current = this->currentIndex().isValid()?this->currentIndex().row():-1;
    if(tag==nullptr&&m_model->rowCount()==0)
        return;
    if(tag==nullptr){
        // "erase the selection": the current row plus every selected row.
        QModelIndexList selected = this->selectionModel()->selectedRows();
        if(selected.isEmpty()&&current>=0)
            selected.append(m_model->index(current,0));
        QVector<int> indexes;
        indexes.reserve(selected.size());
        for(const QModelIndex& index:selected)
            indexes.append(index.row());
        std::sort(indexes.begin(),indexes.end(),std::greater<int>());
        QStringList erased;
        for(int row:indexes){
            if(row>=0&&row<int(showing_list->size())){
                erased.append(static_cast<QString>(*showing_list->shareAt(row)));
                m_model->eraseTag(row);
            }
        }
        if(!erased.isEmpty())
            telog(QString("[teTagListWidget] erased %1 tag(s): %2")
                      .arg(erased.size()).arg(erased.join(QStringLiteral(", "))));
        const int left = m_model->rowCount();
        if(left>0){
            // After deletion, the following tag: will be selected first. The neighbors below the deleted row will come up and fall into the same
            // On the line number; only when deleted to the end of the list (nothing below) does it fall to the line above.
            setSelectCurrentCore(showing_list->shareAt(std::clamp(current<0?0:current,0,left-1)));
        }
        // The viewport keeps its offset (see tagErase(int)).
        settleScrollToCurrent(scroll);
        return;
    }
    const int pos = showing_list->find(tag);
    if(pos<0){
        telog("[TagListView::tagErase]:tag not exist");
        return;
    }
    if(!m_model->eraseTag(pos))
        return;
    const int left = m_model->rowCount();
    if(left>0&&pos==current)
        setSelectCurrentCore(showing_list->shareAt(pos<left?pos:left-1));
    // No scrollToTop() here either: the caller is deleting one tag, not loading a
    // new caption (MainWindow does that explicitly).
    settleScrollToCurrent(scroll);
}


void TagListView::retire(std::shared_ptr<teTag> tag)
{
    // The tag list owns the tags, so it owns retirement; this only forwards.
    if(showing_list)
        showing_list->retire(tag);
}

void TagListView::tagEdit(std::shared_ptr<teTag>tag, QString text,int removeDuplicate,bool ifemit){
    if(!showing_list)
        return;
    if(showing_list->edit(tag,text,removeDuplicate,ifemit)==-1&&removeDuplicate==1)
        tagErase(tag);
}

void TagListView::startEditingRow(int row,int wordStart,int wordLength)
{
    if(!m_model||row<0||row>=m_model->rowCount())
        return;
    const QModelIndex index = m_model->index(row,0);
    auto* raw = index.data(TagListModel::TagCoreRole).value<teTag*>();
    if(raw&&raw->type==teTag::sentence){
        // Sentences are edited in the program's long-text window; the view only
        // knows the tag core, the host owns the window.
        hideTagDisplay();
        if(m_viewHost&&showing_list)
            if(std::shared_ptr<teTag> core=showing_list->shareAt(row))
                m_viewHost->editLongText(this,core);
        return;
    }
    // The editor opens with a selection: the word that was double-clicked (plus
    // its trailing space) when there was one, the whole tag otherwise. A caller
    // with no word (F2, insert) must not overwrite a range edit() already worked
    // out for this very double click - it runs in the same gesture, and the mouse
    // position is gone by then.
    if(m_delegate&&wordStart>=0)
        m_delegate->setPendingWordSelection(wordStart,wordLength);
    clearHoverWord();
    this->setCurrentIndex(index);
    // Base class on purpose: this path already decided the range, and going
    // through the reimplemented edit() again would let it decide a second time -
    // with no mouse position left, it would overwrite the range with "everything".
    QListView::edit(index,AllEditTriggers,nullptr);
}

void TagListView::tagEditCore(std::shared_ptr<teTag> core)
{
    hideTagDisplay();
    if(!core||!m_model)
        return;
    const int row = m_model->rowOf(core.get());
    if(row>=0)
        startEditingRow(row);
}

void TagListView::tagInsertAbove(bool edit,std::shared_ptr<teTag>newtag,int removeDuplicate){
    if(!showing_list||!m_model)
        return;
    if(newtag==nullptr){
        newtag=std::make_shared<teTag>();
        removeDuplicate=2;
    }
    const int current = this->currentIndex().isValid()?this->currentIndex().row():-1;
    const int row = current<0?0:current;
    if(m_model->insertTag(row,newtag,removeDuplicate)<0)
        return;
    // The editors may have merged the new tag into an existing one (they run from
    // the insertion's announcement), so find where it is now instead of trusting
    // the row we asked for.
    const int inserted = m_model->rowOf(newtag.get());
    if(inserted<0)
        return;                                 // merged away: nothing to select
    setSelectCurrentCore(newtag);
    if(edit){
        startEditingRow(inserted);
        // The empty tag only earns its place while it is being typed into. If
        // the editor refused to open (another editor was up, the delegate
        // declined), nothing would ever finish the row and Ctrl+W Esc left an
        // empty tag sitting in the list - drop it right here.
        if(state()!=QAbstractItemView::EditingState)
            finishRowEdit(inserted);
    }
}

void TagListView::tagInsertBelow(bool edit,std::shared_ptr<teTag>newtag,int removeDuplicate){
    if(!showing_list||!m_model)
        return;
    if(newtag==nullptr){
        newtag=std::make_shared<teTag>();
        removeDuplicate=2;
    }
    const int current = this->currentIndex().isValid()?this->currentIndex().row():-1;
    const int row = current<0?m_model->rowCount():current+1;
    if(m_model->insertTag(row,newtag,removeDuplicate)<0)
        return;
    const int inserted = m_model->rowOf(newtag.get());
    if(inserted<0)
        return;                                 // merged away: nothing to select
    setSelectCurrentCore(newtag);
    if(edit){
        startEditingRow(inserted);
        if(state()!=QAbstractItemView::EditingState)
            finishRowEdit(inserted);            // see tagInsertAbove
    }
}

namespace {
QStringList tagTextsOf(teTagList* list)
{
    QStringList out;
    if(!list)
        return out;
    for(int i=0;i<list->size();++i)
        if(const std::shared_ptr<teTag> tag=list->shareAt(i))
            out << static_cast<QString>(*tag);
    return out;
}
} // namespace

void TagListView::keyPressEvent(QKeyEvent *event) {
    if(!showing_list) return;
    if(handleTagDisplayEscape(event))
        return;
    if(event->key()==Qt::Key_Escape){
        // Esc with no editor up: an empty current row (a Ctrl+W whose editor
        // went away without finishing) is not worth keeping. The editor takes
        // its own Esc - this only sees the view once the editor is gone.
        if(state()!=QAbstractItemView::EditingState){
            const QModelIndex current=currentIndex();
            if(current.isValid()){
                const auto core=showing_list->shareAt(current.row());
                if(core&&static_cast<QString>(*core).trimmed().isEmpty()){
                    finishRowEdit(current.row());
                    event->accept();
                    return;
                }
            }
        }
    }
    if (event->matches(QKeySequence::SelectAll)) {
        selectAllRows();
    } else if (((event->key() == Qt::Key_W && (event->modifiers() == Qt::ControlModifier
                                              || event->modifiers() == Qt::ShiftModifier))
                ||event->key() == Qt::Key_F4)) {
        tagInsertAbove();
    } else if (((event->key() == Qt::Key_D && (event->modifiers() == Qt::ControlModifier
                                              || event->modifiers() == Qt::ShiftModifier))
                ||event->key() == Qt::Key_Delete)) {
        tagErase();
        if(this)
            this->setFocus();
    } else if (event->key() == Qt::Key_Up || event->key() == Qt::Key_Down) {
        // ↑ / ↓ walk the list. The base handler is never called (this override
        // does not delegate), so without this the arrows did nothing at all.
        // Shift extends the selection from the main selection point; Ctrl moves
        // the cursor and keeps the selection where it was.
        const int delta=event->key()==Qt::Key_Up?-1:1;
        const Qt::KeyboardModifiers modifiers=event->modifiers();
        if(modifiers&Qt::ControlModifier)
            moveCursorRow(delta);
        else if(modifiers&Qt::ShiftModifier)
            extendCurrentRow(delta);
        else
            moveCurrentRow(delta);
        event->accept();
    } else if (event->key() == Qt::Key_Enter||event->key() == Qt::Key_Return) {
        tagEditCore(currentCore());
    } else if ((event->key() == Qt::Key_E && event->modifiers() == Qt::ControlModifier)||event->key() == Qt::Key_F2) {
        tagEditCore(currentCore());
    } else if (event->key() == Qt::Key_X && event->modifiers() == Qt::ControlModifier) {
        cut();
    } else if (event->key() == Qt::Key_C && event->modifiers() == Qt::ControlModifier) {
        copy();
    } else if (event->key() == Qt::Key_V && event->modifiers() == Qt::ControlModifier) {
        paste();
    } else if (event->key() == Qt::Key_F5) {
        // Hidden shortcuts: F5 re-reads the list (the editors merge), Shift/Ctrl+F5
        // discards the edits and reads the caption file again.
        const Qt::KeyboardModifiers m=event->modifiers();
        if(m&(Qt::ShiftModifier|Qt::ControlModifier))
            rereadCaptionFile();
        else
            rereadListForMerge();
        event->accept();
    } else if (event->key() == Qt::Key_F
               && (event->modifiers() == Qt::ShiftModifier
                   || event->modifiers() == Qt::ControlModifier)) {
        emit wikiFetchRequested(true);
        event->accept();
    } else if (TypeSearch::isSearchKey(event)) {
        // A plain printable key searches the list: typing "solo" walks the rows
        // to the tag that starts with it. Qt's own search cannot be reached from
        // here (this override never calls the base class), so it is done by hand.
        typeSearch(event->text());
        event->accept();
    } else {
        event->ignore();        // the view handles everything else
    }
}

void TagListView::rereadListForMerge()
{
    if(!showing_list)
        return;
    if(m_delegate)
        m_delegate->stopEditing();
    hideTagDisplay();
    const QStringList before=tagTextsOf(showing_list);
    if(m_editorHost)
        m_editorHost->readAll(showing_list);
    if(m_model)
        m_model->refreshAll();
    refreshDecorations();
    const QStringList after=tagTextsOf(showing_list);
    if(before!=after){
        // The editors merged / rewrote tags: that is a change the caption file
        // does not have yet, so the list counts as edited from here on.
        if(showing_list->isSaved){
            showing_list->isSaved=false;
            emit dirtyChanged(true);
        }
        m_anchorRow=-1;
        if(m_delegate)
            m_delegate->setAnchorRow(-1);
        if(m_model)
            m_model->refreshAll();
    }
}

void TagListView::rereadCaptionFile()
{
    if(!showing_list||m_imagePath.isEmpty())
        return;
    const QString imagePath=m_imagePath;
    if(m_delegate)
        m_delegate->stopEditing();
    hideTagDisplay();
    typeSearchState.reset();
    const QString path=m_captionSource?m_captionSource->captionPathFor(m_imagePath):QString();
    QString content;
    if(!path.isEmpty()){
        QFile file(path);
        if(file.open(QIODevice::ReadOnly|QIODevice::Text)){
            QTextStream in(&file);
            in.setEncoding(QStringConverter::Utf8);
            content=in.readAll();
        }
    }
    // Discard every in-memory edit (and the undo history) and rebuild the list
    // from the caption text.
    {
        teTagList::ChangeSuppressor suppressor(showing_list);
        showing_list->clear();
        const auto pieces=splitTextToPieces(content);
        for(const auto& piece:pieces)
            if(!piece.text.isEmpty())
                showing_list->initialize_push_back(piece.text,piece.sentence);
        showing_list->isTagsLoaded=true;
        showing_list->isSaved=true;
    }
    // Detach the model/editors and reset the row state, then attach the same list
    // again: reloading in place would leave the view painted with the old rows
    // until the cursor sweeps over them. clear() forgets showing_list, so
    // the list has to be kept here.
    teTagList* reloadList=showing_list;
    clear();
    m_imagePath=imagePath;
    load(reloadList);
    emit dirtyChanged(false);
}

void TagListView::typeSearch(const QString &text){
    TagListModel* list = tagModel();
    if(!list)
        return;
    typeSearchState.search(this,list->rowCount(),currentIndex().row(),[list](int row){
        teTag* tag = list->tagAt(row);
        return tag?static_cast<QString>(*tag):QString();
    },text);
}

void TagListView::onCaptionListGone(teTagList *list){
    if(!list||list!=showing_list)
        return;
    // The list the view was showing is dying with its picture: clear() drops
    // every pointer before it becomes dangling and tells the editors to let go.
    clear();
}

void TagListView::refreshDecorations()
{
    if(!showing_list)
        return;
    for(const std::shared_ptr<teTag>& tag:showing_list->getTags())
        refreshTagDecoration(tag);
    // The editors keep their own widgets; they recompute and re-style their tags.
    if(m_editorHost)
        m_editorHost->refreshDecorations();
    if(m_model)
        m_model->refreshAll();
}

void TagListView::load(teTagList*newlist){
    hideTagDisplay();
    // Half typed word of the previous list: a new list must not be searched with
    // the old list's prefix (switching pictures by mouse and typing again within
    // the keyboard input interval would otherwise match the wrong rows).
    typeSearchState.reset();
    showing_list=newlist;
    if(!showing_list){
        // Detach the model while the caller still owns a live list (or none).
        if(m_model)
            m_model->setTagList(nullptr);
        if(!m_destructing)
            emit dirtyChanged(false);
        return;
    }
    // One place to learn that the shown caption changed (DS-12). The list is
    // reconnected on every load because clear() disconnects it.
    auto announceDirty=[this]{
        if(!m_destructing)
            emit dirtyChanged(isDirty());
    };
    connect(showing_list,&teTagList::tagEdited,this,announceDirty);
    connect(showing_list,&teTagList::tagErased,this,announceDirty);
    connect(showing_list,&teTagList::tagInserted,this,announceDirty);
    connect(showing_list,&teTagList::tagMoved,this,announceDirty);
    // No teTagList::load() here any more: that is what built one widget per tag
    // Neither the tags nor their words have a widget table any more: widgets
    // belong to the list that shows them (teTagListWidgetBase keeps the table) and
    // this list shows rows, so there is nothing to flag or unload here.
    const int tmpSelectIndex=m_pendingSelectionIndex;
    m_model->setTagList(showing_list);
    // The editors read the list here, before the selection is restored: reading
    // may merge tags, which rebuilds rows, and a row index chosen before that
    // would point at whatever moved into its place.
    if(m_editorHost){
        m_editorHost->readAll(showing_list);
    }
    // No editor host means "no decorations": the view does not know the registry.
    // A program that wants marks installs TagDecorationHost (dataset manager) or
    // its own editors (tqe's DecorationControl).

    if(tmpSelectIndex>-1&&m_model->rowCount()>0){
        const int row = std::min(tmpSelectIndex,m_model->rowCount()-1);
        setSelectCurrentCore(showing_list->shareAt(row));
    }
    // A freshly loaded list is never dirty, even when the previous one was.
    if(!m_destructing)
        emit dirtyChanged(false);
}

void TagListView::setCaptionSource(CaptionSource *source)
{
    m_captionSource=source;
    if(m_captionSource)
        // The source may outlive this view (the window keeps it until the last
        // picture is gone), so the handler must not reach a destroyed view. A
        // QPointer turns that into a null check instead of a crash.
        m_captionSource->setListGoneHandler([view=QPointer<TagListView>(this)](teTagList* list){
            if(view)
                view->onCaptionListGone(list);
        });
}

void TagListView::loadCaption(const QString &imagePath)
{
    if(imagePath.isEmpty()){
        closeCaption();
        return;
    }
    if(imagePath==m_imagePath&&showing_list)
        return;                     // already showing this image
    clear();
    m_imagePath=imagePath;
    if(!m_captionSource)
        return;
    if(teTagList* list=m_captionSource->open(imagePath))
        load(list);
}

void TagListView::closeCaption()
{
    clear();            // also forgets the image path
}

void TagListView::clear(teTagList *in){
    hideTagDisplay();
    // Editing state of the view's inline editor belongs to the old list: end it,
    // otherwise its suggestion box outlives the picture (Qt hides the editor as
    // a plain QWidget, which leaves the box on screen).
    if(m_delegate)
        m_delegate->stopEditing();
    if(in==showing_list||in==nullptr){
        m_imagePath.clear();
        if(m_model)
            m_model->setTagList(nullptr);
        if(showing_list){
            // No flag to clear any more: widgets belong to the list that shows
            // them, and this one never had any.
            disconnect(showing_list,0,this,0);
        }
        showing_list=nullptr;
        m_currentCoreBeforeReset.reset();
        m_anchorRow=-1;                     // no rows: the range start is gone too
        if(m_delegate){
            m_delegate->setAnchorRow(-1);
            m_delegate->setCursorRow(-1);
        }
        // The editors hold the list they last read (their own connectedList) and
        // touch it on the next read. Clearing the view is the moment they have to
        // let go: the picture may delete its list right after this, and the next
        // unloadList() would disconnect from freed memory.
        if(m_editorHost)
            m_editorHost->clearAll();
    }
    if(!m_destructing)
        emit dirtyChanged(false);
}

teTagWidgetBase* TagListView::taginsert(int index, std::shared_ptr<teTag>in_tag,int removeDuplicate,bool select){
    if(!showing_list||!m_model)
        return nullptr;
    while(index<0)
        index+=int(showing_list->size())+1;
    const int row = m_model->insertTag(index,in_tag,removeDuplicate);
    if(row<0){
        // The tag was never part of the list, so nothing may be recorded on the
        // undo stack for it. Rejected tags are destroyed like before, which is
        // what tells the editors that linked to it to let go.
        if(in_tag)
            in_tag->teemit(teCallbackType::destroy);
        return nullptr;
    }
    if(select)
        setSelectCurrentCore(in_tag);
    return nullptr;                     // no widget per tag any more
}
namespace {
/// While a snapshot is being applied the editors must not merge anything: the
/// snapshot is a state the user had, and re-merging it would undo the undo (a
/// merge that is undone would immediately happen again on the re-read). The
/// switch lives in the editor host now - tqe keeps it as a global, a program
/// without editors does not have one at all.
class SnapshotGuard{
public:
    explicit SnapshotGuard(TagEditorHost* host)
        :m_host(host),m_saved(host?host->mergeEnabled():true)
    {
        if(m_host)
            m_host->setMergeEnabled(false);
    }
    ~SnapshotGuard(){
        if(m_host)
            m_host->setMergeEnabled(m_saved);
    }
    SnapshotGuard(const SnapshotGuard&)=delete;
    SnapshotGuard& operator=(const SnapshotGuard&)=delete;
private:
    TagEditorHost* m_host;
    bool m_saved;
};
}

/**
 * @brief Puts the list content back to `snapshot` and makes everyone re-read.
 *
 * The tags are rebuilt, so this is a heavier operation than per-tag undo, but
 * also the only correct one: a gesture can touch several tags (a merge rewrites
 * one and erases another), and replaying the individual operations left the
 * list half merged whenever one of them no longer applied. Rebuilding also
 * means the editors can simply be asked to read the list again, which is the
 * same path a freshly loaded picture takes.
 */

void TagListView::applySnapshot(const teTagSnapshotList& snapshot)
{
    if(!showing_list||!m_model)
        return;
    // The snapshot is applied through the list's ordinary row operations: the model
    // keeps its row bookkeeping, the editors see the destroy / insert callbacks
    // they always see, and the widget pool hands its widgets back on the way out.
    // Rebuilding the tags behind the model's back would leave its views looking
    // at tags that are no longer in the list.
    teTagList::ChangeSuppressor suppress(showing_list);     // this is not an edit
    SnapshotGuard guard(m_editorHost);                                    // and it must not merge
    hideTagDisplay();
    if(m_delegate)
        m_delegate->stopEditing();
    // The selection is a property of the view, not of the state being restored:
    // keep it on the same tag when that tag survives the step.
    const std::shared_ptr<teTag> selected=currentCore();
    const int scroll = verticalScrollBar()?verticalScrollBar()->value():0;

    // Only what differs is touched. A snapshot that differs in one tag - which is
    // what an undo almost always is - costs one erase and one insert, instead of
    // rebuilding a list of sixty.
    const QVector<std::shared_ptr<teTag>> current=showing_list->getTags();
    QVector<bool> kept(current.size(),false);
    QVector<std::shared_ptr<teTag>> target;
    target.reserve(snapshot.size());
    for(const teTagSnapshot& one : snapshot){
        std::shared_ptr<teTag> found;
        for(int i=0;i<current.size();++i){
            if(kept[i]||current[i]->wordTexts()!=one.words)
                continue;
            kept[i]=true;
            found=current[i];
            // The words match, the rest comes from the snapshot (a fake edit clears
            // the merge mark without changing a word).
            found->type=teTag::teTagType(one.type);
            found->weight=one.weight;
            found->mergeSuppressed=one.mergeSuppressed;
            // Merge provenance travels with the state: an undo that crosses a
            // merge has to bring back the `M` record, not just the text.
            found->mergeOrigin=one.mergeOrigin;
            found->mergeState=TagMergeState(one.mergeState);
            found->mergeActive=one.mergeActive;
            found->mergeRecord=one.mergeRecord;
            break;
        }
        target.append(found);                   // nullptr: this one has to be built
    }

    // Tags the snapshot does not contain: erase them (from the end, so the row
    // indexes of the ones still to be looked at stay valid).
    for(int i=int(current.size())-1;i>=0;--i){
        if(kept[i])
            continue;
        const int row=showing_list->find(current[i]);
        if(row>=0)
            tagErase(row);
    }
    // Tags the snapshot has and the list does not: build and insert them. Neither
    // the insert nor the erase above may move the selection (an insert selects by
    // default): the one the user had is restored at the end.
    for(int i=0;i<target.size();++i){
        if(target[i])
            continue;
        auto tag=std::make_shared<teTag>();
        for(const QString& word : snapshot[i].words)
            tag->words.append(new teWord{word});
        tag->type=teTag::teTagType(snapshot[i].type);
        tag->weight=snapshot[i].weight;
        tag->mergeSuppressed=snapshot[i].mergeSuppressed;
        tag->mergeOrigin=snapshot[i].mergeOrigin;
        tag->mergeState=TagMergeState(snapshot[i].mergeState);
        tag->mergeActive=snapshot[i].mergeActive;
        tag->mergeRecord=snapshot[i].mergeRecord;
        target[i]=tag;
        taginsert(int(showing_list->size()),tag,0,false);
    }
    // The set is right; the order may not be. Setting it is one assignment plus a
    // refresh - the editors' own lists keep their own order and are not touched.
    bool ordered=true;
    const QVector<std::shared_ptr<teTag>> now=showing_list->getTags();
    for(int i=0;i<target.size()&&i<now.size();++i){
        if(now[i]!=target[i]){
            ordered=false;
            break;
        }
    }
    if(!ordered){
        showing_list->reorderTo(target);
        m_model->notifyExternalReorder();
    }
    if(selected&&showing_list->find(selected)>=0)
        setSelectCurrentCore(selected);
    settleScrollToCurrent(scroll);
    // The state the next step starts from is what is on screen now.
    showing_list->syncUndoBaseline();
    showing_list->isSaved=false;
}

bool TagListView::canUndo() const{
    return showing_list&&showing_list->canUndo();
}

bool TagListView::canRedo() const{
    return showing_list&&showing_list->canRedo();
}

void TagListView::undo(){
    if(!showing_list)
        return;
    // The list consumes the step and hands out the state to restore; an open
    // gesture belongs to this undo (see teTagList::takeUndoSnapshot).
    teTagSnapshotList before;
    teUndoStepInfo info;
    if(showing_list->takeUndoSnapshot(before,&info)){
        applySnapshot(before);
        emit undoStepPerformed(false,info.kind,info.label,info.detail);
    }
}

void TagListView::redo(){
    if(!showing_list)
        return;
    teTagSnapshotList after;
    teUndoStepInfo info;
    if(showing_list->takeRedoSnapshot(after,&info)){
        applySnapshot(after);
        emit undoStepPerformed(true,info.kind,info.label,info.detail);
    }
}

void TagListView::onTagEdited(std::shared_ptr<teTag>tag){
    // Editor controls may turn a tag into a copy of another one (a rename, a
    // colour swap, ...). Merging keeps the list free of duplicates; erasing the
    // tag twice here could take the index of a removed
    // row.
    if(showing_list&&tag&&showing_list->remove_duplicate(tag,true))
        telog("[TagListView::onTagEdited] merged a duplicated tag");
    if(!m_destructing)
        emit dirtyChanged(isDirty());
}

// ---------------------------------------------------------------- the view

TagListView::TagListView(QWidget* parent)
    : QListView(parent)
{
    // The menu first: createModelAndDelegate() connects its actions, and doing
    // that before they exist made every one of those connects a no-op (Qt logged
    // "invalid nullptr parameter"), i.e. the view's context menu was dead.
    createMenu();
    createModelAndDelegate();
    tagDisplayHideTimer = new QTimer(this);
    tagDisplayHideTimer->setSingleShot(true);
    connect(tagDisplayHideTimer,&QTimer::timeout,this,&TagListView::tagDisplayHideTick);
}

TagListView::~TagListView()
{
    m_destructing=true;
    // Do NOT call clear() or setTagList() here: `showing_list` is owned by the
    // host and may already be gone (a source that does not report list-gone, or
    // a test with the list declared after the view). Both would disconnect from
    // it. The model is a QObject child and is deleted right after this, so there
    // is nothing to detach.
    showing_list=nullptr;
    // The display is a top-level tool window (no QWidget parent), so the view
    // owns it explicitly.
    if(tagDisplay){
        delete tagDisplay->widget();
        tagDisplay=nullptr;
    }
}

void TagListView::setViewHost(TagViewHost* host)
{
    m_viewHost=host;
    if(tagDisplay){
        delete tagDisplay->widget();
        tagDisplay=nullptr;
    }
    if(!m_viewHost)
        return;
    // Magnified popup: it appears when a tag is clicked, not after a hover delay,
    // and stays while the pointer travels into it.
    tagDisplay=m_viewHost->createTagDisplay(this);
    if(tagDisplay)
        tagDisplay->setPointerLeftHandler([this]{ scheduleTagDisplayHide(); });
}

void TagListView::createMenu()
{
    menu = new QMenu(this);
    // A popup does not reliably inherit the view's sheet on Windows; without this
    // the dataset viewer's tag menu was light while the window was dark.
    menu->setStyleSheet(commonui::menuSheet());
    // Lucide icon (common/ui/svgicon.h runtime coloring).
    editAction = menu->addAction(svgicon::menuIcon(":/icons/pen-line.svg"),"edit (F2/Ctrl+E)");
    deleteAction = menu->addAction(svgicon::menuIcon(":/icons/trash.svg"),"delete (Ctrl+D/Shift+D/del)");
    insertAction = menu->addAction(svgicon::menuIcon(":/icons/chevrons-up.svg"),"insert above (Ctrl+W/Shift+W)");
    insertBelowAction = menu->addAction(svgicon::menuIcon(":/icons/chevrons-down.svg"),"insert below");
    cutAction = menu->addAction(svgicon::menuIcon(":/icons/scissors.svg"),"cut (Ctrl+X)");
    copyAction = menu->addAction(svgicon::menuIcon(":/icons/copy.svg"),"copy (Ctrl+C)");
    pasteAction = menu->addAction(svgicon::menuIcon(":/icons/clipboard-list.svg"),"paste (Ctrl+V)");
    // MERGE-07 batch toggle. Hidden unless a host turns merge mode on: the same
    // menu is used by gallery_info, which has no merge review.
    menu->addSeparator();
    mergeSeparator = menu->actions().last();
    mergeActivateAction = menu->addAction("Activate merge rows");
    mergeDeactivateAction = menu->addAction("Deactivate merge rows");
    mergeSeparator->setVisible(false);
    mergeActivateAction->setVisible(false);
    mergeDeactivateAction->setVisible(false);
    connect(mergeActivateAction,&QAction::triggered,this,[this]{
        emit mergeActivateRequested(true);
    });
    connect(mergeDeactivateAction,&QAction::triggered,this,[this]{
        emit mergeActivateRequested(false);
    });
    menu->setStyleSheet(
        R"(QMenu {
        background-color: transparent;
        font-size:14px;
        color:#8dfda7;
        border-radius:3px;
    }
    QMenu::item {
        background-color: rgb(27,29,37);
        padding: 3px;
        border-radius:2px;
        margin: 0px;
        border: 1px solid #8b9ac6;
    }
    QMenu::item:selected {background-color: #3d258f;}
    QMenu::separator {height:1px;background:#4c399e;margin:3px 2px;}
)");
    menu->setAttribute(Qt::WA_TranslucentBackground);
    menu->setWindowFlags(menu->windowFlags() | Qt::FramelessWindowHint);
}

void TagListView::setMergeActionsVisible(bool visible)
{
    m_mergeActionsVisible=visible;
    if(mergeSeparator)
        mergeSeparator->setVisible(visible);
    if(mergeActivateAction)
        mergeActivateAction->setVisible(visible);
    if(mergeDeactivateAction)
        mergeDeactivateAction->setVisible(visible);
}

void TagListView::setWikiActionsVisible(bool visible)
{
    m_wikiActionsVisible=visible;
    if(wikiSeparator)
        wikiSeparator->setVisible(visible);
    if(fetchWikiAction)
        fetchWikiAction->setVisible(visible);
    if(openWikiAction)
        openWikiAction->setVisible(visible);
}

QStringList TagListView::selectedTagTexts() const
{
    QStringList texts;
    if(!this||!m_model||!showing_list)
        return texts;
    QModelIndexList rows=this->selectionModel()->selectedRows();
    if(rows.isEmpty()&&this->currentIndex().isValid())
        rows.append(this->currentIndex());
    std::sort(rows.begin(),rows.end(),[](const QModelIndex&a,const QModelIndex&b){
        return a.row()<b.row();
    });
    for(const QModelIndex& index:rows){
        if(index.row()<0||index.row()>=int(showing_list->size()))
            continue;
        if(const std::shared_ptr<teTag> core=showing_list->shareAt(index.row()))
            texts.append(static_cast<QString>(*core));
    }
    return texts;
}

void TagListView::copy()
{
    QApplication::clipboard()->setText(getSelectText());
}

void TagListView::cut()
{
    copy();
    eraseSelectedRows();
}

void TagListView::paste()
{
    const QString text = QApplication::clipboard()->text();
    const auto pieces = splitTextToPieces(text);
    for(const auto& piece : pieces)
        tagInsertBelow(false,std::make_shared<teTag>(piece.text,piece.sentence),2);
}

void TagListView::setEditPopupAlways(bool always)
{
    if(m_editPopupAlways==always)
        return;
    m_editPopupAlways=always;
    // Turning it off must not leave a popup that the new rule would not allow.
    if(!always&&tagDisplay&&tagDisplay->isVisible()&&!shouldShowEditPopup(currentIndex()))
        hideTagDisplay();
}

bool TagListView::rowTextIsElided(const QModelIndex& index) const
{
    if(!index.isValid())
        return false;
    const QString text=index.data(Qt::DisplayRole).toString();
    if(text.isEmpty())
        return false;
    const auto* core=index.data(TagListModel::TagCoreRole).value<teTag*>();
    const QFont font(appFontFamily(),15);
    const QFontMetrics metrics(font);
    const TagRowLayout rowLayout=layoutTagRow(visualRect(index),
                                              core?tagVisualFor(*core):TagVisual(),
                                              font);
    // Same condition paint() uses before it calls elidedText().
    return metrics.horizontalAdvance(text)>rowLayout.textRect.width();
}

bool TagListView::shouldShowEditPopup(const QModelIndex& index) const
{
    if(!index.isValid())
        return false;
    if(m_editPopupAlways)
        return true;
    if(!selectionModel()||!selectionModel()->isSelected(index))
        return false;
    // A sentence is always worth previewing: the row shows one line of it.
    if(const auto* core=index.data(TagListModel::TagCoreRole).value<teTag*>())
        if(core->type==teTag::sentence)
            return true;
    return rowTextIsElided(index);
}

void TagListView::showTagDisplayCore(std::shared_ptr<teTag> core)
{
    if(!core||!tagDisplay)
        return;
    tagDisplay->showForCore(core,tagDisplayAnchor(core));
}

void TagListView::followTagDisplayCore(std::shared_ptr<teTag> core)
{
    if(!tagDisplay||!tagDisplay->isVisible()||!core)
        return;
    if(tagDisplayHideTimer)
        tagDisplayHideTimer->stop();
    showTagDisplayCore(core);
}

void TagListView::hideTagDisplay()
{
    if(tagDisplayHideTimer)
        tagDisplayHideTimer->stop();
    if(tagDisplay)
        tagDisplay->hideDisplay();
}

bool TagListView::handleTagDisplayEscape(QKeyEvent* event)
{
    if(event&&event->key()==Qt::Key_Escape&&tagDisplay&&tagDisplay->isVisible()){
        hideTagDisplay();
        return true;
    }
    return false;
}

void TagListView::scheduleTagDisplayHide()
{
    if(!tagDisplay||!tagDisplay->isVisible()||!tagDisplayHideTimer)
        return;
    tagDisplayHideTimer->start(180);
}

void TagListView::tagDisplayHideTick()
{
    const QPoint pos = QCursor::pos();
    if(tagDisplay&&tagDisplay->isVisible()&&tagDisplay->frameGeometry().contains(pos))
        return;                         // the pointer is inside the popup
    hideTagDisplay();
}

void TagListView::createModelAndDelegate()
{
    m_model = new TagListModel(this);
    m_delegate = new TagDelegate(this);
    setModel(m_model);
    setItemDelegate(m_delegate);
    setSelectionMode(QAbstractItemView::ExtendedSelection);
    setSelectionBehavior(QAbstractItemView::SelectRows);
    setEditTriggers(QAbstractItemView::DoubleClicked|QAbstractItemView::EditKeyPressed);
    setUniformItemSizes(true);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    setContextMenuPolicy(Qt::CustomContextMenu);
    setDragEnabled(true);
    setAcceptDrops(true);
    setDropIndicatorShown(true);
    setDragDropMode(QAbstractItemView::InternalMove);
    setDefaultDropAction(Qt::MoveAction);
    setFrameShape(QFrame::NoFrame);
    setMouseTracking(true);
    viewport()->setMouseTracking(true);
    viewport()->installEventFilter(this);

    connect(this,&QListView::clicked,this,&TagListView::onViewClicked);
    connect(this,&QListView::doubleClicked,this,&TagListView::onViewDoubleClicked);
    connect(this,&QListView::customContextMenuRequested,this,&TagListView::onViewContextMenu);
    if(QItemSelectionModel* selection = selectionModel()){
        connect(selection,&QItemSelectionModel::currentChanged,this,&TagListView::onViewCurrentChanged);
        // A range start (anchor) that lost its selection must stop wearing the
        // main-selection look. ClearAndSelect arrives from many places that do
        // not know about the anchor (type-to-locate, a plain mouse press, the
        // context menu) - only the Shift walk keeps the anchor row inside the
        // selection, so "anchor no longer selected" means the range is over and
        // the anchor follows the current row (or goes away with it).
        connect(selection,&QItemSelectionModel::selectionChanged,this,[this]{
            if(m_anchorRow<0||!m_model)
                return;
            const QModelIndexList rows=selectionModel()->selectedRows();
            for(const QModelIndex& index:rows)
                if(index.row()==m_anchorRow)
                    return;             // still selected: an active Shift range
            const QModelIndex current=selectionModel()->currentIndex();
            setAnchorRow(current.isValid()?current.row():-1);
        });
    }
    connect(m_model,&QAbstractItemModel::modelAboutToBeReset,this,[this]{
        m_currentCoreBeforeReset = currentCore();
    });
    connect(m_model,&QAbstractItemModel::modelReset,this,&TagListView::onModelReset);
    // An empty row left behind by the inline editor disappears.
    connect(m_delegate,&QAbstractItemDelegate::closeEditor,this,[this](QWidget*,QAbstractItemDelegate::EndEditHint){
        finishRowEdit(this->currentIndex().row());
        // Typing a tag ends with the keyboard back in the list: the next tag is
        // one Ctrl+W away, without clicking the list again.
        QTimer::singleShot(0,this,[this]{
            if(isVisible()&&!hasFocus())
                setFocus(Qt::OtherFocusReason);
        });
    });
    // Merge review chips (MERGE-07/10): the delegate owns the geometry, the view
    // only maps it to the screen and forwards it to the host.
    connect(m_delegate,&TagDelegate::chipActivated,this,[this](teTag* core,const QString& chipId){
        if(core&&chipId.startsWith(QLatin1String("merge:")))
            emit mergeChipClicked(core,chipId);
        else if(core&&chipId.startsWith(QLatin1String("wiki:")))
            emit wikiChipClicked(core,chipId);
    });
    connect(m_delegate,&TagDelegate::mergeChipHovered,this,
            [this](teTag* core,const QString& chipId,const QPoint& viewportPos){
        if(!core)
            return;
        emit mergeChipHovered(core,chipId,viewport()->mapToGlobal(viewportPos));
    });
    connect(m_delegate,&TagDelegate::mergeChipLeft,this,&TagListView::mergeChipHoverLeft);

    // The base class built the menu; here the actions have to work on rows.
    connect(editAction,&QAction::triggered,this,[this]{ tagEditCore(currentCore()); });
    connect(deleteAction,&QAction::triggered,this,&TagListView::eraseSelectedRows);
    connect(insertAction,&QAction::triggered,this,[this]{ tagInsertAbove(true,nullptr); });
    connect(insertBelowAction,&QAction::triggered,this,[this]{ tagInsertBelow(true,nullptr); });
    connect(cutAction,&QAction::triggered,this,[this]{ cut(); });
    connect(copyAction,&QAction::triggered,this,[this]{ copy(); });
    connect(pasteAction,&QAction::triggered,this,[this]{ paste(); });
    // Wiki query (S13). Hidden unless a host enables them: gallery_info has no
    // wiki store, so its menu stays exactly as it was.
    menu->addSeparator();
    wikiSeparator = menu->actions().last();
    fetchWikiAction = menu->addAction(svgicon::menuIcon(":/icons/search.svg"),
                                     "fetch wiki (Shift+F / Ctrl+F)");
    openWikiAction = menu->addAction(svgicon::menuIcon(":/icons/pen-line.svg"),
                                    "open in wiki window");
    wikiSeparator->setVisible(false);
    fetchWikiAction->setVisible(false);
    openWikiAction->setVisible(false);
    connect(fetchWikiAction,&QAction::triggered,this,[this]{
        emit wikiFetchRequested(true);
    });
    connect(openWikiAction,&QAction::triggered,this,[this]{
        emit wikiOpenRequested(m_contextTagText);
    });
}

void TagListView::dropEvent(QDropEvent* event)
{
    if(!dropRowsAt(event->position().toPoint())){
        event->ignore();
        return;
    }
    event->accept();
}

bool TagListView::dropRowsAt(const QPoint& viewportPos)
{
    auto* tagModel = qobject_cast<TagListModel*>(model());
    if(!tagModel)
        return false;
    QVector<int> rows;
    for(const QModelIndex& index:selectionModel()->selectedRows())
        rows.append(index.row());
    if(rows.isEmpty())
        return false;
    // Bias the position by half a row: dropping above a row's middle inserts
    // before it, below inserts after it. That is exactly the rule Qt uses to draw
    // its drop indicator, so the drop lands where the line is drawn - including
    // between two tags.
    auto* tagDelegate = qobject_cast<TagDelegate*>(itemDelegate());
    const int rowHeight = tagDelegate?tagDelegate->rowHeight():30;
    const QPoint pos(viewportPos.x(),viewportPos.y()+rowHeight/2);
    const QModelIndex target = indexAt(pos);
    const int dropRow = target.isValid()?target.row():tagModel->rowCount();
    // Cores must be captured before the move: the rows they live in shift under
    // it, and the editors react to the move asynchronously (a re-read can reset
    // the model afterwards, which would rebuild the selection as "current row
    // only" and look like the drop lost the selection of every dragged tag but
    // the first).
    QVector<std::shared_ptr<teTag>> movedCores;
    movedCores.reserve(rows.size());
    for(int row:rows)
        if(teTag* raw=tagModel->tagAt(row))
            movedCores.append(showing_list?showing_list->shareAt(row)
                                          :std::shared_ptr<teTag>());
    if(!tagModel->moveTags(rows,dropRow))
        return false;
    const int first=selectMovedCores(movedCores,dropRow);
    // The editor cascade settles after this event: re-assert the selection once
    // the queue is quiet, so a late reset cannot strip it down again.
    if(!movedCores.isEmpty())
        QTimer::singleShot(0,this,[this,movedCores]{ selectMovedCores(movedCores,-1); });
    return true;
}

/// Selects the rows the moved tags live in now, first one current and anchor.
/// Returns the row of the first moved tag, or -1.
int TagListView::selectMovedCores(const QVector<std::shared_ptr<teTag>>& cores,int fallbackRow)
{
    auto* tagModel=qobject_cast<TagListModel*>(model());
    if(!tagModel||!showing_list)
        return fallbackRow<0?-1:fallbackRow;
    QVector<int> now;
    now.reserve(cores.size());
    for(const std::shared_ptr<teTag>& core:cores)
        if(core){
            const int row=showing_list->find(core);
            if(row>=0&&row<tagModel->rowCount())
                now.append(row);
        }
    if(now.isEmpty())
        return fallbackRow<0?-1:std::clamp(fallbackRow,0,tagModel->rowCount()-1);
    std::sort(now.begin(),now.end());
    now.erase(std::unique(now.begin(),now.end()),now.end());
    selectionModel()->clearSelection();
    for(int row:now)
        selectionModel()->select(tagModel->index(row,0),
                                 QItemSelectionModel::Select|QItemSelectionModel::Rows);
    setCurrentIndex(tagModel->index(now.front(),0));
    setAnchorRow(now.front());
    return now.front();
}

void TagListView::sortRows(QVector<int>& rows)
{
    std::sort(rows.begin(),rows.end());
    rows.erase(std::unique(rows.begin(),rows.end()),rows.end());
}

void TagListView::startDrag(Qt::DropActions supportedActions)
{
    // Dragging a tag is no time for the popup: it hides as soon as the drag
    // starts (the user asked for exactly that).
    if(auto* list = qobject_cast<TagListView*>(parentWidget()))
        list->hideTagDisplay();
    // Deliberately not QListView::startDrag(): that one calls clearOrRemove()
    // when the drag ends with MoveAction, which removes the dragged rows a
    // second time - after dropEvent() already moved them into place. That is
    // what made rows vanish (and, with the model out of sync, crash) while
    // dragging. The multi tag list draws its own pixmap for the same reason.
    auto* tagModel = qobject_cast<TagListModel*>(model());
    const QModelIndexList indexes = selectionModel()->selectedRows();
    if(!tagModel||indexes.isEmpty())
        return;

    QFont font(appFontFamily(),10);
    const QFontMetrics metrics(font);
    const QString text = indexes.first().data(Qt::DisplayRole).toString();
    const int width = std::max(40,metrics.horizontalAdvance(text)+16);
    const int height = metrics.height()+8;
    QPixmap pixmap(width,height);
    pixmap.fill(Qt::transparent);
    {
        QPainter painter(&pixmap);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setBrush(QColor(21,63,34));
        painter.setPen(QColor(76,230,56));
        painter.drawRect(QRect(1,1,width-2,height-2));
        painter.setFont(font);
        painter.setPen(Qt::white);
        painter.drawText(QRect(7,0,width-14,height),Qt::AlignLeft|Qt::AlignVCenter,text);
    }

    QMimeData* mimeData = tagModel->mimeData(indexes);
    if(!mimeData)
        return;
    QDrag* drag = new QDrag(this);
    drag->setMimeData(mimeData);
    drag->setPixmap(pixmap);
    drag->setHotSpot(QPoint(8,height/2));
    drag->exec(supportedActions,defaultDropAction());
}

void TagListView::onViewClicked(const QModelIndex& index)
{
    // The popup opens on a click (and on the selection it makes), not on hover.
    if(!index.isValid()||!showing_list)
        return;
    // A plain click starts a new selection: it is also where a later Shift
    // range extends from. A Shift click extends Qt's own range; the anchor the
    // keyboard works with must not move to the clicked end.
    if(!(QGuiApplication::keyboardModifiers()&Qt::ShiftModifier))
        setAnchorRow(index.row());
    const int row=index.row();
    if(row<0||row>=int(showing_list->size()))
        return;
    // With the Options switch off this is the "preview a tag the row cannot show"
    // case: a sentence, or a tag whose text is elided. Anything else stays quiet.
    if(shouldShowEditPopup(index))
        showTagDisplayCore(showing_list->shareAt(row));
    else
        hideTagDisplay();
    if(const std::shared_ptr<teTag> clicked=showing_list->shareAt(row))
        emit tagClicked(clicked.get());
}

void TagListView::onViewDoubleClicked(const QModelIndex& index)
{
    if(!index.isValid())
        return;
    // Which word was clicked decides what the editor selects. A double click in
    // the gap between words (or on an elided row) leaves wordStart at -1 and the
    // editor selects everything, like every other way of starting an edit.
    int wordStart=-1;
    int wordLength=0;
    if(m_doubleClickPos.x()>=0){
        const auto* core=index.data(TagListModel::TagCoreRole).value<teTag*>();
        if(core){
            const QFont font(appFontFamily(),15);
            const QFontMetrics metrics(font);
            const TagRowLayout rowLayout=layoutTagRow(visualRect(index),
                                                      tagVisualFor(*core),
                                                      font);
            const QVector<TagWord> words=layoutTagWords(rowLayout.textRect,
                                                        index.data(Qt::DisplayRole).toString(),
                                                        metrics);
            const int hit=wordAtPosition(words,m_doubleClickPos);
            if(hit>=0){
                wordStart=words[hit].start;
                wordLength=words[hit].length;
            }
        }
    }
    m_doubleClickPos=QPoint(-1,-1);
    startEditingRow(index.row(),wordStart,wordLength);
}

int TagListView::wordStartAt(const QModelIndex& index,const QPoint& pos) const
{
    if(!index.isValid()||!m_model)
        return -1;
    const auto* core=index.data(TagListModel::TagCoreRole).value<teTag*>();
    if(!core)
        return -1;
    const QFont font(appFontFamily(),15);
    const QFontMetrics metrics(font);
    const TagRowLayout rowLayout=layoutTagRow(visualRect(index),
                                              tagVisualFor(*core),
                                              font);
    const QVector<TagWord> words=layoutTagWords(rowLayout.textRect,
                                                index.data(Qt::DisplayRole).toString(),
                                                metrics);
    const int hit=wordAtPosition(words,pos);
    return hit<0?-1:words[hit].start;
}

void TagListView::clearHoverWord()
{
    if(!m_delegate||m_delegate->hoverWordStart()<0)
        return;
    const int row=m_delegate->hoverRow();
    m_delegate->setHoverWord(-1,-1);
    if(m_model&&row>=0)
        viewport()->update(visualRect(m_model->index(row,0)));
}

void TagListView::mouseMoveEvent(QMouseEvent* event)
{
    if(m_delegate){
        const QPoint pos=event->position().toPoint();
        const QModelIndex index=indexAt(pos);
        const int row=index.isValid()?index.row():-1;
        const int wordStart=row>=0?wordStartAt(index,pos):-1;
        if(row!=m_delegate->hoverRow()||wordStart!=m_delegate->hoverWordStart()){
            const int oldRow=m_delegate->hoverRow();
            m_delegate->setHoverWord(row,wordStart);
            if(m_model&&oldRow>=0)
                viewport()->update(visualRect(m_model->index(oldRow,0)));
            if(m_model&&row>=0)
                viewport()->update(visualRect(m_model->index(row,0)));
        }
    }
    if(m_delegate){
        const QModelIndex under=indexAt(event->position().toPoint());
        if(under.isValid())
            viewport()->update(visualRect(under));
    }
    QListView::mouseMoveEvent(event);
}

void TagListView::leaveEvent(QEvent* event)
{
    clearHoverWord();
    if(viewport())
        viewport()->update();
    QListView::leaveEvent(event);
}

bool TagListView::edit(const QModelIndex& index,EditTrigger trigger,QEvent* event)
{
    // QAbstractItemView::mouseMoveEvent() asks `edit(index, NoEditTriggers, event)`
    // on *every* mouse move, and a current-row change asks with `CurrentChanged`.
    // Neither is an edit gesture: they must reach the delegate (that is how the
    // decoration chips are pressed) but may never open an editor. Answering yes
    // for a sentence is what opened a new long-text window on every hover move
    // ("several sentence editor windows"); the view's own edit triggers are
    // double click and the edit key, so only those (or a forced edit) open it.
    const bool explicitEdit=trigger!=NoEditTriggers&&trigger!=CurrentChanged;
    if(m_delegate&&index.isValid()){
        // A sentence is edited in the long-text window, never inline: the base
        // class would open the reused SuggestionEdit here (the double click
        // path runs before onViewDoubleClicked), leaving the inline editor and
        // an empty suggestion box behind the sentence window. Hosts without a
        // long-text window keep the old inline behaviour.
        if(explicitEdit&&m_viewHost&&showing_list){
            if(const auto* core=index.data(TagListModel::TagCoreRole).value<teTag*>()){
                if(core->type==teTag::sentence){
                    startEditingRow(index.row());
                    return true;
                }
            }
        }
        int wordStart=-1;
        int wordLength=0;
        const bool doubleClick=(trigger==DoubleClicked)
                               ||(event&&event->type()==QEvent::MouseButtonDblClick);
        // A double click is the only trigger that carries a position; the others
        // (F2, insert) have no word to preserve, so the editor selects everything.
        QPoint pos(-1,-1);
        if(event&&event->type()==QEvent::MouseButtonDblClick)
            pos=static_cast<QMouseEvent*>(event)->position().toPoint();
        else if(trigger==DoubleClicked&&m_doubleClickPos.x()>=0)
            pos=m_doubleClickPos;
        if(pos.x()>=0){
            if(const auto* core=index.data(TagListModel::TagCoreRole).value<teTag*>()){
                const QFont font(appFontFamily(),15);
                const QFontMetrics metrics(font);
                const TagRowLayout rowLayout=layoutTagRow(visualRect(index),
                                                          tagVisualFor(*core),
                                                          font);
                const QVector<TagWord> words=layoutTagWords(rowLayout.textRect,
                                                            index.data(Qt::DisplayRole).toString(),
                                                            metrics);
                const int hit=wordAtPosition(words,pos);
                if(hit>=0){
                    wordStart=words[hit].start;
                    wordLength=words[hit].length;
                }
            }
        }
        // Only a double click says anything about a word. Any other trigger
        // explicitly means "the whole tag", so it resets the range instead of
        // inheriting whatever the last double click left behind.
        if(doubleClick)
            m_delegate->setPendingWordSelection(wordStart,wordLength);
        else
            m_delegate->setPendingWordSelection(-1,0);
    }
    return QListView::edit(index,trigger,event);
}

void TagListView::mouseDoubleClickEvent(QMouseEvent* event)
{
    m_doubleClickPos=event->position().toPoint();
    // The word itself is decided in edit(), which Qt calls before it builds the
    // editor; this only keeps the position for the triggers that carry none.
    QListView::mouseDoubleClickEvent(event);
}

void TagListView::onViewCurrentChanged(const QModelIndex& current,const QModelIndex& previous)
{
    // The delegate paints the cursor row with the selection look; keep its row
    // in step with the current index (mouse clicks and keyboard moves alike).
    if(m_delegate){
        const int old=previous.isValid()?previous.row():-1;
        const int now=current.isValid()?current.row():-1;
        if(now!=m_delegate->cursorRow()){
            m_delegate->setCursorRow(now);
            repaintRow(old);
            repaintRow(now);
        }
    }
    if(current.isValid())
        m_pendingSelectionIndex=current.row();
}

void TagListView::onModelReset()
{
    // Somebody changed the list behind the model's back (an editor inserted a
    // tag, a rename merged two tags). Rows were rebuilt, so the selection is
    // restored by tag core, which is what the editors address anyway.
    if(m_currentCoreBeforeReset){
        const int row = m_model->rowOf(m_currentCoreBeforeReset.get());
        if(row>=0)
            setSelectCurrentCore(m_currentCoreBeforeReset);
    }
    m_currentCoreBeforeReset.reset();
}

void TagListView::eraseSelectedRows()
{
    if(!m_model)
        return;
    tagErase(nullptr);      // "erase the selection", shared with the editors' path
}
void TagListView::finishRowEdit(int row)
{
    if(!m_model)
        return;
    if(row<0||row>=m_model->rowCount()){
        // The edited tag was merged away (or the row vanished) while the editor
        // was up: nothing to reselect.
        return;
    }
    teTag* raw = m_model->index(row,0).data(TagListModel::TagCoreRole).value<teTag*>();
    if(raw&&static_cast<QString>(*raw).trimmed().isEmpty()){
        // An empty tag is not worth keeping.
        telog("[teTagListWidget] dropping an empty tag");
        m_model->eraseTag(row);
        // The empty row is gone; land on the row that took its place (the one
        // below) so the next Ctrl+W keeps going from there.
        const int left=m_model->rowCount();
        if(left>0&&showing_list)
            setSelectCurrentCore(showing_list->shareAt(std::clamp(row,0,left-1)));
        return;
    }
    // After the input is completed, the focus returns to this tag: when Ctrl+W is continued, the next one is inserted next to it.
    // Ctrl+D / Tab also starts with it.
    const QModelIndex index=m_model->index(row,0);
    if(this->currentIndex()!=index||!this->selectionModel()->isSelected(index))
        setSelectCurrentCore(showing_list?showing_list->shareAt(row):nullptr);
}

void TagListView::onViewContextMenu(const QPoint& pos)
{
    const QModelIndex index = this->indexAt(pos);
    m_contextTagText.clear();
    if(index.isValid()&&showing_list&&index.row()>=0
       &&index.row()<int(showing_list->size())){
        if(const std::shared_ptr<teTag> core=showing_list->shareAt(index.row()))
            m_contextTagText=static_cast<QString>(*core);
    }
    if(m_contextTagText.isEmpty()){
        if(const std::shared_ptr<teTag> core=currentCore())
            m_contextTagText=static_cast<QString>(*core);
    }
    if(index.isValid()&&!this->selectionModel()->isSelected(index))
        setSelectCurrentCore(showing_list&&index.row()<int(showing_list->size())
                                 ?showing_list->shareAt(index.row())
                                 :nullptr);
    menu->exec(this->viewport()->mapToGlobal(pos));
}

bool TagListView::eventFilter(QObject* watched,QEvent* event)
{
    if(this&&watched==this->viewport()){
        switch(event->type()){
        case QEvent::MouseMove:{
            auto* mouseEvent = static_cast<QMouseEvent*>(event);
            const QModelIndex index = this->indexAt(mouseEvent->position().toPoint());
            if(!tagDisplay)
                break;
            if(!index.isValid()){
                hideTagDisplay();
                break;
            }
            teTag* raw = index.data(TagListModel::TagCoreRole).value<teTag*>();
            if(!raw)
                break;
            std::shared_ptr<teTag> core;
            for(const std::shared_ptr<teTag>& candidate:*showing_list)
                if(candidate.get()==raw){
                    core=candidate;
                    break;
                }
            if(!core)
                break;
            if(m_editPopupAlways){
                // Click opens the editor; hovering then walks it
                // along the rows. Hovering alone never opens it.
                if(tagDisplay->isVisible())
                    followTagDisplayCore(core);
            }else if(shouldShowEditPopup(index)){
                // Preview mode: the pointer over the *selected* sentence / long
                // tag is what shows it (and moves it between such rows).
                if(tagDisplay->isVisible())
                    followTagDisplayCore(core);
                else
                    showTagDisplayCore(core);
            }else if(tagDisplay->isVisible()){
                hideTagDisplay();
            }
            break;
        }
        case QEvent::Leave:
            // Leave arrives at the viewport, not at the view, so the word frame
            // has to be dropped here - a frame that outlives the pointer looks
            // like a second selection.
            clearHoverWord();
            scheduleTagDisplayHide();
            break;
        case QEvent::MouseButtonPress:{
            // A click on empty space below the tags closes the popup.
            auto* mouseEvent = static_cast<QMouseEvent*>(event);
            if(!this->indexAt(mouseEvent->position().toPoint()).isValid())
                hideTagDisplay();
            break;
        }
        default:
            break;
        }
    }
    return QObject::eventFilter(watched,event);
}
