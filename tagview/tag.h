#ifndef TAGVIEW_TAG_H
#define TAGVIEW_TAG_H

/**
 * @file tag.h
 * @brief The tag data layer: words, tags, the list and its undo history.
 *
 * This half of the tag layer knows nothing about widgets, so both programs can
 * share it. Per-tag widget classes stay in tag_quick_editor; the shared list
 * draws rows instead.
 *
 * The class names keep their `te` prefix on purpose: they are the tag layer's
 * own vocabulary (`teTag`, `teWord`, `teTagList`), and renaming them would be a
 * mechanical change across the whole program with no reader benefit. See
 * TASKS §17.
 */

#include "teobject.h"
#include "log.h"
#include "tagvisual.h"

#include <QHash>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <functional>
#include <QTimer>
#include <QVector>

#include <memory>
#include <mutex>
#include <vector>

/**
 * @brief Where a tag stands in a merge review (MERGE-06).
 *
 * This lives on the tag, not in the merge window: the row delegate draws the
 * `+ − M` chip from it, and the save filter asks it which rows to write. A tag
 * list that was never prepared for a merge keeps `None` everywhere, which is
 * why the shared list can carry the states without knowing what a merge is.
 */
enum class TagMergeState {
    None = 0,
    Added,      ///< only in B (the new folder)
    Removed,    ///< only in A (the old folder)
    Modified    ///< an A tag whose text changed because B triggered a merge
};

/**
 * @brief What a merge did to a surviving tag (MERGE-08).
 *
 * `survivorText` is the text the survivor had *before* the merge, which is what
 * dissolving it restores. The absorbed entries are recorded in the order they
 * were merged in; a chained merge appends to them. `absorbedPositions` is where
 * each absorbed tag sat in the list when it was absorbed, so dissolving can put
 * them back where the user saw them.
 */
struct TagMergeRecord {
    QString survivorText;
    QStringList absorbedTexts;
    QStringList absorbedFrom;      ///< "A" / "B", parallel to absorbedTexts
    QVector<int> absorbedPositions;
    bool isEmpty() const { return absorbedTexts.isEmpty(); }
    void clear(){ survivorText.clear(); absorbedTexts.clear(); absorbedFrom.clear(); absorbedPositions.clear(); }
};

class teWord:public teObject{
public:
    QString text;
    teWord(){}
    teWord(const QString& input_string){
        text=input_string;
    }
    teWord(QString&& input_string){
        text=std::move(input_string);
    }
    teWord(const teWord& in_core){
        text = in_core.text;
    }
    bool operator==(const teWord& in) const{
        return text == in.text;
    }
    bool operator==(const QString& in) const{
        return text == in;
    }
    operator QString(){
        return text;
    }
    ~teWord();
};

class teTag:public teObject,public std::enable_shared_from_this<teTag>{
public:
    enum teTagType{
        tag=0,
        sentence,
        other
    };

    QList<teWord*> words;

