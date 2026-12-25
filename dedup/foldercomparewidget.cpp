#include "foldercomparewidget.h"
#include "ui_foldercomparewidget.h"

#include "dedupenv.h"
#include "fonts.h"          // appFontFamily()
#include "imageio.h"

#include <QCloseEvent>
#include <QCursor>
#include <QDesktopServices>
#include <QDir>
#include <QEvent>
#include <QFileInfo>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QImageReader>
#include <QListView>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QStyle>
#include <QStyleOptionViewItem>
#include <QUrl>
#include <QVBoxLayout>
#include <QtMath>

namespace {

constexpr int kThumbW = 168;
constexpr int kThumbH = 126;
/* Queue row: Each side is a 2x2 preview block, single thumbnail 52px (square, scaled and centered) */
constexpr int kQueueThumb    = 52;
constexpr int kQueueMargin   = 6;    // inline margin
constexpr int kQueueBlockGap = 10;   // Between A block and B block

/* A better -> green; draw -> white; B better -> red */
const QColor kColorBetter(0, 200, 100);
const QColor kColorWorse(255, 90, 90);
const QColor kColorNeutral(255, 255, 255);

QLabel *makeThumb()
{
    auto *l = new QLabel;
    l->setFixedSize(kThumbW, kThumbH);
    l->setAlignment(Qt::AlignCenter);
    l->setScaledContents(false);
    l->setStyleSheet(QStringLiteral("QLabel{background-color:#141414;color:#666;}"));
    return l;
}

/*
 * Only decodes to thumbnail size.
 * Two pitfalls:
 * 1) QImageReader::setScaledSize is only supported by some decoders (JPEG is supported, PNG and the like may be
 * Ignore), then read() will return the entire original image. Directly inserting the original image into the fixed size QLabel will be
 * "Centered crop" looks like a piece of the thumbnail has been cropped. So after reading it out, scale it down again unconditionally.
 * 2) High DPI The picture taken according to the logical pixels on the screen will be blurry: press devicePixelRatio to enlarge the decoding and then set it back.
 * The whole process Qt::KeepAspectRatio, no stretching.
 */
QPixmap loadThumb(const QString &path, const QSize &box, qreal dpr)
{
    const qreal ratio = (dpr > 1.0) ? dpr : 1.0;
    const QSize px(qCeil(box.width() * ratio), qCeil(box.height() * ratio));

    QImageReader reader(path);
    imageio::configureReader(reader, path);
    reader.setAutoTransform(true);
    const QSize src = reader.size();
    if (src.isValid() && !src.isEmpty()
        && (src.width() > px.width() || src.height() > px.height())) {
        reader.setScaledSize(src.scaled(px, Qt::KeepAspectRatio));
    }

    QImage img = reader.read();
    if (img.isNull())
        return QPixmap();
    if (img.width() > px.width() || img.height() > px.height())
        img = img.scaled(px, Qt::KeepAspectRatio, Qt::SmoothTransformation);

    QPixmap pm = QPixmap::fromImage(img);
    if (ratio > 1.0)
        pm.setDevicePixelRatio(ratio);
    return pm;
}

QColor betterColor(double a, double b, double eps = 1e-9)
{
    if (a > b + eps) return kColorBetter;
    if (b > a + eps) return kColorWorse;
    return kColorNeutral;
}

/* The background color of the indicator label is given by the window style sheet. Only the color is changed here - no other statements can be included when setting it one by one. */
void setLabelColor(QLabel *l, const QColor &c)
{
    l->setStyleSheet(QStringLiteral("QLabel{color:%1;}").arg(c.name()));
}

} // namespace

