#ifndef DUPLICATEPAIRLISTVIEW_H
#define DUPLICATEPAIRLISTVIEW_H

/*
 * DuplicatePairListView - Picture pair list of ImageDeduplicateWindow
 *
 * Each item displays:
 * [Thumbnail A][3px][Thumbnail B] │ pHash distance: xx ORB similarity: xx%
 * │ Size comparison: A > B Quality comparison: A(png 101) vs B(jpg 90)
 *                           │ pix diff: x.xxxxxx         State: Pending
 * │ rootInputFolder Name: filename
 *
 * The two thumbnails are aligned to the left as a whole, with the longest side 128. Lazy loading of thumbnails: only the "rows that really want to be displayed" are counted.
 *
 * Interaction:
 * - Left-click (without modifier keys) an item other than Invalid -> Request to jump to the main display area to pair;
 * - Ctrl/Shift multiple selection -> only affects the selection set, not m_currentIndex and the main display area;
 * - Right click -> Pop-up menu (without changing the selected item): Change status in batches (process in order), open A/B in the resource manager;
 * - Click on the Invalid item -> Request to jump to "the one pair that caused it Invalid" (A takes precedence).
 */

#include "deduppch.h"

class DuplicatePairListView;

/* All the information that needs to be displayed in a row in the list (it is a read-only snapshot of PairInfo to avoid direct access across threads) */
struct DuplicatePairItem {
    int pairIndex = -1;
    int idxA = -1;
    int idxB = -1;

    /* Basic information of A/B */
    QString pathA, pathB;
    QString rootA, rootB;                     // rootInputFolder
    QSize sizeA{0, 0}, sizeB{0, 0};
    qint64 filesizeA = 0, filesizeB = 0;
    QString formatA, formatB;
    int qualityA = -1, qualityB = -1;
    int qualityRankA = 0, qualityRankB = 0;   // Calculated by ImageDeduplicateWindow and passed in

    bool inDuplicateA = false, inDuplicateB = false;

    /* Duplicate check indicator */
    int pHashDistance = INT_MAX;
    int dHashDistance = INT_MAX;
    double orbMatchRatio = 0.0;

    /* Pixel difference (refreshed after asynchronous calculation) */
    bool pixelDiffComputed = false;
    double pixelDiffRatio = 1.0;

    /* Status(PairState) */
    int state = 0;
    /*
     * Superposition state: When state is Invalid*, record "this side has been deleted by this pair" (bit 1=A, bit 2=B).
     * The list appears as "InvalidA + RemovedB" - both are facts, you can't leave just one.
     */
    int removedMask = 0;
    /*
     * The second superposition axis: which side has been removed by [other pair] (bit 1=A, bit 2=B).
     *
     * Unlike removedMask, it is valid for any state - the pair dropped by jump
     * (Skipped) may still be invalid because another pair has deleted one of them, and the list must be displayed.
     * "Skipped + InvalidB", click it and it will be treated as invalid (jump back to the pair that caused the accident).
     */
    int invalidMask = 0;
    /*
     * Filter mode: This line is pinned to the A bit of the picture (-1 = normal mode).
     * It is only used to draw a mark on the row to let the user know that "you are now looking at the filter results, not the entire table."
     */
    int filterAnchor = -1;

    /* Lazy loaded thumbnail (does not write back FileEntry) */
    QImage thumbA, thumbB;
};

/*
 * The batch operation type in the right-click menu corresponds to ImageDeduplicateWindow::applyActionToPair.
 * Note: It is transmitted through the int signal parameter, so the new value will always be [added later].
 * Don't insert it in the middle - otherwise the old subscript will be completely misaligned (for example, SetRemovedB becomes "skip").
 */
enum class PairBatchAction {
    SetRemovedA = 0,
    SetRemovedB,
    SetSkipped,
    SetPending,
    SetRemovedBoth   // Append: Batch "remove both"
};

/* ============================ Model ============================ */
class DuplicatePairListModel : public QAbstractListModel
{
    Q_OBJECT
public:
    explicit DuplicatePairListModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;

    void setItems(QVector<DuplicatePairItem> &&items);
    void clearItems();
    int count() const { return m_items.size(); }

    const DuplicatePairItem *itemAt(int row) const;
    int rowForPairIndex(int pairIndex) const;
    int pairIndexAt(int row) const;