    /**
     * @brief The widget that shows this tag, if any.
     *
     * Gone: widgets belong to the list that shows them (teTagListWidgetBase keeps
     * the table). A tag is data plus signals; nothing here knows about widgets.
     */
    int weight=99;
    teTagType type = tag;
    teTag(){

    }
    teTag(bool iftmp){
        if(iftmp)info=QStringLiteral("tmp tagcore");
    }
    teTag(const QList<teWord*>in);
    teTag(QList<teWord*>&&in):words(std::move(in)){}
    teTag(const QString &str, bool forceSentence=false);
    teTag(const char* str, bool forceSentence=false);
    teTag(const teTag&in):weight(in.weight),type(in.type){
        info=in.info;
        marks=in.marks;
        markOrder=in.markOrder;
        decoration=in.decoration;
        decorationSet=in.decorationSet;
        tailChips=in.tailChips;
        mergeOrigin=in.mergeOrigin;
        mergeState=in.mergeState;
        mergeActive=in.mergeActive;
        mergeRecord=in.mergeRecord;
        for(teWord*wc:in.words)
            words.push_back(new teWord{*wc});
    }
    teTag(teTag&&in);
    /**
     * @brief "This tag is on its way out."
     *
     * The editors merge one tag into another ("underwear" into "panties") and the
     * merged-away tag has to disappear. This explicit flag keeps deletion state
     * out of `type`; teTagList::retire() is the one place that sets it and erases
     * the tag from its list.
     */
    bool retired=false;
    /**
     * @brief Display marks set by editor controls, one per owner (MARK-02).
     *
     * ownerId identifies who set it (a color control, an editor page, ...);
     * markId is what it set (a color name, an emoji, a PNG path). Marks are
     * display-only: they never take part in undo, merging or the saved text.
     * markOrder keeps the registration order, because icons are drawn in it.
     */
    QHash<QString,QString> marks;
    QStringList markOrder;
    /**
     * @brief The row decoration written by the decoration editor control.
     *
     * The control owns the rules (`decorations.json`) and stores the resolved
     * result here; the delegate only draws it. This is what makes decoration an
     * editor feature instead of a global paint-time rule.
     */
    TagVisual decoration;
    bool decorationSet=false;
    /**
     * @brief Alias pills shown after the row's text (wiki editor).
     *
     * Display-only, like decoration: derived from the tag text and the stored
     * wiki record. It is kept outside TagVisual because the decoration control
     * rewrites `decoration` on every read and must not drop these chips.
     */
    QVector<TagIconSpec> tailChips;
    void setMark(const QString& ownerId,const QString& markId){
        if(ownerId.isEmpty()||markId.isEmpty())
            return;
        // Same value again is not an edit. A control re-applies its marks every
        // time it links a tag or the tag is re-read; announcing those as edits
        // would send the tag back into every control (and around again).
        if(marks.value(ownerId)==markId)
            return;
        if(!marks.contains(ownerId))
            markOrder.append(ownerId);
        marks.insert(ownerId,markId);
        edited();
    }
    void clearMark(const QString& ownerId){
        if(marks.remove(ownerId)){
            markOrder.removeAll(ownerId);
            edited();
        }
    }
    QString markFor(const QString& ownerId) const { return marks.value(ownerId); }
    void clearMarks(){
        if(marks.isEmpty())
            return;
        marks.clear();
        markOrder.clear();
        edited();
    }
    /**
     * @brief "This tag was merged once; do not merge it away by itself again."
     *
     * An automatic merge is something the user did not ask for, so undoing one has
     * to stick: the tags come back as they were, and the very next read would merge
     * them again on the spot - the undo would look like it did nothing.
     *
     * Both sides of a merge carry the mark, and a merge is skipped only when *both*
     * sides carry it. Touching either tag - a real edit, or entering the editor and
     * confirming without changing a word - clears its mark, so the pair merges again
     * the moment the user actually asks for it. The mark travels in the undo
     * snapshots, which is what makes it survive the undo it exists for.
     */
    bool mergeSuppressed=false;
    /**
     * @brief Which folder this tag came from while a merge is being reviewed.
     *
     * "A" = the surviving folder, "B" = the folder being merged in. Empty for
     * tags that were never part of a merge review. markMerged() copies it into
     * the provenance record so dissolving can tell where to put a tag back.
     */
    QString mergeOrigin;
    /// Position in the merge review (MERGE-06); None outside merge mode.
    TagMergeState mergeState = TagMergeState::None;
    /**
     * @brief Whether this row will be written.
     *
     * Added rows default to active (they are new), Removed rows to inactive (A's
     * tags stay unless the user says otherwise); clicking the chip flips it.
     */
    bool mergeActive = true;
    /// Provenance of a merge this tag survived (MERGE-08).
    TagMergeRecord mergeRecord;
    /// The words as plain text - the form the undo snapshots store.
    QStringList wordTexts() const{
        QStringList out;
        out.reserve(words.size());
        for(const teWord* word : words)
            if(word)
                out.append(word->text);
        return out;
    }
    void read(const QString &str,bool ifclear=true, bool forceSentence=false);
    teWord* takeWordAt(int index,bool ifSendSignal=true);
    QList<teWord*>::iterator begin(){
        return words.begin();
    }
    QList<teWord*>::iterator end(){
        return words.end();
    }
    QList<teWord*>::const_iterator begin() const{
        return words.begin();
    }
    QList<teWord*>::const_iterator end() const {
        return words.end();
    }
    void clear(){
        for(auto word:words)
            delete word;
        words.clear();
    }
    bool contains(const QString&str)const{
        for(const teWord*wc:words)
            if(wc->text==str)
                return true;
        return false;
    }
    teTag& operator=(const teTag&in);
    bool operator== (const teTag&in)const;
    operator QString() const;
    void edited(){
        teemit(teCallbackType::edit);
    };
    void edited_with_layout(){
        teemit(teCallbackType::edit_with_layout);
    }
    ~teTag();
};

/**
 * @brief One tag as the undo history writes it down.
 *
 * The words are stored one by one instead of as the tag's text: a tag is a list
 * of words and its text is that list joined with spaces, so re-parsing the text
 * would quietly normalise spacing and re-classify the tag. Capturing the words
 * makes a snapshot an exact copy, and it refers to nothing - no tag pointer, no
 * position - which is what lets a step stay valid after the tags it came from
 * are gone.
 */