FolderCompareWidget::FolderCompareWidget(QWidget *parent)
    : QWidget(parent)
    , ui(new Ui::FolderCompareWidget)
{
    ui->setupUi(this);
    setWindowTitle(QStringLiteral("Folder Compare"));

    // First, leave a baseline for the button style of .ui. Later highlighting/unhighlighting will be based on it.
    m_baseStyleKeepA = ui->btn_keep_a->styleSheet();
    m_baseStyleKeepB = ui->btn_keep_b->styleSheet();


    ui->lb_folder_a_path->installEventFilter(this);
    ui->lb_folder_b_path->installEventFilter(this);
    ui->lb_folder_a_path->setCursor(Qt::PointingHandCursor);
    ui->lb_folder_b_path->setCursor(Qt::PointingHandCursor);
    /*
     * The path tag itself does not make width recommendations: the width is given by the layout, and the text is omitted in the middle according to the available width.
     * Use Ignored horizontal amount, and the omitted text length will not in turn widen the layout (otherwise it will jitter back and forth).
     */
    for (QLabel *l : {ui->lb_folder_a_path, ui->lb_folder_b_path})
        l->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);

    /*
     * Intermediate list = entire human queue.
     * Each line is made according to the pair list of ImageDeduplicateWindow: A/B each has a thumbnail + directory name +
     * Number of sheets + conclusion logo. Click on a line to jump to that pair (if you have already answered, the original conclusion will be revoked and the question will be asked again),
     * Select to switch, no need to double-click.
     */
    setupLayout();

    m_queueModel = new FolderQueueModel(this);
    ui->listView->setModel(m_queueModel);
    ui->listView->setItemDelegate(new FolderQueueDelegate(this));
    ui->listView->setEditTriggers(QAbstractItemView::NoEditTriggers);
    ui->listView->setSelectionMode(QAbstractItemView::SingleSelection);
    ui->listView->setUniformItemSizes(true);
    ui->listView->setMinimumWidth(320);
    ui->listView->setMouseTracking(true);
    // Line width is limited: the horizontal scroll bar is more obstructive than the ellipsis, just use an ellipsis at the end of the text
    ui->listView->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    ui->listView->setTextElideMode(Qt::ElideRight);
    connect(ui->listView, &QListView::clicked,
            this, &FolderCompareWidget::on_list_row_clicked);
}

FolderCompareWidget::~FolderCompareWidget()
{
    delete ui;
}

void FolderCompareWidget::setupLayout()
{
    /*
     * There are only two columns: left (path/indicator/button of the current directory pair) | right (manual queue).
     * Each row of the queue has its own preview of A/B and 2x2 - this is what you need,
     * No more opening an additional preview panel on the right (drawing the same directory twice takes up space and is easy to misalign).
     */
    ui->splitter->setStretchFactor(0, 3);
    ui->splitter->setStretchFactor(1, 7);

    // Queue row: 2x2 on each side 52px thumbnail + text -> at least 620 wide to not crowd
    ui->listView->setMinimumWidth(620);

    const QSize need = ui->layoutWidget ? ui->layoutWidget->sizeHint() : QSize(360, 520);
    resize(qMax(width(), need.width() + 660), qMax(height(), qMax(560, need.height() + 80)));
}

void FolderCompareWidget::setQueueInfo(int index, int total)
{
    if (total > 1)
        setWindowTitle(QStringLiteral("Folder Compare (%1/%2)").arg(index + 1).arg(total));
    else
        setWindowTitle(QStringLiteral("Folder Compare"));
}

void FolderCompareWidget::setQueue(const QVector<QueueEntry> &items, int current)
{
    if (!m_queueModel)
        return;

    /*
     * The thumbnails are reduced here at once: the queue generally has only single digits to a dozen directory pairs,
     * Reading with QImageReader::setScaledSize is one order of magnitude faster than "whole image decoding and then scaling".
     * And only the first preview image on each side is read (the user only needs to recognize which directory it is).
     */
    QVector<QueueEntry> prepared = items;
    for (int i = 0; i < prepared.size(); ++i) {
        prepared[i].thumbsA.clear();
        prepared[i].thumbsB.clear();
        for (const QString &p : std::as_const(prepared[i].previewA)) {
            const QImage img = loadQueueThumb(p);
            if (!img.isNull())
                prepared[i].thumbsA << img;
        }
        for (const QString &p : std::as_const(prepared[i].previewB)) {
            const QImage img = loadQueueThumb(p);
            if (!img.isNull())
                prepared[i].thumbsB << img;
        }
        prepared[i].current = (i == current);
    }

    m_syncingQueue = true;
    m_queueModel->setItems(prepared);
    m_queueModel->setCurrentRow(current);

    if (m_queueModel->rowCount() > 0) {
        const int row = qBound(0, current, m_queueModel->rowCount() - 1);
        ui->listView->setCurrentIndex(m_queueModel->index(row, 0));
        ui->listView->scrollTo(m_queueModel->index(row, 0), QAbstractItemView::EnsureVisible);
    }
    m_syncingQueue = false;
}

