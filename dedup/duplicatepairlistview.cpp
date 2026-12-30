#include "duplicatepairlistview.h"
#include "deduputils.h"

#include "dedupenv.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSignalBlocker>

using namespace dedup;

namespace {

constexpr int kThumbSize = dedup::kThumbnailMaxSize;  // 128
constexpr int kThumbGap  = 3;
constexpr int kMargin    = 6;
/* Left border of two columns of text: after two thumbnails (including spacing) */
constexpr int kCol1Left  = kMargin + kThumbSize + kThumbGap + kThumbSize + 12;
constexpr int kColGap    = 18;
constexpr int kLineCount = 4;
constexpr int kFontSize  = 12;
constexpr int kRowHeight = kThumbSize + 2 * kMargin;

QString pairStateName(int state)
{
    switch (state) {
    case 0: return QStringLiteral("Pending");
    case 1: return QStringLiteral("RemovedA");
    case 2: return QStringLiteral("RemovedB");
    case 3: return QStringLiteral("RemovedBoth");
    case 4: return QStringLiteral("Skipped");
    case 5: return QStringLiteral("InvalidA");
    case 6: return QStringLiteral("InvalidB");
    case 7: return QStringLiteral("InvalidBoth");
    default: return QStringLiteral("Unknown");
    }
}

bool isInvalidState(int state)
{
    return state == 5 || state == 6 || state == 7;
}

QColor stateColor(int state)
{
    switch (state) {
    case 0:  return QColor(220, 220, 220);   // Pending
    case 1:
    case 2:
    case 3:  return QColor(120, 200, 255);   // Removed*
    case 4:  return QColor(200, 200, 130);   // Skipped
    case 5:
    case 6:
    case 7:  return QColor(255, 120, 120);   // Invalid*
    default: return QColor(220, 220, 220);
    }
}

QString compareMark(qint64 a, qint64 b)
{
    if (a == b) return QStringLiteral("=");
    return (a > b) ? QStringLiteral(">") : QStringLiteral("<");
}

QString formatSizeText(const QSize &s)
{
    return QStringLiteral("%1x%2").arg(s.width()).arg(s.height());
}

QString fileNameOf(const QString &path)
{
    if (path.isEmpty()) return QStringLiteral("?");
    return QFileInfo(path).fileName();
}

QString folderNameOf(const QString &path)
{
    if (path.isEmpty()) return QStringLiteral("?");
    const QString name = QFileInfo(path).fileName();
    return name.isEmpty() ? QStringLiteral("?") : name;
}

/* The immediate parent directory where the file is located (normalized: cleanPath + lowercase; Windows case/separator insensitive) */
QString parentDirOfPath(const QString &path)
{
    if (path.isEmpty()) return QString();
    return QDir::cleanPath(QFileInfo(path).absolutePath()).toLower();
}

} // namespace

/* ============================ Model ============================ */

DuplicatePairListModel::DuplicatePairListModel(QObject *parent)
    : QAbstractListModel(parent)
{
}

int DuplicatePairListModel::rowCount(const QModelIndex &parent) const
{
    if (parent.isValid()) return 0;
    return m_items.size();
}

QVariant DuplicatePairListModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_items.size())
        return QVariant();

    const DuplicatePairItem &it = m_items[index.row()];

    switch (role) {
    case Qt::DisplayRole:
        return QStringLiteral("%1:%2 | %3:%4")
            .arg(folderNameOf(it.rootA), fileNameOf(it.pathA),
                 folderNameOf(it.rootB), fileNameOf(it.pathB));
    case Qt::ToolTipRole:
        return QStringLiteral("A: %1\nB: %2\nState: %3")
            .arg(it.pathA, it.pathB, pairStateName(it.state));
    case Qt::UserRole:      return it.pairIndex;
    case Qt::UserRole + 1:  return it.state;
    case Qt::UserRole + 2:  return it.pHashDistance;
    case Qt::UserRole + 3:  return it.orbMatchRatio;
    case Qt::UserRole + 4:  return it.pixelDiffComputed;
    case Qt::UserRole + 5:  return it.pixelDiffRatio;
    default:                return QVariant();
    }
}

void DuplicatePairListModel::setItems(QVector<DuplicatePairItem> &&items)
{
    beginResetModel();
    m_items = std::move(items);
    m_pairIndexToRow.clear();
    m_pairIndexToRow.reserve(m_items.size());
    for (int i = 0; i < m_items.size(); ++i)
        m_pairIndexToRow.insert(m_items[i].pairIndex, i);
    endResetModel();
}

void DuplicatePairListModel::clearItems()
{
    beginResetModel();
    m_items.clear();
    m_pairIndexToRow.clear();
    endResetModel();
}

const DuplicatePairItem *DuplicatePairListModel::itemAt(int row) const
{
    if (row < 0 || row >= m_items.size()) return nullptr;
    return &m_items[row];
}

int DuplicatePairListModel::rowForPairIndex(int pairIndex) const
{
    return m_pairIndexToRow.value(pairIndex, -1);
}

int DuplicatePairListModel::pairIndexAt(int row) const
{
    if (row < 0 || row >= m_items.size()) return -1;
    return m_items[row].pairIndex;
}

void DuplicatePairListModel::notifyRowChanged(int row)
{
    if (row < 0 || row >= m_items.size()) return;
    const QModelIndex idx = index(row, 0);
    emit dataChanged(idx, idx, {Qt::DisplayRole, Qt::UserRole + 1, Qt::UserRole + 2,
                                Qt::UserRole + 3, Qt::UserRole + 4, Qt::UserRole + 5});
}

void DuplicatePairListModel::setRowState(int row, int state, int removedMask, int invalidMask)
{
    if (row < 0 || row >= m_items.size()) return;
    DuplicatePairItem &it = m_items[row];
    if (it.state == state && it.removedMask == removedMask && it.invalidMask == invalidMask)
        return;
    it.state = state;
    it.removedMask = removedMask;
    it.invalidMask = invalidMask;
    notifyRowChanged(row);
}