    /* Partial refresh: Notify view after changing model content */
    void notifyRowChanged(int row);
    /*
     * Status line refresh must be transmitted together with two superimposed bits.
     * If only state is transmitted, the composite status of "Skipped + InvalidB" will never be refreshed during row-level refresh.
     * (state has not changed, invalidMask has changed), the list looks like it has not taken effect.
     */
    void setRowState(int row, int state, int removedMask, int invalidMask);
    void setRowPixelDiff(int row, bool computed, double ratio);
    void setRowMetrics(int row, int pHashDistance, int dHashDistance, double orbMatchRatio);

    /* Lazy loading: put the calculated thumbnail in */
    void setThumbnail(int row, bool isA, const QImage &img);

private:
    QVector<DuplicatePairItem> m_items;
    QHash<int, int> m_pairIndexToRow;
};

/* ============================ Delegate ============================ */
class DuplicatePairListDelegate : public QStyledItemDelegate
{
    Q_OBJECT
public:
    explicit DuplicatePairListDelegate(DuplicatePairListView *view, QObject *parent = nullptr);

    void paint(QPainter *painter, const QStyleOptionViewItem &option,
               const QModelIndex &index) const override;
    QSize sizeHint(const QStyleOptionViewItem &option,
                   const QModelIndex &index) const override;

private:
    DuplicatePairListView *m_view = nullptr;
};

/* ============================ View ============================ */
class DuplicatePairListView : public QListView
{
    Q_OBJECT
public:
    explicit DuplicatePairListView(QWidget *parent = nullptr);

    /* Rebuild the entire list (called after scanning is completed/sorting changes) */
    void setPairs(const QVector<DuplicatePairItem> &items);
    /* Only refresh one row (called by ImageDeduplicateWindow when the status/pixdiff/ indicator changes) */
    void updatePairRow(int pairIndex, int state, int removedMask, int invalidMask,
                       bool pixelComputed, double pixelRatio);
    void updatePairRowMetrics(int pairIndex, int pHashDistance, int dHashDistance,
                              double orbMatchRatio);
    /* Lazy loading of calculated thumbnails */
    void setThumbnail(int pairIndex, bool isA, const QImage &img);
    /* Clear (for clearState) */
    void clearPairs();

    int pairIndexAt(int row) const;
    int rowForPairIndex(int pairIndex) const;


    /*
     * Let the list select the row corresponding to m_currentIndex.
     *
     * scrollMode decides "whether to move the scroll bar" - this is the key to decoupling [selected state synchronization] and [view jump]:
     * - ScrollAlways: Programmatic jump (button/shortcut key removeA/Jump, previous, auto after deduplication
     * Jumping to the next Pending, jumping after batch operation) must scroll the target line into the field of view;
     * When the target row is already visible, only EnsureVisible is used to avoid the abrupt displacement of "click to center";
     * - ScrollNever: Only the selected state is synchronized, and the scroll bar is not touched at all.
     *
     * When the user clicks/selects any list item with the mouse, go to ScrollNever:
     * He was already looking at this line, and moving it to the center was unnecessary and would lose the scroll position.
     *
     * When index goes out of bounds: Clear all selections; only ScrollAlways will scroll to the top/bottom.
     */
    enum ScrollMode { ScrollNever, ScrollAlways };
    void syncCurrentIndex(int index, int pairCount, ScrollMode scrollMode = ScrollAlways);

    /* The currently selected pair (there may be more than one when selecting multiple selections) */
    QVector<int> selectedPairIndices() const;
    /* The current main display corresponds to pair, -1 means no */
    int currentPairIndex() const;

    /*
     * Filter mode switch (set by ImageDeduplicateWindow when entering and exiting filtering).
     * Only affects which items are placed in the right-click menu: only "Remove the other side" is meaningful in the filter.
     */
    void setFilterMode(bool on) { m_filterMode = on; }
    bool filterMode() const { return m_filterMode; }
    /* Whether the filtering function is available in this session (not supported in Deferred mode, see startSimilarityFilter) */
    void setFilterAvailable(bool on) { m_filterAvailable = on; }

    /*
     * The main display area is waiting for pictures (when switching to pair, the displayed picture has not yet been decoded, and the window will not switch to current for the time being).
     * During this time, the current row of the list is still the previous pair, and the user may already be looking at the new position -
     * Make a note of it, and you can directly see in the Shift log whether there is a problem during this window period.
     */

    /* The agent calls back in paint to mark that a certain row and a certain side have been drawn (for lazy loading) */
    void markRowPainted(int row, bool isA) const;