struct teTagSnapshot {
    QStringList words;
    int type = 0;                   // teTag::teTagType
    int weight = 99;
    /// See teTag::mergeSuppressed: undo has to bring the mark back with the tag.
    bool mergeSuppressed = false;
    /**
     * @brief The merge review state, carried so undo does not lose the chips.
     *
     * These are deliberately *not* part of operator==(): the diff state is
     * derived data, and recomputing it (opening a merge picture, classifying its
     * rows) must not turn into an undo step of its own. They are still stored and
     * restored with the words, which is what brings the `+ − M` chips and the
     * provenance record back when a merge is undone - the whole point of MERGE-13.
     */
    QString mergeOrigin;
    int mergeState = 0;             // TagMergeState
    bool mergeActive = true;
    TagMergeRecord mergeRecord;
    bool operator==(const teTagSnapshot& in) const {
        return type==in.type&&weight==in.weight
               &&mergeSuppressed==in.mergeSuppressed&&words==in.words;
    }
    bool operator!=(const teTagSnapshot& in) const { return !(*this==in); }
};
using teTagSnapshotList = QVector<teTagSnapshot>;

/**
 * @brief The snapshot with the empty placeholder rows left out.
 *
 * "Insert above" puts an empty tag in the list and opens the editor on it - the
 * row has to exist to be edited. That row is not content: it carries no words,
 * so there is nothing to restore, and a step that only adds or removes one is
 * not a state the user asked for. Comparing snapshots through this filter is
 * what keeps "insert above, type, edit merges it away" one undo instead of two
 * (undoing only the typing brought the empty row back and left a hole where the
 * tag had been typed).
 */
inline teTagSnapshotList teSnapshotWithoutPlaceholders(const teTagSnapshotList& in)
{
    teTagSnapshotList out;
    out.reserve(in.size());
    for(const teTagSnapshot& one : in){
        if(one.words.isEmpty())
            continue;
        out.append(one);
    }
    return out;
}

/**
 * @brief What one undo/redo step did, in words the UI can show.
 *
 * `label` is the terse floating toast line (ASCII symbols, one line),
 * `detail` the slightly longer log line, `kind` the machine category.
 */
struct teUndoStepInfo {
    QString kind;
    QString label;
    QString detail;
};

/// Pure: summarizes the difference between two snapshots. `requestedKind` is
/// what the caller explicitly named (e.g. dissolve); empty lets the diff decide.
teUndoStepInfo teDescribeUndoChange(const teTagSnapshotList& before,
                                    const teTagSnapshotList& after,
                                    const QString& requestedKind,
                                    const QStringList& events);

/// Priority used when one step collects several events: the most significant
/// kind names the whole gesture.
inline int teUndoKindPriority(const QString& kind)
{
    if(kind==QLatin1String("dissolve")) return 90;
    if(kind==QLatin1String("merge")) return 80;
    if(kind==QLatin1String("erase")||kind==QLatin1String("delete")) return 50;
    if(kind==QLatin1String("edit")) return 40;
    if(kind==QLatin1String("insert")) return 30;
    if(kind==QLatin1String("move")) return 20;
    return 10;
}

class teTagList;
/// Applies a snapshot directly to a list that is not currently shown by a view
/// (session-wide undo touching a picture that is not the current one). Uses the
/// list's ordinary erase/insert signals so editors and selection rows follow.
void teApplySnapshotToList(teTagList* list,const teTagSnapshotList& snapshot);

/**
 * @brief The undo history of one tag list: whole states, oldest first.
 *
 * One click is rarely one operation - a merge is "edit this, erase that" - so
 * recording individual operations would take several undos and could leave the
 * list half merged; row indexes also stop being true as soon as anything above
 * them moves.
 *
 * A step is therefore a pair of complete states: what the list looked like
 * before the gesture and after it. Undo applies the first, redo the second, and
 * nothing has to be replayed or searched for. One gesture is one step.
 */
class teUndoHistory {
public:
    /// Steps kept. Far more than one picture needs, small enough that a whole
    /// history of a 60 tag list is a few hundred KiB.
    static constexpr int maxSteps = 100;
    struct Step {
        teTagSnapshotList before;
        teTagSnapshotList after;
        teUndoStepInfo info;
    };
    bool canUndo() const { return cursor>0; }
    bool canRedo() const { return cursor<int(steps.size()); }
    /// Records one gesture. A step that changed nothing is not recorded, and a
    /// new step after an undo drops the redo branch behind it.
    void push(const teTagSnapshotList& before,const teTagSnapshotList& after,
              const teUndoStepInfo& info=teUndoStepInfo()){
        if(before==after)
            return;
        if(cursor<int(steps.size()))
            steps.resize(cursor);
        steps.append({before,after,info});
        if(int(steps.size())>maxSteps)
            steps.remove(0);
        cursor=int(steps.size());
    }
    const Step* stepToUndo() const { return canUndo()?&steps[cursor-1]:nullptr; }
    const Step* stepToRedo() const { return canRedo()?&steps[cursor]:nullptr; }
    void stepUndone(){ if(canUndo()) --cursor; }
    void stepRedone(){ if(canRedo()) ++cursor; }
    void clear(){ steps.clear(); cursor=0; }
    bool isEmpty() const { return steps.isEmpty(); }
    int size() const { return int(steps.size()); }
private:
    QVector<Step> steps;
    int cursor=0;
};