void DuplicatePairListModel::setRowPixelDiff(int row, bool computed, double ratio)
{
    if (row < 0 || row >= m_items.size()) return;
    m_items[row].pixelDiffComputed = computed;
    m_items[row].pixelDiffRatio = ratio;
    notifyRowChanged(row);
}

void DuplicatePairListModel::setRowMetrics(int row, int pHashDistance, int dHashDistance,
                                           double orbMatchRatio)
{
    if (row < 0 || row >= m_items.size()) return;
    m_items[row].pHashDistance = pHashDistance;
    m_items[row].dHashDistance = dHashDistance;
    m_items[row].orbMatchRatio = orbMatchRatio;
    notifyRowChanged(row);
}

void DuplicatePairListModel::setThumbnail(int row, bool isA, const QImage &img)
{
    if (row < 0 || row >= m_items.size()) return;

    if (isA) {
        if (!m_items[row].thumbA.isNull()) return;
        m_items[row].thumbA = img;
    } else {
        if (!m_items[row].thumbB.isNull()) return;
        m_items[row].thumbB = img;
    }
    notifyRowChanged(row);
}

/* ============================ Delegate ============================ */

DuplicatePairListDelegate::DuplicatePairListDelegate(DuplicatePairListView *view, QObject *parent)
    : QStyledItemDelegate(parent), m_view(view)
{
}

QSize DuplicatePairListDelegate::sizeHint(const QStyleOptionViewItem &option,
                                          const QModelIndex &index) const
{
    Q_UNUSED(option);
    Q_UNUSED(index);
    return QSize(760, kRowHeight);
}

void DuplicatePairListDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option,
                                      const QModelIndex &index) const
{
    if (!painter || !index.isValid()) return;

    const DuplicatePairListModel *model =
        qobject_cast<const DuplicatePairListModel*>(index.model());
    if (!model) return;
    const DuplicatePairItem *item = model->itemAt(index.row());
    if (!item) return;

    painter->save();
    painter->setRenderHint(QPainter::Antialiasing, false);

    const QRect r = option.rect;
    const bool selected = option.state & QStyle::State_Selected;
    const bool invalid = isInvalidState(item->state);

    if (selected)
        painter->fillRect(r, QColor(30, 125, 93));
    else if (invalid)
        painter->fillRect(r, QColor(60, 26, 26));
    else if (option.state & QStyle::State_MouseOver)
        painter->fillRect(r, QColor(38, 31, 56));
    else
        painter->fillRect(r, QColor(24, 24, 40));

    // ===== Two thumbnails, aligned to the left, spaced 3px =====
    const QRect thumbARect(r.left() + kMargin, r.top() + kMargin, kThumbSize, kThumbSize);
    const QRect thumbBRect(thumbARect.right() + 1 + kThumbGap, r.top() + kMargin,
                           kThumbSize, kThumbSize);

    auto drawThumb = [&](const QRect &box, const QImage &img, const QString &path, bool isA) {
        painter->fillRect(box, QColor(12, 12, 24));

        if (!img.isNull()) {
            const QSize scaled = img.size().scaled(box.size(), Qt::KeepAspectRatio);
            const QRect dst(box.left() + (box.width() - scaled.width()) / 2,
                            box.top() + (box.height() - scaled.height()) / 2,
                            scaled.width(), scaled.height());
            painter->drawImage(dst, img);
            return;
        }

        // The thumbnail is not available yet -> register lazy loading and display the file name placeholder first
        if (m_view) m_view->markRowPainted(index.row(), isA);

        QFont f(appFontFamily());
        f.setPixelSize(11);
        painter->setFont(f);
        painter->setPen(QColor(120, 120, 140));
        const QFontMetrics fm(f);
        painter->drawText(box.adjusted(4, 4, -4, -4), Qt::AlignCenter | Qt::TextWordWrap,
                          fm.elidedText(fileNameOf(path), Qt::ElideMiddle, box.width() - 8));
    };

    drawThumb(thumbARect, item->thumbA, item->pathA, true);
    drawThumb(thumbBRect, item->thumbB, item->pathB, false);

    // ===== Text on the right: two columns, the last line alone =====
    const int textLeft  = r.left() + kCol1Left;
    const int textWidth = std::max(80, r.width() - kCol1Left - kMargin);
    const int colWidth  = std::max(60, (textWidth - kColGap) / 2);
    const int col2Left  = textLeft + colWidth + kColGap;

    QFont font(appFontFamily());
    font.setPixelSize(kFontSize);
    painter->setFont(font);
    const QFontMetrics fm(font);

    const int lineHeight = std::max(fm.height(), (kRowHeight - 2 * kMargin) / kLineCount);
    const int topY = r.top() + kMargin;

    auto drawCell = [&](int col, int line, const QString &text, const QColor &color) {
        const int left = (col == 0) ? textLeft : col2Left;
        painter->setPen(color);
        painter->drawText(left, topY + line * lineHeight + fm.ascent(),
                          fm.elidedText(text, Qt::ElideMiddle, colWidth));
    };

    const QColor plain(230, 230, 230);

    // Line 0: pHash distance | ORB similarity
    drawCell(0, 0,
             QStringLiteral("pHash distance: %1")
                 .arg(item->pHashDistance == INT_MAX ? QStringLiteral("-")
                                                     : QString::number(item->pHashDistance)),
             plain);
    drawCell(1, 0,
             QStringLiteral("ORB similarity: %1%").arg(item->orbMatchRatio * 100.0, 0, 'f', 1),
             plain);

    // Row 1: Size comparison | Quality comparison
    const qint64 areaA = static_cast<qint64>(item->sizeA.width()) * item->sizeA.height();
    const qint64 areaB = static_cast<qint64>(item->sizeB.width()) * item->sizeB.height();
    const double areaRatio = (areaB > 0) ? 100.0 * areaA / areaB : 0.0;

    drawCell(0, 1,
             QStringLiteral("Size: %1 %2 %3 (%4%)")
                 .arg(formatSizeText(item->sizeA), compareMark(areaA, areaB),
                      formatSizeText(item->sizeB))
                 .arg(areaRatio, 0, 'f', 1),
             plain);
    /* Quality row: qualityRank in brackets, JPEG is fixed with DQT estimated value, lossless format 101 */
    drawCell(1, 1,
             QStringLiteral("Quality: %1(%2) %3 %4(%5)")
                 .arg(item->formatA).arg(item->qualityRankA)
                 .arg(compareMark(item->qualityRankA, item->qualityRankB))
                 .arg(item->formatB).arg(item->qualityRankB),
             plain);

    // Row 2: pix diff | State
    drawCell(0, 2,
             item->pixelDiffComputed
                 ? QStringLiteral("pix diff: %1").arg(item->pixelDiffRatio, 0, 'f', 8)
                 : QStringLiteral("pix diff: computing..."),
             plain);
    /*
     * The status text must be able to express the "superposition state": invalid + removed at the same time.
     * Example: A pair of pictures invalid and d (d-e) were processed in the filter, and then e was deleted.
     * This pair is both "because d is invalid" and "e has been deleted by this pair". If only one is displayed, information will be lost.
     */
    QString stateText = pairStateName(item->state);
    if (isInvalidState(item->state) && item->removedMask != 0) {
        QStringList extra;
        if (item->removedMask & 1) extra << QStringLiteral("RemovedA");
        if (item->removedMask & 2) extra << QStringLiteral("RemovedB");
        if (!extra.isEmpty())
            stateText += QStringLiteral(" + ") + extra.join(QLatin1Char('+'));
    }
    /*
     * The second superimposed axis: state is not Invalid*, but one side has been removed by another pair.
     * Example: A-B was deleted by jump, and then B was deleted in B-C - A-B is still Skipped,
     * But its B is no longer in its original place and cannot be restored or operated. Just showing "Skipped" would be deceiving.
     */
    if (!isInvalidState(item->state) && item->invalidMask != 0) {
        QStringList extra;
        if (item->invalidMask & 1) extra << QStringLiteral("InvalidA");
        if (item->invalidMask & 2) extra << QStringLiteral("InvalidB");
        if (!extra.isEmpty())
            stateText += QStringLiteral(" + ") + extra.join(QLatin1Char('+'));
    }
    if (item->filterAnchor >= 0)
        stateText.prepend(QStringLiteral("FILTER | "));
    drawCell(1, 2, QStringLiteral("State: %1").arg(stateText),
             (isInvalidState(item->state) || item->invalidMask != 0)
                 ? stateColor(5)          // As long as one side is missing, it will be displayed as invalid in red.
                 : stateColor(item->state));

    // Line 3: rootInputFolder Name: filename (the last line alone)
    const QString line4 = QStringLiteral("%1:%2   |   %3:%4")
                              .arg(folderNameOf(item->rootA), fileNameOf(item->pathA),
                                   folderNameOf(item->rootB), fileNameOf(item->pathB));
    painter->setPen(QColor(170, 210, 255));
    painter->drawText(textLeft, topY + 3 * lineHeight + fm.ascent(),
                      fm.elidedText(line4, Qt::ElideMiddle, textWidth));

    painter->restore();
}