QImage FolderCompareWidget::loadQueueThumb(const QString &path)
{
    if (path.isEmpty())
        return QImage();

    const auto it = m_thumbCache.constFind(path);
    if (it != m_thumbCache.constEnd())
        return it.value();

    QImageReader reader(path);
    imageio::configureReader(reader, path);
    reader.setAutoTransform(true);
    const QSize orig = reader.size();
    if (orig.isValid()) {
        QSize target = orig;
        target.scale(QSize(128, 128), Qt::KeepAspectRatio);
        if (target.width() > 0 && target.height() > 0)
            reader.setScaledSize(target);
    }
    const QImage img = reader.read();
    if (img.isNull())
        return QImage();

    m_thumbCache.insert(path, img);
    return img;
}

void FolderCompareWidget::on_list_row_clicked(const QModelIndex &index)
{
    if (m_syncingQueue || !index.isValid())
        return;
    emit selectIndex(index.row());
}

void FolderCompareWidget::on_btn_previous_clicked()
{
    // Go back to the previous pair; undo/redo is handled by the caller (see presentNextFolderCompare)
    emit previous();
}

void FolderCompareWidget::setView(const foldercompare::CompareView &view)
{
    m_view = view;

    ui->lb_folder_a_path->setToolTip(QStringLiteral("Click to open in explorer:%1").arg(view.dirA));
    ui->lb_folder_b_path->setToolTip(QStringLiteral("Click to open in explorer:%1").arg(view.dirB));
    // The text is not written directly: it is uniformly handed over to updatePathLabels() and the middle is omitted according to the available width.
    m_pathA = QDir::toNativeSeparators(view.dirA);
    m_pathB = QDir::toNativeSeparators(view.dirB);
    updatePathLabels();

    updateLabels();
    applyHintHighlight();

}

void FolderCompareWidget::updateLabels()
{
    const auto &v = m_view;
    const QString kNa = QStringLiteral("N/A");

    // ---- Number of recursive pictures: more green, flat white, less red ----
    setLabelColor(ui->lb_filecount, betterColor(v.countA, v.countB));
    ui->lb_filecount->setText(QStringLiteral("Number of pictures A %1 / B %2").arg(v.countA).arg(v.countB));
    ui->lb_filecount->setToolTip(QStringLiteral("The total number of recursive pictures, including dissimilar pictures. A more=green, flat=white, B more=red."));

    // ----Average quality (only statistically matched pictures; when there are no matches, N/A is displayed) ----
    if (v.hasMatch) {
        setLabelColor(ui->lb_avg_quality, betterColor(v.qualityA, v.qualityB));
        ui->lb_avg_quality->setText(
            QStringLiteral("Average quality A %1 / B %2")
                .arg(foldercompare::formatDouble(v.qualityA, 4),
                     foldercompare::formatDouble(v.qualityB, 4)));
    } else {
        setLabelColor(ui->lb_avg_quality, kColorNeutral);
        ui->lb_avg_quality->setText(QStringLiteral("Average quality A %1 / B %2").arg(kNa, kNa));
    }
    ui->lb_avg_quality->setToolTip(
        QStringLiteral("Only the pictures that are similar to each other are counted; the compression quality is an estimate, not the final visual conclusion."));

    // ----Average resolution: Display WxH, comparison by total number of pixels (width*height) ----
    if (v.hasMatch) {
        setLabelColor(ui->lb_avg_resolution, betterColor(v.pixelsA, v.pixelsB));
        ui->lb_avg_resolution->setText(
            QStringLiteral("Average resolution A %1x%2 / B %3x%4")
                .arg(qRound(v.widthA)).arg(qRound(v.heightA))
                .arg(qRound(v.widthB)).arg(qRound(v.heightB)));
    } else {
        setLabelColor(ui->lb_avg_resolution, kColorNeutral);
        ui->lb_avg_resolution->setText(QStringLiteral("Average resolution A %1 / B %1").arg(kNa));
    }
    ui->lb_avg_resolution->setToolTip(
        QStringLiteral("Compare by average total number of pixels (width*height), not by string."));

    // ---- Average file size (MB, 6 decimal places) ----
    if (v.hasMatch) {
        setLabelColor(ui->lb_avg_filesize, betterColor(v.sizeA, v.sizeB));
        ui->lb_avg_filesize->setText(
            QStringLiteral("Average size A %1 MB / B %2 MB")
                .arg(foldercompare::formatDouble(v.sizeA, 6),
                     foldercompare::formatDouble(v.sizeB, 6)));
    } else {
        setLabelColor(ui->lb_avg_filesize, kColorNeutral);
        ui->lb_avg_filesize->setText(QStringLiteral("Average size A %1 / B %2").arg(kNa, kNa));
    }
    ui->lb_avg_filesize->setToolTip(QStringLiteral("Only count similarly matched pictures, unit MB."));

    /*
     * ---- Number of similarities/duplications ----
     * Semantics = "Number of images hit by similarity" on each side (not logarithmic, not "Number of files that can be overwritten").
     * This is a pure count: more hits only means more overlap, but it does not mean that this side should be kept more——
     * So use neutral colors and don't follow the "A Better = Green" rule (cue word §5.2).
     */
    setLabelColor(ui->lb_duplicate_count, kColorNeutral);
    ui->lb_duplicate_count->setText(
        QStringLiteral("Similar hits A %1 / B %2").arg(v.duplicateA).arg(v.duplicateB));
    QString dupTip = QStringLiteral("The number of pictures with similar hits on both sides (one-to-one matching), the count does not represent the superiority or inferiority.");
    if (!v.note.isEmpty())
        dupTip += QStringLiteral("\n Judgment basis: %1").arg(v.note);
    ui->lb_duplicate_count->setToolTip(dupTip);

    // ---- Judgment basis (why you are called to this artificial qualification) ----
    QString note = v.note;
    if (!v.keepHint.isEmpty()) {
        note = QStringLiteral("It is recommended to keep %1 · %2").arg(v.keepHint, v.note);
    }
    if (ui->lb_note)
        ui->lb_note->setText(note);
}