class teTagList:public QObject,public teObject{
    Q_OBJECT
public:
    teTagList(){};
    bool isTagsLoaded=false;
    bool isSaved=true;
    teTagList(const teTagList& in):
        tags(in.tags){}
    teTagList(teTagList&&in):
        tags(std::move(in.tags)){}

    /* Adding, deleting or modifying a tag triggers nested modifications (a
     * rename can erase a duplicate, which erases the tag's widget, ...).
     * A recursive mutex makes that re-entrancy safe.
     */
    std::recursive_mutex tagsMt;
    /// While this is > 0 modifications are not pushed onto the undo stack.
    /// Prefer ChangeSuppressor over touching it directly.
    int signalSuppression=0;
    /// Tags marked for removal by retire() and not erased yet.
    std::vector<std::shared_ptr<teTag>> pendingRetire;
    /// While > 0 retire() only queues (see RetireDeferrer).
    int retireDeferDepth=0;

    /// RAII guard suppressing undo recording for its lifetime.
    struct ChangeSuppressor{
        teTagList* list;
        explicit ChangeSuppressor(teTagList* l):list(l){ if(list) ++list->signalSuppression; }
        ~ChangeSuppressor(){ if(list) --list->signalSuppression; }
        ChangeSuppressor(const ChangeSuppressor&)=delete;
        ChangeSuppressor& operator=(const ChangeSuppressor&)=delete;
    };

    int initialize_push_back(std::shared_ptr<teTag>);
    int initialize_push_back(const QString&, bool forceSentence);
    int initialize_push_back(const std::string&in, bool forceSentence);
    void connectTag(std::shared_ptr<teTag>tag){
        tag->teConnect(teCallbackType::edit_with_layout,this,&teTagList::onTagEdited,tag,true);
    }
    void disconnectTag(std::shared_ptr<teTag>tag){
        tag->teDisconnect(this);
    }
    bool recordingChanges() const { return signalSuppression<=0; }

    /**
     * @brief One gesture is one undo step, however many tags it touches.
     *
     * Every announcement below opens (or joins) a step and closes it again. The
     * step is not closed immediately: a merge is often only queued behind the
     * change that caused it (the model defers structural changes until its own
     * rows are consistent), so the commit waits for the event loop to go idle.
     * Two clicks are two events, so they are still two steps.
     */
    struct ChangeRecorder{
        teTagList* list;
        bool active;
        explicit ChangeRecorder(teTagList* l)
            :list(l),active(l&&l->recordingChanges()){
            if(active)
                list->beginChange();
        }
        ~ChangeRecorder(){ if(active) list->endChange(); }
        ChangeRecorder(const ChangeRecorder&)=delete;
        ChangeRecorder& operator=(const ChangeRecorder&)=delete;
    };

    void onTagEdited(std::shared_ptr<teTag> tag,bool ifemit=true){
        isSaved=false;
        ChangeRecorder recorder(this);
        if(recorder.active&&tag)
            notePendingEvent(QStringLiteral("edit"),QString(*tag));
        if(ifemit)
            emit tagEdited(tag);
    }
    void onTagErased(std::shared_ptr<teTag> tag,int id,bool ifemit=true){
        Q_UNUSED(id);
        isSaved=false;
        ChangeRecorder recorder(this);
        if(recorder.active&&tag)
            notePendingEvent(QStringLiteral("erase"),QString(*tag));
        if(ifemit){
            emit tagErased(tag);
            teemit(teCallbackType::edit);
        }
    }
    void onTagMoved(std::shared_ptr<teTag> tag,int prev,int now){
        Q_UNUSED(prev);
        Q_UNUSED(now);
        isSaved=false;
        ChangeRecorder recorder(this);
        if(recorder.active&&tag)
            notePendingEvent(QStringLiteral("move"),QString(*tag));
        emit tagMoved(tag);
    }
    void onTagInserted(std::shared_ptr<teTag> tag,int pos,bool ifemit=true){
        Q_UNUSED(pos);
        isSaved=false;
        ChangeRecorder recorder(this);
        if(recorder.active&&tag)
            notePendingEvent(QStringLiteral("insert"),QString(*tag));
        if(ifemit){
            emit tagInserted(tag);
            teemit(teCallbackType::edit);
        }
    }