/* ============================ View ============================ */

DuplicatePairListView::DuplicatePairListView(QWidget *parent)
    : QListView(parent)
{
    m_model = new DuplicatePairListModel(this);
    m_delegate = new DuplicatePairListDelegate(this, this);

    setModel(m_model);
    setItemDelegate(m_delegate);

    setFlow(QListView::TopToBottom);
    setWrapping(false);
    setResizeMode(QListView::Adjust);
    setUniformItemSizes(true);
    setSelectionMode(QAbstractItemView::ExtendedSelection);   // Support Ctrl/Shift multiple selection
    setSelectionBehavior(QAbstractItemView::SelectRows);
    setEditTriggers(QAbstractItemView::NoEditTriggers);
    setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setMouseTracking(true);
    setSpacing(2);
    setContextMenuPolicy(Qt::DefaultContextMenu);   // Take our rewritten contextMenuEvent

    // Only used for browsing and batch operations, does not receive files drop
    setAcceptDrops(false);
    setDragEnabled(false);
    setDragDropMode(QAbstractItemView::NoDragDrop);
    if (viewport()) viewport()->installEventFilter(this);

    /*
     * The anchor point follows the current line.
     *
     * Previously, anchor points were only updated on three paths (normal left click, ↑↓ keyboard navigation, syncCurrentIndex),
     * And currentIndex may also be pushed away by other places (reconstruction, backfill after rearrangement, any "smooth synchronization"
     * Click to select the branch of "). As long as there is a path without an anchor point, it will appear
     * "The screen is currently stopped at 2901, but the left button of Shift+ selects a large area starting from the previous 2824."
     *
     * Rather than blocking each path, it’s better to nail down the invariant: **Anchor point = the current row that the user sees**.
     * Dragging Shift/ only changes the selection set, not current, so adding hooks here will not destroy the area selection.
     */
    if (selectionModel()) {
        connect(selectionModel(), &QItemSelectionModel::currentRowChanged, this,
                [this](const QModelIndex &cur, const QModelIndex &) {
                    /*
                     * Exception: After the drag/right-click menu is completed, we [intentionally] restore current to the row before pressing
                     * (current represents pair that is being displayed in the main display area and should not be taken away by the multi-select),
                     * That restore shouldn't drag the anchor point back with it.
                     */
                    if (m_suppressAnchorFromCurrent) return;
                    m_anchorRow = cur.isValid() ? cur.row() : -1;
                });
    }

    // Lazy loading: summarized once after scrolling/size change/redrawing
    m_lazyTimer = new QTimer(this);
    m_lazyTimer->setSingleShot(true);
    m_lazyTimer->setInterval(60);
    connect(m_lazyTimer, &QTimer::timeout, this, &DuplicatePairListView::flushLazyLoad);

    if (verticalScrollBar())
        connect(verticalScrollBar(), &QScrollBar::valueChanged,
                this, &DuplicatePairListView::onScrollValueChanged);
}