void FolderCompareWidget::applyHintHighlight()
{
    const bool hintA = (m_view.keepHint == QLatin1String("A"));
    const bool hintB = (m_view.keepHint == QLatin1String("B"));

    // Add a rule (instead of replacing the entire table): keep the background color/hover of .ui and only add a prompt border
    const QString rule = QStringLiteral("\nQPushButton{border:2px solid %1;}").arg(kColorBetter.name());
    ui->btn_keep_a->setStyleSheet(hintA ? m_baseStyleKeepA + rule : m_baseStyleKeepA);
    ui->btn_keep_b->setStyleSheet(hintB ? m_baseStyleKeepB + rule : m_baseStyleKeepB);
}

void FolderCompareWidget::on_btn_keep_a_clicked()
{
    emit keepA();
}

void FolderCompareWidget::on_btn_keep_b_clicked()
{
    emit keepB();
}

void FolderCompareWidget::on_btn_jump_clicked()
{
    emit skip();
}

void FolderCompareWidget::closeEvent(QCloseEvent *event)
{
    // Leave it to the caller to finish (the remaining directory pairs are processed as jump), otherwise the main window will wait for a decision that will never come again.
    emit closedByUser();
    QWidget::closeEvent(event);
}

void FolderCompareWidget::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    updatePathLabels();
}

void FolderCompareWidget::updatePathLabels()
{
    auto elide = [](QLabel *l, const QString &full) {
        if (!l)
            return;
        // The label has not been laid out yet and the width is not trustworthy. Give a lower limit and wait for the resize event to add it.
        const int avail = qMax(80, l->width() - 8);
        const QString shown = full.isEmpty()
                                  ? QString()
                                  : l->fontMetrics().elidedText(full, Qt::ElideMiddle, avail);
        if (l->text() != shown)
            l->setText(shown);   // Only write when changes are really needed to avoid the endless loop of resize -> setText -> re-layout
    };
    elide(ui->lb_folder_a_path, m_pathA);
    elide(ui->lb_folder_b_path, m_pathB);
}

void FolderCompareWidget::openFolderOf(const QString &path)
{
    if (path.isEmpty())
        return;

    const QFileInfo fi(path);
    if (fi.isDir()) {
        /*
         * These two labels are "directories", and the user clicks them just to see them.
         * utils::revealFileInExplorer() for directories is "open the parent directory and select it", which does not meet the expectations here.
         * Therefore, the directory goes from ShellExecute to open (equivalent to double-clicking in the resource manager), and returns to positioning after failure.
         */
        if (QDesktopServices::openUrl(QUrl::fromLocalFile(fi.absoluteFilePath())))
            return;
    }
    dedupenv::revealFileInExplorer(fi.absoluteFilePath());
}