    /**
     * @brief The list content as a snapshot, in display order.
     *
     * `origins`, when given, receives the live tag each entry was taken from, in
     * the same order. The snapshot itself cannot hold them (it outlives the tags),
     * but while a step is open they are what tells the snapshot which entry a merge
     * has to mark - the words are useless for that, they are exactly what an edit
     * changes (see noteMergedForUndo).
     */
    teTagSnapshotList snapshot(QVector<teTag*>* origins=nullptr) const{
        teTagSnapshotList out;
        out.reserve(tags.size());
        if(origins)
            origins->clear();
        for(const std::shared_ptr<teTag>& tag : tags){
            if(!tag)
                continue;
            teTagSnapshot one;
            one.words=tag->wordTexts();
            one.type=int(tag->type);
            one.weight=tag->weight;
            one.mergeSuppressed=tag->mergeSuppressed;
            one.mergeOrigin=tag->mergeOrigin;
            one.mergeState=int(tag->mergeState);
            one.mergeActive=tag->mergeActive;
            one.mergeRecord=tag->mergeRecord;
            out.append(one);
            if(origins)
                origins->append(tag.get());
        }
        return out;
    }

    /**
     * @brief Marks the copies of two tags in the step being recorded.
     *
     * Called when an automatic merge happens: the snapshot was taken before the
     * merge, so the tags it will restore are unmarked unless they are marked here.
     *
     * The two tags are found by identity, not by their text: the merge runs inside
     * the gesture that changed one of them, so its words in the snapshot are the
     * pre-edit ones and no longer match what the tag says now.
     */
    void noteMergedForUndo(const teTag& first,const teTag& second){
        const int count = std::min(baselineTags.size(),stateBeforePendingChange.size());
        for(int i=0;i<count;++i){
            if(baselineTags[i]==&first||baselineTags[i]==&second)
                stateBeforePendingChange[i].mergeSuppressed=true;
        }
    }

    /**
     * @brief Puts the list in `order` without announcing anything.
     *
     * A permutation of the tags already there; the view tells its model to refresh
     * the rows afterwards. Used by undo/redo, which restores an order the model
     * cannot express as a single move.
     */
    void reorderTo(const QVector<std::shared_ptr<teTag>>& order){
        std::lock_guard<std::recursive_mutex> lg(tagsMt);
        if(order.size()!=tags.size())
            return;
        tags=order;
    }

    /// Takes the current content as the state the next step starts from.
    void syncUndoBaseline(){
        changePending=false;
        pendingKind.clear();
        pendingEvents.clear();
        nextGestureKind.clear();
        stateBeforePendingChange.clear();
        stateBeforePendingChange=snapshot(&baselineTags);
    }

    /// Names the next committed step explicitly (e.g. "dissolve"). Cleared when
    /// the step commits or the baseline is reset.
    void setNextGestureKind(const QString& kind){ nextGestureKind=kind; }

    /// Appends one operation event to the step being recorded. Only active while
    /// a recorded gesture is open, so suppressed/load-time changes stay silent.
    void notePendingEvent(const QString& kind,const QString& text){
        if(!changePending)
            return;
        if(pendingKind.isEmpty()||teUndoKindPriority(kind)>teUndoKindPriority(pendingKind))
            pendingKind=kind;
        if(pendingEvents.size()<24)
            pendingEvents.append(kind+QLatin1Char(' ')+text);
    }

    /// True while a gesture is open (an automatic merge, an edit, ...).
    bool hasOpenChange() const { return changePending||changeDepth>0; }

    /**
     * @brief Moves the step's starting point to what is on screen now.
     *
     * Merge chips and the derived `+ − M` states change outside a gesture, and
     * they travel in the snapshots. Without this the next undo would restore the
     * chip state from before the click. Never called while a gesture is open: its
     * "before" state is exactly what must be kept.
     */
    void refreshUndoBaseline(){
        if(!hasOpenChange())
            syncUndoBaseline();
    }

    /// Opens a step, or joins the one already open.
    ///
    /// No snapshot is taken here: every hook runs *after* the change it reports,
    /// so the state before the gesture has to be the one kept from the last
    /// commit (see syncUndoBaseline).
    void beginChange(){
        ++changeDepth;
        changePending=true;
    }

    /// Closes it once the event that caused it has been fully handled.
    void endChange(){
        if(--changeDepth>0||destroying)
            return;
        if(!commitTimer){
            // A timer of its own instead of QTimer::singleShot(0, this, ...): the
            // singleShot overload keeps a weak reference to the context object, and
            // creating one while this list is being torn down trips Qt's
            // "QWeakPointer creation in a QObject being deleted" assert.
            commitTimer=new QTimer(this);
            commitTimer->setSingleShot(true);
            commitTimer->setInterval(0);
            connect(commitTimer,&QTimer::timeout,this,[this]{ commitChange(); });
        }
        commitTimer->start();
    }