void DuplicatePairListView::setPairs(const QVector<DuplicatePairItem> &items)
{
    /*
     * Rebuilding the entire model (beginResetModel/endResetModel) will clear the selection and scroll position together.
     * The number of pair is in the thousand level. The scroll position of ListView is rolled by pixels. If no processing is done after reconstruction,
     * The user will lose the position he has been scrolling for a long time - the performance is that the list will bounce back to the top/current item every time the status changes.
     *
     * Note the scroll position here, and then return to the same pair after reconstruction (press pairIndex instead of the line number,
     * Because the line number may have changed after reordering/status change). If you can't find it, keep it at the top.
     */
    const int keepPairIndex = currentPairIndex();
    const int keepScroll = verticalScrollBar() ? verticalScrollBar()->value() : 0;

    /*
     * 用户在重建前有多选(Ctrl+A 全选 / Shift 选一段 / 拖动多选)时,记下
     * 被选的 pairIndex 集合,重建后按 pairIndex 恢复选区 —— 否则后台同步
     * (排序结束、状态变化、filter 列表填充后的 displayPairByIndex 等)触发
     * rebuildPairList -> setPairs,一下子就把多选塌成当前一行,
     * 表现就是"filter 列表加载完又刷新一下,全选丢了"。
     */
    QVector<int> keepSelectedPairs;
    if (selectionModel()) {
        const QModelIndexList rows = selectionModel()->selectedRows();
        if (rows.size() > 1) {
            keepSelectedPairs.reserve(rows.size());
            for (const QModelIndex &idx : rows) {
                const int pi = m_model->pairIndexAt(idx.row());
                if (pi >= 0)
                    keepSelectedPairs.push_back(pi);
            }
        }
    }

    m_paintedRowsA.clear();
    m_paintedRowsB.clear();
    m_requestedRows.clear();

    m_model->setItems(QVector<DuplicatePairItem>(items));

    if (m_model->count() <= 0) {
        // The list is empty: invalidate the "restore scroll position" callback that may still be pending to prevent it from touching an empty list
        ++m_scrollRestoreToken;
        m_anchorRow = -1;
        emitLazyLoadForVisibleRows();
        return;
    }

    /*
     * After model reset, selectionModel and currentIndex have expired and must be replaced.
     * Otherwise the list has no "current row".
     *
     * [Key] Cannot fall to line 0 unconditionally: Although most of the callers (rebuildPairList) will
     * Follow syncPairListSelection and move current back to m_currentIndex, but as long as there is a path missing
     * (For example, rebuildPairList in "Complete Repeat Attribution Ending"), line 0 will be left as
     * Shift The starting point of area selection - the performance is "start area selection from a very early position".
     * Here, directly press the current pair before reconstruction to backfill, and there will be no deviation if the synchronization is missed.
     */
    bool restoredMulti = false;
    {
        const int keepRow = m_model->rowForPairIndex(keepPairIndex);
        if (!keepSelectedPairs.isEmpty()) {
            QItemSelection sel;
            for (int pi : std::as_const(keepSelectedPairs)) {
                const int r = m_model->rowForPairIndex(pi);
                if (r >= 0)
                    sel.select(m_model->index(r, 0), m_model->index(r, 0));
            }
            if (!sel.isEmpty()) {
                selectionModel()->select(sel, QItemSelectionModel::ClearAndSelect);
                if (keepRow >= 0)
                    selectionModel()->setCurrentIndex(m_model->index(keepRow, 0),
                                                      QItemSelectionModel::NoUpdate);
                m_anchorRow = keepRow;
                restoredMulti = true;
            }
        }
        if (!restoredMulti) {
            if (keepRow >= 0) {
                selectionModel()->setCurrentIndex(m_model->index(keepRow, 0),
                                                  QItemSelectionModel::ClearAndSelect);
            } else {
                selectionModel()->clearSelection();
                selectionModel()->clearCurrentIndex();
            }
            m_anchorRow = keepRow;
        }
    }

    /*
     * Restore scroll position.
     *
     * After reconstruction, the row and column layout remains unchanged (the row height is fixed), so the original pixel offset can be restored directly.
     * Note: [Deliberately not doing it] scrollTo (PositionAtCenter) here - that is the semantics required for "jump",
     * And rebuild just refreshes the status. It is only right to return the scroll position to the user unchanged.
     *
     * After model reset, QListView often has not yet completed the built-in layout (the scroll bar range has not yet been updated),
     * At this time, setValue will be replaced by clamp. So it is postponed to the next round of the event loop and reset again;
     * At the same time, write down the target to be restored this time to avoid being overwritten by other subsequent setValue.
     */
    const int targetScroll = keepScroll;
    const bool keepScrollValid = (keepPairIndex < 0 || m_model->rowForPairIndex(keepPairIndex) >= 0);

    const int token = ++m_scrollRestoreToken;
    auto restoreScroll = [this, targetScroll, keepScrollValid, token]() {
        // Has been taken over by a real "jump" (syncCurrentIndex ScrollAlways), give up this recovery
        if (token != m_scrollRestoreToken) return;
        if (!verticalScrollBar()) return;
        if (!keepScrollValid) { scrollToTop(); return; }
        verticalScrollBar()->setValue(targetScroll);
    };

    if (verticalScrollBar()) {
        // Try it once first (usually this time is enough); if range is not ready, try it again in the next event loop.
        restoreScroll();
        QTimer::singleShot(0, this, restoreScroll);
    }

    emitLazyLoadForVisibleRows();
}

void DuplicatePairListView::updatePairRow(int pairIndex, int state,
                                          int removedMask, int invalidMask,
                                          bool pixelComputed, double pixelRatio)
{
    const int row = m_model->rowForPairIndex(pairIndex);
    if (row < 0) return;

    m_model->setRowState(row, state, removedMask, invalidMask);
    m_model->setRowPixelDiff(row, pixelComputed, pixelRatio);
}