bool FolderCompareWidget::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == ui->lb_folder_a_path || watched == ui->lb_folder_b_path) {
        /*
         * The label width is determined by the layout, and is determined after setView, so it cannot only be in setView
         * Count as an omission (the width is still the initial value at that time). Here it is recalculated following the label's own resize.
         * updatePathLabels has internal protection of "no writing if the content does not change" and will not trigger each other with the layout.
         */
        if (event->type() == QEvent::Resize) {
            updatePathLabels();
        } else if (event->type() == QEvent::MouseButtonRelease) {
            const QString path = (watched == ui->lb_folder_a_path) ? m_view.dirA : m_view.dirB;
            if (!path.isEmpty()) {
                openFolderOf(path);
                return true;
            }
        }
    }
    return QWidget::eventFilter(watched, event);
}


/* ==========================================================================
 * Manual queue: model + delegate
 *
 * Why not use QStandardItemModel to stuff the string (that’s what the previous version did):
 * In directory comparison, "Which two directories are these?" is the only information that needs to be recognized at a glance. The path must be read through the plain text line.
 * Only then did I realize that when the column width becomes narrower, only ellipses remain. Here is what DuplicatePairListView does,
 * Shrink the first image on both sides to 52px and draw it directly on the line, then add two lines of text, and you can locate it at a glance.
 * ========================================================================== */

FolderQueueModel::FolderQueueModel(QObject *parent)
    : QAbstractListModel(parent)
{
}

int FolderQueueModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : int(m_items.size());
}

QVariant FolderQueueModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_items.size())
        return QVariant();

    const FolderQueueEntry &e = m_items[index.row()];
    switch (role) {
    case Qt::DisplayRole:
        return QStringLiteral("%1(%2) vs %3(%4)")
            .arg(QFileInfo(e.dirA).fileName()).arg(e.countA)
            .arg(QFileInfo(e.dirB).fileName()).arg(e.countB);
    case Qt::ToolTipRole:
        return QStringLiteral("%1\n%2").arg(e.dirA, e.dirB);
    default:
        return QVariant();
    }
}

void FolderQueueModel::setItems(const QVector<FolderQueueEntry> &items)
{
    beginResetModel();
    m_items = items;
    endResetModel();
}

void FolderQueueModel::setCurrentRow(int row)
{
    m_currentRow = row;
}

const FolderQueueEntry *FolderQueueModel::itemAt(int row) const
{
    if (row < 0 || row >= m_items.size())
        return nullptr;
    return &m_items[row];
}

FolderQueueDelegate::FolderQueueDelegate(QObject *parent)
    : QStyledItemDelegate(parent)
{
}

QSize FolderQueueDelegate::sizeHint(const QStyleOptionViewItem &option,
                                    const QModelIndex &index) const
{
    Q_UNUSED(option);
    Q_UNUSED(index);
    // One 2x2 preview block on each side (2*52 + 1px seam) + upper and lower margin
    return QSize(640, kQueueThumb * 2 + 1 + 2 * kQueueMargin);
}

void FolderQueueDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option,
                                const QModelIndex &index) const
{
    const auto *model = qobject_cast<const FolderQueueModel *>(index.model());
    if (!model) {
        QStyledItemDelegate::paint(painter, option, index);
        return;
    }
    const FolderQueueEntry *e = model->itemAt(index.row());
    if (!e)
        return;

    painter->save();
    // Keep the same look and feel as pair list of ImageDeduplicateWindow:
    // Selected = dark green background, hover = purple gray background, normal = near-black; text 12px.
    const QRect r = option.rect;
    const bool selected = (option.state & QStyle::State_Selected) != 0;
    if (selected)
        painter->fillRect(r, QColor(30, 125, 93));
    else if (option.state & QStyle::State_MouseOver)
        painter->fillRect(r, QColor(38, 31, 56));
    else
        painter->fillRect(r, QColor(24, 24, 40));

    const int m = kQueueMargin;
    const int gap = 1;                       // 2x2 Internal seam
    const int blockW = kQueueThumb * 2 + gap;

    // ---- A side 2x2 ----
    const QRect blockA(r.left() + m, r.top() + m, blockW, blockW);
    // ---- B side 2x2 ----
    const QRect blockB(blockA.right() + 1 + kQueueBlockGap, r.top() + m, blockW, blockW);

    auto drawBlock = [&](const QRect &block, const QVector<QImage> &imgs) {
        for (int i = 0; i < 4; ++i) {
            const QRect cell(block.left() + (i % 2) * (kQueueThumb + gap),
                             block.top() + (i / 2) * (kQueueThumb + gap),
                             kQueueThumb, kQueueThumb);
            painter->fillRect(cell, QColor(12, 12, 24));
            if (i >= imgs.size() || imgs[i].isNull()) {
                // There are less than 4 pictures: leave blank space and do not quote the same picture repeatedly to cause misleading
                painter->setPen(QColor(70, 70, 90));
                painter->drawText(cell, Qt::AlignCenter, QStringLiteral("-"));
                continue;
            }
            const QImage &img = imgs[i];
            const QSize scaled = img.size().scaled(cell.size(), Qt::KeepAspectRatio);
            const QRect dst(cell.left() + (cell.width() - scaled.width()) / 2,
                            cell.top() + (cell.height() - scaled.height()) / 2,
                            scaled.width(), scaled.height());
            painter->drawImage(dst, img);
        }
    };
    drawBlock(blockA, e->thumbsA);
    drawBlock(blockB, e->thumbsB);

    // The corner mark of A / B is: 2x2. Press a small letter in the upper left corner to avoid confusion between the two pictures which side is A.
    auto drawTag = [&](const QRect &block, const QString &text, const QColor &color) {
        const QRect tag(block.left() + 2, block.top() + 2, 14, 14);
        painter->fillRect(tag, QColor(0, 0, 0, 190));
        QFont f(appFontFamily());
        f.setPixelSize(10);
        f.setBold(true);
        painter->setFont(f);
        painter->setPen(color);
        painter->drawText(tag, Qt::AlignCenter, text);
    };
    drawTag(blockA, QStringLiteral("A"), QColor(95, 215, 164));
    drawTag(blockB, QStringLiteral("B"), QColor(255, 138, 138));

    // ---- Text on the right ----
    const int textLeft = blockB.right() + 1 + kQueueBlockGap + 4;
    const int textWidth = qMax(120, r.right() - textLeft - m);

    QFont font(appFontFamily());
    font.setPixelSize(12);
    painter->setFont(font);
    const QFontMetrics fm(font);
    const int lineH = fm.height() + 2;
    int y = r.top() + m;

    // Line 1: serial number + two directory names + number of sheets
    painter->setPen(QColor(230, 230, 230));
    const QString line1 = QStringLiteral("%1. %2 (%3)  vs  %4 (%5)")
                              .arg(index.row() + 1)
                              .arg(QFileInfo(e->dirA).fileName()).arg(e->countA)
                              .arg(QFileInfo(e->dirB).fileName()).arg(e->countB);
    painter->drawText(textLeft, y + fm.ascent(),
                      fm.elidedText(line1, Qt::ElideMiddle, textWidth));
    y += lineH;

    // Line 2: Conclusion
    QString line2;
    QColor color2(160, 160, 175);
    if (e->decision == QLatin1String("jump")) {
        line2 = QStringLiteral("Skipped: No comparison between these two directories");
        color2 = QColor(232, 182, 92);
    } else if (!e->decision.isEmpty()) {
        line2 = QStringLiteral("Selected: Reserved %1").arg(e->decision);
        color2 = QColor(95, 215, 164);
    } else if (e->current) {
        line2 = QStringLiteral("Processing");
        color2 = QColor(120, 190, 255);
    } else {
        line2 = QStringLiteral("Pending");
    }
    painter->setPen(color2);
    painter->drawText(textLeft, y + fm.ascent(),
                      fm.elidedText(line2, Qt::ElideMiddle, textWidth));
    y += lineH;

    // Lines 3 and 4: Two complete paths (omitted in the middle) - pair is also listed this way
    painter->setPen(QColor(170, 210, 255));
    painter->drawText(textLeft, y + fm.ascent(),
                      fm.elidedText(QDir::toNativeSeparators(e->dirA), Qt::ElideMiddle, textWidth));
    y += lineH;
    painter->drawText(textLeft, y + fm.ascent(),
                      fm.elidedText(QDir::toNativeSeparators(e->dirB), Qt::ElideMiddle, textWidth));

    // Vertical bar on the left side of the current line
    if (e->current)
        painter->fillRect(QRect(r.left(), r.top(), 3, r.height()), QColor(120, 190, 255));

    painter->restore();
}