    /**
     * @brief Turns the open step into a history entry.
     *
     * Called by the timer above, and directly by undo/redo so that a click
     * followed by Ctrl+Z in the same event still undoes the click.
     */
    void commitChange(){
        if(commitTimer)
            commitTimer->stop();
        if(changeDepth>0||!changePending)
            return;
        changePending=false;
        QVector<teTag*> afterOrigins;
        teTagSnapshotList after=snapshot(&afterOrigins);
        // A placeholder row is not content (see teSnapshotWithoutPlaceholders):
        // inserting one is not a step, and the state the next step starts from
        // stays the one before it. That is what makes "insert above, type, the
        // edit merges it away" a single undo - recording the placeholder first
        // is what made undo stop at "the empty row is back".
        const teTagSnapshotList beforeClean=teSnapshotWithoutPlaceholders(stateBeforePendingChange);
        const teTagSnapshotList afterClean=teSnapshotWithoutPlaceholders(after);
        if(afterClean!=beforeClean){
            const QString kind=nextGestureKind.isEmpty()?pendingKind:nextGestureKind;
            const teUndoStepInfo info=teDescribeUndoChange(beforeClean,afterClean,kind,pendingEvents);
            history.push(beforeClean,afterClean,info);
            emit undoStepCommitted(this,beforeClean,afterClean,info.kind,info.label,info.detail);
        }
        // The baseline is the state the *next* step starts from, so it moves
        // whether or not this one was worth recording. The live tag pointers
        // have to move with it: noteMergedForUndo() finds the snapshot entries
        // through them, and stale pointers made later merges mark nothing.
        stateBeforePendingChange=std::move(after);
        baselineTags=std::move(afterOrigins);
        pendingKind.clear();
        pendingEvents.clear();
        nextGestureKind.clear();
    }

    /// True when there is something to undo (an open step counts: undo flushes it).
    bool canUndo() const { return changePending||history.canUndo(); }
    /// While a step is open there is nothing to redo: closing it drops the redo
    /// branch, so offering redo and then throwing the click away would be a lie.
    bool canRedo() const { return !changePending&&history.canRedo(); }
    /**
     * @brief Hands out the state one undo (or redo) has to restore.
     *
     * Consumes the step: the cursor moves, so the next call is the next step.
     * The view applies the snapshots itself rather than reaching into the
     * history (a friend declaration cannot live in the shared library). Returns
     * false when there is nothing to undo/redo.
     */
    bool takeUndoSnapshot(teTagSnapshotList& out,teUndoStepInfo* info=nullptr);
    bool takeRedoSnapshot(teTagSnapshotList& out,teUndoStepInfo* info=nullptr);
    void clear(){
        std::lock_guard<std::recursive_mutex> lg(tagsMt);
        tags.clear();
        history.clear();
        pendingRetire.clear();
        syncUndoBaseline();
    }
    /// Unchecked access; `at()` is the bounds-checked variant.
    teTag& operator[](int index){
        return *tags[index];
    }
    /// Bounds-checked access. Returns nullptr when `index` is out of range.
    teTag* at(int index){
        if(index<0||index>=tags.size())
            return nullptr;
        return tags[index].get();
    }
    /// Bounds-checked access that keeps the owning shared_ptr alive.
    std::shared_ptr<teTag> shareAt(int index) const{
        if(index<0||index>=tags.size())
            return nullptr;
        return tags[index];
    }
    /**
     * @brief Takes the tag at `index` out of the list.
     *
     * No signal and no undo record: the caller (a model) owns the view
     * notifications and calls onTagMoved() once the row is back in place. Used
     * for dragging several rows at once, which is not a contiguous block move.
     */
    std::shared_ptr<teTag> takeTagOut(int index){
        if(index<0||index>=tags.size())
            return nullptr;
        return tags.takeAt(index);
    }
    /// Puts a tag back (same contract as takeTagOut()).
    void insertTagIn(int index,std::shared_ptr<teTag> tag){
        if(!tag)
            return;
        index=std::clamp(index,0,int(tags.size()));
        tags.insert(index,tag);
    }

    /// Removes duplicates.
    ///  - `tag == nullptr`: removes every duplicate pair in the list.
    ///  - `keepself == false`: returns true if an identical *other* tag exists
    ///    (nothing is removed).
    ///  - `keepself == true`: erases every *other* tag identical to `tag` and
    ///    returns true when something was erased.
    bool remove_duplicate(std::shared_ptr<teTag> tag=nullptr,bool keepself=false);

    int insert(int pos,std::shared_ptr<teTag>tag,int removeDuplicate=1,bool ifSendSignal=true);