void DuplicatePairListView::updatePairRowMetrics(int pairIndex, int pHashDistance,
                                                 int dHashDistance, double orbMatchRatio)
{
    const int row = m_model->rowForPairIndex(pairIndex);
    if (row < 0) return;
    m_model->setRowMetrics(row, pHashDistance, dHashDistance, orbMatchRatio);
}


void DuplicatePairListView::setThumbnail(int pairIndex, bool isA, const QImage &img)
{
    const int row = m_model->rowForPairIndex(pairIndex);
    if (row < 0) return;
    m_model->setThumbnail(row, isA, img);
}

void DuplicatePairListView::clearPairs()
{
    m_paintedRowsA.clear();
    m_paintedRowsB.clear();
    m_requestedRows.clear();
    m_anchorRow = -1;

    m_model->clearItems();
    if (selectionModel()) {
        selectionModel()->clearSelection();
        selectionModel()->clearCurrentIndex();
    }
}

int DuplicatePairListView::pairIndexAt(int row) const
{
    return m_model->pairIndexAt(row);
}

int DuplicatePairListView::rowForPairIndex(int pairIndex) const
{
    return m_model->rowForPairIndex(pairIndex);
}

void DuplicatePairListView::syncCurrentIndex(int index, int pairCount, ScrollMode scrollMode)
{
    auto clearSelectionAndReset = [this]() {
        if (selectionModel()) {
            selectionModel()->clearSelection();
            selectionModel()->clearCurrentIndex();
        }
        // There is no current line, and the anchor point is also invalidated: next time Shift+ the left button will degenerate to only select the clicked line.
        m_anchorRow = -1;
    };


    if (index < 0) {
        // Out of bounds (forward): unchecked; scroll back to top only if explicitly asked to jump
        clearSelectionAndReset();
        if (scrollMode == ScrollAlways)
            scrollToTop();
        return;
    }

    if (index >= pairCount) {
        // Out of bounds (backward, all pair processed): unchecked; scroll to bottom only if explicitly asked to jump
        clearSelectionAndReset();
        if (scrollMode == ScrollAlways && m_model->count() > 0)
            scrollTo(m_model->index(m_model->count() - 1, 0), QAbstractItemView::PositionAtBottom);
        return;
    }

    const int row = m_model->rowForPairIndex(index);
    if (row < 0) {
        clearSelectionAndReset();
        return;
    }

    const QModelIndex idx = m_model->index(row, 0);
    {
        /*
         * 程序同步只移动"当前 pair",不能把用户已有的多选冲掉。
         *
         * 进入 filter 模式、后台图加载完成、磁盘操作结算后都会走
         * displayPairByIndex -> syncPairListSelectionNoLock -> 这里;
         * 以前无条件 ClearAndSelect,用户快速 Shift+S 后 Ctrl+A 全选,
         * 下一秒这次延迟同步到达就把选区塌成一行(表现为列表"又刷新一下")。
         * 多选期间用 NoUpdate 只改 currentIndex;单击 / Shift / Ctrl 点击的
         * 选区由 mousePressEvent 自己维护。
         */
        const QItemSelectionModel *sel = selectionModel();
        const bool keepMulti = sel && sel->selectedRows().size() > 1;
        selectionModel()->setCurrentIndex(idx, keepMulti ? QItemSelectionModel::NoUpdate
                                                         : QItemSelectionModel::ClearAndSelect);
    }

    /*
     * The current row is the anchor point for the range selection.
     * All programmatic jumps (automatic forward after remove A/B, previous/next, Jump, positioning after batch operation)
     * They will all go here, so the "current position in the user's eyes" and the "starting point of Shift selection" are always the same.
     */
    m_anchorRow = row;

    if (scrollMode == ScrollAlways) {
        /*
         * The main display area switch triggered by the user clicking on the list item will go here (ScrollNever will not come in),
         * In that scenario, the target row is already on the screen - no need to center it.
         * Only the target row has scrolled out of view (the Pending that jumps after shortcut key/button jump or batch operation may be far away)
         * to really scroll, and use EnsureVisible: first
         * - row is fully visible -> does nothing, scroll position remains unchanged;
         * - row invisible -> minimal scrolling to reveal it, rather than brutally centering it.
         * In this way, the problem of "the list is stuck and scrolls down for a long time, and then is pulled back to the center as soon as the operation is performed" is gone.
         */
        const QRect itemRect = visualRect(idx);
        const QRect area = viewport() ? viewport()->rect() : rect();
        if (!itemRect.isValid() || !area.contains(itemRect)) {
            // This is a real "jump": invalidating the "restore original scroll position" queued in setPairs,
            // Otherwise, it will drag back the view it just jumped to in the next round of the event loop.
            ++m_scrollRestoreToken;
            scrollTo(idx, QAbstractItemView::EnsureVisible);
        }
    }

    emitLazyLoadForVisibleRows();
}