    /*
     * Anchor row for region selection (-1 = no anchors yet).
     *
     * The reason why it is not left to QAbstractItemView built-in Shift selection:
     * Its range is "currentIndex of selectionModel -> click row", while currentIndex
     * Pushed by the outside (setPairs reconstruction / syncCurrentIndex / clear selection), once a certain path
     * Forgot to synchronize (for example, reset current to line 0 during reconstruction), the next time Shift+ left click
     * Select all the way down from that row - the performance is "sometimes starting area selection from a very early position".
     *
     * Remember the anchor point here: it will be updated when pressing the normal left button/Ctrl+ left button or selecting it programmatically.
     * The left key of Shift+ is calculated by applyRangeSelection() and has nothing to do with the internal state of Qt.
     */
    int selectionAnchorRow() const { return m_anchorRow; }

signals:
    /* Left-clicked on a pair that is not Invalid, requesting the main window to jump. */
    void pairActivated(int pairIndex);
    /* Clicked pair of Invalid, requesting to jump to the pair that led to it invalid */
    void invalidPairActivated(int pairIndex, bool preferA);
    /* Lazy Loading: These thumbnails of pair are now required */
    void lazyLoadRequested(const QVector<int> &pairIndices);
    /*
     * Right-click request: Unified menu content/style is built by ImageDeduplicateWindow
     * (It only has information such as PairInfo, directory direction, filtering status, and mode).
     * targets is a multi-select set (when there is only one item, it is this row).
     */
    void contextMenuRequested(int pairIndex, const QVector<int> &targets, const QPoint &globalPos);

protected:
    void mousePressEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;
    /*
     * a / s / d / space is the shortcut key for ImageDeduplicateWindow (remove A/ remove B/ remove both/switch AB),
     * They must continue to bubble up here - otherwise when the list gets focus:
     * Spaces will be eaten by QAbstractItemView as "selected current item";
     * The letter will trigger the keyboard incremental search of QListView (keyboardSearch), causing the selected items to jump randomly.
     */
    void keyPressEvent(QKeyEvent *event) override;

private slots:
    void onScrollValueChanged(int value);
    void flushLazyLoad();

private:
    void emitLazyLoadForVisibleRows();
    /* Continuous area selection from the anchor point row to row (left click on Shift+); when anchor is invalid, it degrades to only selecting row */
    void applyRangeSelection(int row);

    DuplicatePairListModel *m_model = nullptr;
    bool m_filterMode = false;
    bool m_filterAvailable = true;
    DuplicatePairListDelegate *m_delegate = nullptr;

    bool m_pressWasPlain = true;      // Whether there is no Ctrl/Shift this time (if there is, only multiple selection, no jump)
    int  m_pressedPairIndex = -1;
    int  m_anchorRow = -1;            // Area selection anchor line, see comments on selectionAnchorRow()
    /*
     * Set during programmatic restoration currentIndex (drag multiple selections, release, right-click menu is closed):
     * That restore was not "the user changed the current row", and the anchor point should not follow.
     */
    bool m_suppressAnchorFromCurrent = false;
    /*
     * The Shift+click press was swallowed here (not handed to the base class);
     * mouse moves must not reach the base while set, or it would drag from the
     * stale "pressed row" of the previous ordinary click.
     */
    bool m_shiftPressSwallowed = false;

    /*
     * Drag multiple selections (hold down the left button and move across several lines).
     *
     * Never send pairActivated: again when you let go, that will cause the window to syncCurrentIndex(ClearAndSelect),
     * The entire selection immediately collapses into one line - what the user sees is "multiple selections were made while dragging, and only the pressed line is left when the hand is released."
     * Here we rely on "how far we have traveled from the pressed point to the released point" instead of intercepting mouseMove ——
     * The selection itself is the built-in behavior of QListView, as long as you don't interrupt it.
     */
    QPoint m_pressPos;
    int    m_currentRowBeforePress = -1;   // Drag only to change the selected area, current to return to the line before pressing

    mutable QSet<int> m_paintedRowsA;
    mutable QSet<int> m_paintedRowsB;
    QTimer *m_lazyTimer = nullptr;
    QSet<int> m_requestedRows;

    /*
     * setPairs needs to "return the scroll position to the user" after reconstruction, but after model reset the scroll bar is range
     * It may not be calculated yet, so setValue at that moment will be replaced by clamp, which needs to be postponed to the next round of event loop.
     *
     * Use an auto-incremented token to invalidate this delayed recovery:
     * If syncCurrentIndex (ScrollAlways) has already rolled into position due to "jump" before this,
     * Just +1 the token and let the delayed callback give up directly - otherwise it will drag the view that the user just jumped back to its original place.
     */
    int m_scrollRestoreToken = 0;
};

#endif // DUPLICATEPAIRLISTVIEW_H