    /// Removes and destroys the tag at `id`. Out-of-range ids are ignored.
    void erase(int id);
    /**
     * @brief Takes the tag out of the list *without* announcing it.
     *
     * The undo step is recorded, but no signal and no callback runs, so the
     * caller can finish its own structural change first and then call
     * notifyErased(). See the comment in the implementation.
     */
    std::shared_ptr<teTag> takeErased(int id);
    /// Announces an erase that takeErased() already performed.
    void notifyErased(std::shared_ptr<teTag> core,int id,bool ifemit=true);
    void erase(std::shared_ptr<teTag>core){
        const int index = tags.indexOf(core);
        if(index<0){
            telog("Can't find the pointer in taglist");
            return;
        }
        erase(index);
    }
    /**
     * @brief The single way to say "this tag is going away".
     *
     * Marks the tag (teTag::retired) and erases it, so the two steps cannot drift
     * apart: a tag that is marked but not erased stayed in the list, and one that
     * is erased without being marked came back through the editor that owned it.
     * Every hardcoded `type = teTag::deleteTag` site is meant to call this.
     *
     * While a RetireDeferrer is alive the erase is only queued: removing a tag
     * from inside the loop reading the list would invalidate the editor still
     * working on it.
     */
    void retire(std::shared_ptr<teTag> tag){
        if(!tag)
            return;
        // Idempotent on purpose: a control may have marked the tag itself (a merge
        // marks the tag it absorbed from inside filter()), and the caller that
        // walks the list afterwards must be able to hand it over again.
        tag->retired=true;
        if(tags.indexOf(tag)<0)
            return;                             // already erased
        if(std::find(pendingRetire.begin(),pendingRetire.end(),tag)==pendingRetire.end())
            pendingRetire.push_back(tag);
        if(retireDeferDepth==0)
            purgeRetired();
    }
    /// Erases every queued tag. Called by retire() and by RetireDeferrer.
    void purgeRetired(){
        // The erases below run the editors' callbacks, which may retire more tags:
        // work off a copy and loop until nothing is left.
        while(!pendingRetire.empty()){
            const std::vector<std::shared_ptr<teTag>> batch = pendingRetire;
            pendingRetire.clear();
            for(const std::shared_ptr<teTag>& tag : batch){
                const int pos = tags.indexOf(tag);
                if(pos>=0)
                    erase(pos);
            }
        }
    }
    /// True when the tag is marked as going away (or is already gone).
    static bool isRetired(const std::shared_ptr<teTag>& tag){
        return !tag||tag->retired;
    }
    /// Queues retire() for its lifetime and flushes once at the end.
    struct RetireDeferrer{
        teTagList* list;
        explicit RetireDeferrer(teTagList* in) : list(in){ if(list) ++list->retireDeferDepth; }
        ~RetireDeferrer(){
            if(list&&--list->retireDeferDepth==0)
                list->purgeRetired();
        }
        RetireDeferrer(const RetireDeferrer&)=delete;
        RetireDeferrer& operator=(const RetireDeferrer&)=delete;
    };

    /// Renames `core` (or the tag at `index`).
    /// `removeDuplicate == 1` merges: an existing tag with the same text is
    /// erased so the list never ends up with two identical tags.
    /// Returns -1 when the tag was absorbed (see teTagList::retire), 0 otherwise.
    int edit(std::shared_ptr<teTag>core,QString text,int removeDuplicate=1,bool ifemit=true);
    int edit(int index,QString text,int removeDuplicate=1,bool ifemit=true);

    void move(int originPos,int newPos);
    void move(std::shared_ptr<teTag>tag,int newPos);
    /**
     * @brief Moves `count` tags starting at `from` to `insertAt`.
     *
     * `insertAt` is an index in the list *after* the block was taken out, which
     * is what a model needs for QAbstractItemModel::moveRows(). Records the move
     * for undo/redo and emits tagMoved(), but does not announce anything to a
     * view - the caller owns the begin/endMoveRows() pair.
     */
    void reorderBlock(int from,int count,int insertAt);
    QString toText();
    int find(std::shared_ptr<teTag>in){
        return tags.indexOf(in);
    }
    virtual ~teTagList(){
        // A tag being destroyed announces itself, and an announcement opens a step:
        // during teardown there is nothing left to record, and the timer must not be
        // re-armed on an object that is going away.
        destroying=true;
        if(commitTimer)
            commitTimer->stop();
        changeDepth=0;
        changePending=false;
        tags.clear();
        onDestroy();
    }
    QVector<std::shared_ptr<teTag>> getTags(){
        return tags;
    }
    QList<std::shared_ptr<teTag>>::Iterator begin(){
        return tags.begin();
    }
    QList<std::shared_ptr<teTag>>::Iterator end(){
        return tags.end();
    }
    QList<std::shared_ptr<teTag>>::const_iterator begin()const {
        return tags.begin();
    }
    QList<std::shared_ptr<teTag>>::const_iterator end()const {
        return tags.end();
    }
    size_t size() const{
        return tags.size();
    }
    std::shared_ptr<teTag>& back(){
        return tags.back();
    }
    std::shared_ptr<teTag>const& back()const{
        return tags.back();
    }
protected:
    QVector<std::shared_ptr<teTag>> tags;
    /**
     * @brief The undo history of this list.
     *
     * It belongs to the list, not to the view: switching to another picture and
     * back keeps this picture's history, and because a step stores states rather
     * than pointers it survives the tags being rebuilt.
     */
    teUndoHistory history;
    /// The content at the start of the step being recorded.
    teTagSnapshotList stateBeforePendingChange;
    /// The live tags those snapshot entries were taken from, same order. Only used
    /// to find a snapshot entry again while the step is open (a merge marks two of
    /// them); they are raw on purpose - nothing here dereferences them.
    QVector<teTag*> baselineTags;
    /// True while a step is open (see beginChange/commitChange).
    bool changePending=false;
    /// How many nested change notifications are running right now.
    int changeDepth=0;
    /// Closes the open step at the end of the current event (see endChange).
    QTimer* commitTimer=nullptr;
    /// Set while this list is being destroyed: nothing may schedule a commit then.
    bool destroying=false;
    /// Kind/events collected while the current step is open (see notePendingEvent).
    QString pendingKind;
    QStringList pendingEvents;
    /// Explicit name for the next committed step (see setNextGestureKind).
    QString nextGestureKind;
signals:
    void tagInserted(std::shared_ptr<teTag>);
    void tagEdited(std::shared_ptr<teTag>);
    void tagErased(std::shared_ptr<teTag>);
    /// Emitted whenever the order changed (used by the model based tag list,
    /// which cannot see the reorder any other way).
    void tagMoved(std::shared_ptr<teTag>);
    /// A recorded undo step just closed (before/after are the cleaned snapshots
    /// saved in the history). The host keeps a session-wide history from these.
    void undoStepCommitted(teTagList* list,const teTagSnapshotList& before,
                           const teTagSnapshotList& after,const QString& kind,
                           const QString& label,const QString& detail);
};