QVector<int> DuplicatePairListView::selectedPairIndices() const
{
    QVector<int> out;
    if (selectionModel()) {
        const QModelIndexList rows = selectionModel()->selectedIndexes();
        for (const QModelIndex &idx : rows) {
            const int pi = m_model->pairIndexAt(idx.row());
            if (pi >= 0) out.push_back(pi);
        }
    }

    if (out.isEmpty()) {
        const int pi = currentPairIndex();
        if (pi >= 0) out.push_back(pi);
    }

    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

int DuplicatePairListView::currentPairIndex() const
{
    const QModelIndex idx = currentIndex();
    if (!idx.isValid()) return -1;
    return m_model->pairIndexAt(idx.row());
}

/* ============================ Interaction ============================ */

void DuplicatePairListView::mousePressEvent(QMouseEvent *event)
{
    if (event->button() != Qt::LeftButton) {
        /*
         * The right button (and the middle button) are never handed over to the base class.
         *
         * QAbstractItemView::mousePressEvent will change the "pressed row" for **any** key
         * Set to current and reselect it. Actual measurement (offscreen probe, ordinary QListView +
         * ExtendedSelection, current line=2):
         * Right click on row 6 years ago: current=2, select={2}
         * After right-clicking row 6: current=6, select={6}
         * So the "right-clicked row" is drawn as selected (the "fake selected" seen by the user), and is actually selected/currently
         * The displayed line loses its highlight; the anchor point of the Shift area selection also moves to this line.
         *
         * The menu is responsible for contextMenuEvent (it is an independent event and does not depend on this press),
         * So just eat it here without losing the menu.
         */
        event->accept();
        return;
    }

    if (event->button() == Qt::LeftButton) {
        const Qt::KeyboardModifiers mods = event->modifiers();
        m_pressWasPlain = !(mods & (Qt::ControlModifier | Qt::ShiftModifier));
        m_pressPos = event->pos();
        m_currentRowBeforePress = currentIndex().isValid() ? currentIndex().row() : -1;
        const QModelIndex idx = indexAt(event->pos());
        m_pressedPairIndex = idx.isValid() ? m_model->pairIndexAt(idx.row()) : -1;

        /*
         * Shift+ left click: Calculate the area range by yourself and do not hand it over to the base class.
         *
         * The base class selects the range by "currentIndex of selectionModel -> click on the row", and currentIndex
         * It will be modified by reconstruction, jump, clear and other paths. Any unsynchronization will cause the range to start from the outdated line.
         * Here, the anchor point maintained by this class is used instead, and the behavior has nothing to do with the internal state of Qt.
         *
         * Area selection only changes the selection set, and does not trigger a jump to the main display area like a normal click, so directly
         * Clear m_pressedPairIndex (mouseReleaseEvent depends on it to decide whether to use emit).
         */
        if ((mods & Qt::ShiftModifier) && idx.isValid()) {
            applyRangeSelection(idx.row());
            m_pressedPairIndex = -1;
            m_pressWasPlain = false;
            m_shiftPressSwallowed = true;   // This time the press was not given to the base class, nor was the movement event (see mouseMoveEvent)
            // If you swallow this press by yourself, the base class will not help grab the focus - you have to let it go if you press a/s/d later.
            // The shortcut key continues to bubble to ImageDeduplicateWindow, the focus must be on the list
            setFocus(Qt::MouseFocusReason);
            event->accept();
            return;
        }

        // Normal left click / Ctrl+ left click -> This line becomes the new area selection anchor point
        if (idx.isValid()) {
            m_anchorRow = idx.row();
        }
    }
    QListView::mousePressEvent(event);
}

void DuplicatePairListView::applyRangeSelection(int row)
{
    if (!selectionModel() || !m_model) return;
    if (row < 0 || row >= m_model->count()) return;
    /*
     * When the anchor point fails (the list has just been rebuilt/is cleared/the current pair is out of bounds) it degrades to "select only this row".
     * And treat this line as the new anchor point - subsequent Shift+ clicks will continue from this position.
     * The intention here is not to degenerate into "starting at line 0": that is exactly the phenomenon that needs to be repaired this round.
     */
    int anchor = m_anchorRow;
    const bool anchorValid = (anchor >= 0 && anchor < m_model->count());
    if (!anchorValid) {
        anchor = row;
        m_anchorRow = row;
    }

    const int lo = qMin(anchor, row);
    const int hi = qMax(anchor, row);
    const QItemSelection range(m_model->index(lo, 0), m_model->index(hi, 0));

    // ClearAndSelect: area selection requires a whole continuous interval, which is consistent with the Windows resource manager.
    {
        selectionModel()->select(range, QItemSelectionModel::ClearAndSelect);
    }

    /*
     * Deliberately [not] move currentIndex to the click row:
     * · currentIndex represents "which pair is being displayed in the main display area", it belongs to ImageDeduplicateWindow
     * m_currentIndex is uniformly synchronized by syncCurrentIndex;
     * · If you change it here, there will be two truths: "the current line of the list" and "the pair being displayed".
     * Next time the range of Shift and the starting point of previous/next will be messed up.
     * The anchor point remains unchanged, and multiple consecutive Shift+ clicks are based on the same anchor point (standard behavior).
     */
    emitLazyLoadForVisibleRows();
}

void DuplicatePairListView::mouseMoveEvent(QMouseEvent *event)
{
    /*
     * The Shift+click press was swallowed here (not handed to the base class), so
     * the base class still holds the stale "pressed row" from the last ordinary
     * click. If the pointer moves by even a pixel after pressing, the base class
     * would drag from that stale row to the current mouse position, selecting a
     * huge range when only two rows were intended.
     *
     * Therefore, all mouse moves while the Shift press is held are consumed here
     * instead of being forwarded. A Shift+click should never start a drag.
     */
    if (m_shiftPressSwallowed) {
        event->accept();
        return;
    }
    /*
     * In other cases, nothing extra is done - "Hold down the left button to cross multiple lines" is a built-in flexible option in QListView.
     * Only if the event continues to be handed over to the base class will it take effect.
     */
    QListView::mouseMoveEvent(event);
}

void DuplicatePairListView::mouseReleaseEvent(QMouseEvent *event)
{
    /*
     * Shift+ The left button was not handed over to the base class when you pressed it, so don’t hand it over to it when you let go——
     * The base class will finish with "press row" in its memory (maybe change the selection set conveniently).
     */
    const bool shiftPressWasSwallowed = m_shiftPressSwallowed;
    m_shiftPressSwallowed = false;   // Once the button is released, subsequent movements will be normal dragging/hovering.

    const int pressedPair = m_pressedPairIndex;
    const bool plain = m_pressWasPlain;
    const QPoint pressPos = m_pressPos;
    const int rowBefore = m_currentRowBeforePress;
    m_pressedPairIndex = -1;

    if (!shiftPressWasSwallowed)
        QListView::mouseReleaseEvent(event);

    if (event->button() != Qt::LeftButton) return;

    /*
     * Drag multiple selection: "Jump" cannot be sent when you let go.
     *
     * If sent, the window will be displayPairByIndex (press the line) -> syncCurrentIndex (ClearAndSelect),
     * The entire selection immediately collapsed into one line - what the user saw was "multiple selections were made while holding down, and only the item that was pressed was left when releasing".
     * Both criteria agree: the distance from the pressed point to the released point exceeds the drag threshold, or there is indeed more than one item in the selection set.
     */
    const bool dragged = (pressPos - event->pos()).manhattanLength()
                         > QApplication::startDragDistance();
    const bool multiSelected = selectionModel()
                               && selectionModel()->selectedIndexes().size() > 1;
    if (dragged || multiSelected) {
        /*
         * The selection is retained, but the "current row" returns to the row before pressing.
         * The agreement between this class and the window is: there is only one currentIndex, which represents pair being displayed in the main display area;
         * Dragging changes the selection set (used for right-click batching), and you should not move the "current position" to the end of the stroke.
         */
        if (selectionModel() && rowBefore >= 0 && rowBefore < m_model->count()) {
            m_suppressAnchorFromCurrent = true;   // This restore is not "the user changed the current row", the anchor point does not move
            selectionModel()->setCurrentIndex(m_model->index(rowBefore, 0),
                                              QItemSelectionModel::NoUpdate);
            m_suppressAnchorFromCurrent = false;
        }
        emitLazyLoadForVisibleRows();
        return;
    }

    if (!plain) {
        return;              // Ctrl/Shift Only multiple selections, no jumps
    }
    if (pressedPair < 0) {
        return;
    }

    const int row = m_model->rowForPairIndex(pressedPair);
    const DuplicatePairItem *item = m_model->itemAt(row);
    if (!item) {
        return;
    }

    /*
     * Clicking any row (including Invalid / Removed / Skipped) opens that pair for viewing.
     * Invalid rows no longer auto-jump to the offending pair: the jump entries are in the
     * row's context menu ("Jump to the pair that invalidated A/B").
     */
    Q_UNUSED(item);
    emit pairActivated(pressedPair);

    emitLazyLoadForVisibleRows();
}

void DuplicatePairListView::contextMenuEvent(QContextMenuEvent *event)
{
    // Right-clicking does not change the selected item, but only tells the window "to whom the menu will pop up"
    if (!event || !viewport()) return;

    int row = -1;
    const QModelIndex idx = indexAt(viewport()->mapFromGlobal(event->globalPos()));
    if (idx.isValid()) row = idx.row();
    else {
        const QModelIndex cur = currentIndex();
        if (cur.isValid()) row = cur.row();
    }

    const DuplicatePairItem *item = m_model->itemAt(row);
    const int ctxPair = item ? item->pairIndex : -1;
    if (ctxPair < 0) return;

    /*
     * Multi-selection rules: If the right-clicked row is in the selection set, the action will apply to the entire selection set (batch capability is retained);
     * Otherwise, it only affects this row - so that "right-click on a pair -> Remove A" will not accidentally damage the selected items elsewhere.
     */
    QVector<int> sel = selectedPairIndices();
    const QVector<int> targets = (sel.size() > 1 && sel.contains(ctxPair))
                                     ? sel
                                     : QVector<int>{ctxPair};

    /*
     * Here [no longer] restore the current/ selection set/anchor point to the way it was before the pop-up menu.
     *
     * The right click is a nested event loop. You are worried that the style or platform will be changed during the menu.
     * So close the snapshot + menu and then restore it. But the actions in the menu (Jump This File / Jump Pendings /
     * Remove A/B) would have pushed the current pair to the new pending or even rebuilt the list——
     * Restoration is equivalent to erasing the results of the action:
     * · The current line of the list and the anchor point return to the line before the pop-up menu;
     * · On the other side of the window, m_currentIndex has moved forward;
     * · The user then left-clicks Shift+ and selects all the way from the old position.
     * (Stable trigger condition: The selected area is followed by a invalid pair - in that case, after the jump
     * Without a second synchronization to pull the list back, the misalignment will remain until a certain reconstruction is performed. )
     *
     * The right-click itself has been swallowed in mousePressEvent, and the base class cannot get this press.
     * There will be no such thing as "right-click and change selection". This layer of restoration has no benefit and will only cover up the real action.
     */
    emit contextMenuRequested(ctxPair, targets, event->globalPos());
}


void DuplicatePairListView::resizeEvent(QResizeEvent *event)
{
    QListView::resizeEvent(event);
    emitLazyLoadForVisibleRows();
}

bool DuplicatePairListView::eventFilter(QObject *watched, QEvent *event)
{
    Q_UNUSED(watched);
    switch (event->type()) {
    case QEvent::DragEnter:
    case QEvent::DragMove:
    case QEvent::DragLeave:
    case QEvent::Drop:
        event->ignore();
        return true;
    case QEvent::Wheel:
    case QEvent::Resize:
    case QEvent::Show:
        emitLazyLoadForVisibleRows();
        break;
    default:
        break;
    }
    return QListView::eventFilter(watched, event);
}

void DuplicatePairListView::keyPressEvent(QKeyEvent *event)
{
    /*
     * Let the a/s/d/ space/q and ←/→ be processed by the parent window (ImageDeduplicateWindow).
     * Directly event->ignore() + return, Qt will continue to pass the unprocessed key events along the parent chain.
     * Only give way when there are no modifier keys, so as not to eat standard operations such as Ctrl+A.
     *
     * Exception: Shift+A/S/D is "filtering based on the current pair as the anchor point" (see ImageDeduplicateWindow::
     * startFilterFromCurrentPair), must also bubble - otherwise QListView will treat it as
     * During keyboard incremental search (keyboardSearch), the selected items jump randomly and the shortcut keys cannot reach the window.
     * Only "pure Shift" is released; Shift+Ctrl and the like are still left in the list.
     *
     * ←/→ Originally the internal navigation key of QListView (move the selected item left and right in IconMode),
     * Under ListMode they are meaningless but will still be consumed - so the parent window
     * The "previous/next" shortcut key is disabled as long as the list has focus. Everything is allowed here;
     * ↑/↓ still leaves the list to switch items by itself.
     */
    if (event->modifiers() == Qt::ShiftModifier
        && (event->key() == Qt::Key_A || event->key() == Qt::Key_S
            || event->key() == Qt::Key_D
            /*
             * Shift+←/→ is "previous/next directory comparison area", Shift+Backspace is
             * "Restore to Pending". All three must bubble to the window - once the list is consumed,
             * The keyPressEvent of the parent window will never be received.
             */
            || event->key() == Qt::Key_Left || event->key() == Qt::Key_Right
            || event->key() == Qt::Key_Backspace)) {
        event->ignore();
        return;
    }

    if (event->modifiers() == Qt::NoModifier) {
        switch (event->key()) {
        case Qt::Key_A:
        case Qt::Key_S:
        case Qt::Key_D:
        case Qt::Key_Q:
        case Qt::Key_Space:
        case Qt::Key_Left:
        case Qt::Key_Right:
            event->ignore();
            return;
        default:
            break;
        }
    }

    /*
     * ↑↓/Home/End/PageUp/PageDown Move the current item by the list itself. After the move, the current row is
     * New area selection anchor point - otherwise "use the keyboard to go down a few dozen lines and then Shift+ left click" will move from the keyboard
     * Start selecting the previous row.
     */
    const bool navKey = (event->modifiers() == Qt::NoModifier)
                        && (event->key() == Qt::Key_Up
                            || event->key() == Qt::Key_Down
                            || event->key() == Qt::Key_Home
                            || event->key() == Qt::Key_End
                            || event->key() == Qt::Key_PageUp
                            || event->key() == Qt::Key_PageDown);

    QListView::keyPressEvent(event);

    if (navKey) {
        const QModelIndex cur = currentIndex();
        m_anchorRow = cur.isValid() ? cur.row() : -1;
    }
}

void DuplicatePairListView::onScrollValueChanged(int value)
{
    Q_UNUSED(value);
    emitLazyLoadForVisibleRows();
}

/* ============================ Lazy loading ============================ */

void DuplicatePairListView::markRowPainted(int row, bool isA) const
{
    if (isA) m_paintedRowsA.insert(row);
    else     m_paintedRowsB.insert(row);
}

void DuplicatePairListView::flushLazyLoad()
{
    if (m_paintedRowsA.isEmpty() && m_paintedRowsB.isEmpty()) return;

    QVector<int> need;
    auto collect = [&](const QSet<int> &rows) {
        for (int row : rows) {
            const int pi = m_model->pairIndexAt(row);
            if (pi < 0) continue;
            if (m_requestedRows.contains(pi)) continue;
            m_requestedRows.insert(pi);
            need.push_back(pi);
        }
    };
    collect(m_paintedRowsA);
    collect(m_paintedRowsB);

    m_paintedRowsA.clear();
    m_paintedRowsB.clear();

    if (!need.isEmpty())
        emit lazyLoadRequested(need);
}

void DuplicatePairListView::emitLazyLoadForVisibleRows()
{
    /*
     * Only register rows that are "currently visible" and let them lazy load thumbnails.
     *
     * [Important] You cannot use for(row=0..count) + visualRect() to filter:
     * pair is a thousand-level scale, and visualRect() requires layout calculation every time.
     * Traversing it once in this way is O(N) and touching layout every time——
     * This function is hung on the scroll bar valueChanged / Wheel / Resize. It will be called when you scroll.
     * So the "list lag" came about (the more you scroll, the more stuck you get, because the entire list is scanned every time you scroll).
     *
     * QListView flows under TopToBottom, indexAt() is a binary search, indexAt (upper left corner of the viewport)
     * and indexAt (lower right corner of the viewport) can directly frame the visible line range - O (log N) to get the upper and lower bounds,
     * Only do visualRect on these dozens of lines, and the overhead can be ignored.
     */
    if (m_model->count() <= 0) return;

    const QRect area = viewport() ? viewport()->rect() : rect();
    if (area.isEmpty()) return;

    // Four corners of the viewport -> Line number (leave 1 line margin to avoid missing lines with half-exposed upper and lower edges)
    int firstRow = -1;
    int lastRow  = -1;
    if (viewport()) {
        const QModelIndex topIdx = indexAt(QPoint(area.left() + 1, area.top() + 1));
        const QModelIndex botIdx = indexAt(QPoint(area.left() + 1, area.bottom() - 1));
        if (topIdx.isValid()) firstRow = topIdx.row();
        if (botIdx.isValid()) lastRow  = botIdx.row();
    }

    if (firstRow < 0 || lastRow < 0) {
        // indexAt occasionally returns invalid when the viewport is extremely narrow/the layout is not ready, and degrades to "only take the first row".
        // It is better than scanning the entire table; the truly visible rows will be re-registered through markRowPainted in the subsequent paint.
        firstRow = qMax(0, firstRow < 0 ? 0 : firstRow);
        lastRow  = qMin(m_model->count() - 1, lastRow < 0 ? firstRow : lastRow);
    }

    firstRow = qMax(0, firstRow - 1);
    lastRow  = qMin(m_model->count() - 1, lastRow + 1);

    for (int row = firstRow; row <= lastRow; ++row) {
        const QRect itemRect = visualRect(m_model->index(row, 0));
        if (itemRect.isValid() && itemRect.intersects(area)) {
            m_paintedRowsA.insert(row);
            m_paintedRowsB.insert(row);
        }
    }

    /*
     * [Be careful not to use resume timer]
     * Every time m_lazyTimer->start() will reset the 60ms timing ——
     * When the mouse wheel scrolls continuously, valueChanged occurs every tens of milliseconds.
     * So the timer never waits to trigger, and the thumbnails only start loading after "the user completely stops 60ms".
     * This is the direct reason why "you can't see the preview when you scroll over it, you have to scroll again/pause to see it."
     *
     * Only started when the timer is idle: loading starts after 60ms from the first scroll event,
     * After each batch is completed, the next scrolling event will start a new cycle, and pictures can be output one after another during the scrolling process.
     */
    if (m_lazyTimer && !m_lazyTimer->isActive())
        m_lazyTimer->start();
}