/**
 * @brief tqe's "Normalize tags" option (saved in config.json, default on).
 *
 * When enabled, every caption text that goes through splitTextToPieces() is
 * normalised to the spelling this program works with:
 *   - `_` becomes a space (Danbooru-style tags never keep the underscore);
 *   - `\(` and `\)` lose the backslash.
 * The flag lives in common because the parser lives here; programs that do not
 * want it (gallery_info) simply never turn it on.
 */
void setTagTextNormalization(bool on);
bool tagTextNormalization();
/// Applies the rule above to one piece of text (also used directly by callers).
QString normalizeTagText(const QString& text);

/**
 * @brief True when this tag is written on save, given its merge review state.
 *
 * The strike-through in the lists means "this one will not be written", so it
 * has to follow the same rule as the writer (tqe's mergeKeepsTag):
 *   Added   -> written only while active (`+` on)
 *   Removed -> written only while NOT active (`-` on deletes it)
 *   else    -> always written
 */
inline bool tagSurvivesMerge(TagMergeState state,bool active)
{
    switch(state){
    case TagMergeState::Added:   return active;
    case TagMergeState::Removed: return !active;
    default:                     return true;
    }
}

/// One piece of a caption file: a tag or a sentence (see splitTextToPieces).
struct ParsedPiece {
    QString text;
    bool sentence = false;
};

// [tag / sentence] -> Text
template <class Getter>
QString serializePieces(int count, Getter getter, bool includeSentence = true)
{
    QString out;

    bool havePrev = false;
    bool prevSentence = false;

    for (int i = 0; i < count; ++i) {
        std::shared_ptr<teTag> tag = getter(i);
        if (!tag)
            continue;

        const bool curSentence = (tag->type == teTag::sentence);

        if (!includeSentence && curSentence)
            continue;

        QString curText = static_cast<QString>(*tag);

        // sentence forced period complement
        if (curSentence) {
            curText = curText.trimmed();
            if (!curText.endsWith('.'))
                curText += '.';
        }

        // Handles the separation between the previous element and the current element
        if (havePrev) {

            // tag -> tag
            if (!prevSentence && !curSentence) {
                out += ", ";
            }

            // tag -> sentence
            else if (!prevSentence && curSentence) {
                out += "\n";
            }

            // sentence -> tag
            else if (prevSentence && !curSentence) {
                out += "\n";
            }

            // sentence -> sentence
            else {
                out += " ";
            }
        }

        out += curText;

        havePrev = true;
        prevSentence = curSentence;
    }

    return out;
}

/**
 * @brief The program's tag table, asked by the caption splitter.
 *
 * A '.' inside a tag the table knows ("ssss.gridman", ". .", "...") is not the
 * end of a sentence; the comma-separated piece is simply a tag. Installed by the
 * program (tqe: the `ctags` index). Null keeps the dot heuristics only.
 */
using TagLookup = std::function<bool(const QString&)>;
void setTagLookup(TagLookup lookup);

// Text -> [tag / sentence]
QList<ParsedPiece> splitTextToPieces(const QString& raw);

#endif // TAGVIEW_TAG_H
