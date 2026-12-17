#ifndef FOLDERCOMPAREWIDGET_H
#define FOLDERCOMPAREWIDGET_H

#include <QAbstractListModel>
#include <QHash>
#include <QImage>
#include <QLabel>
#include <QStringList>
#include <QStyledItemDelegate>
#include <QVector>
#include <QWidget>

#include "foldercompare.h"

namespace Ui {
class FolderCompareWidget;
}

/*
 * A line in a human queue.
 *
 * According to the pair list design of ImageDeduplicateWindow: the left side of each row is A side 2x2 four preview pictures,
 * Next to B, there are four pictures of 2x2. On the right side is the directory name + number of pictures + conclusion.
 * The thumbnail is shrunk and put into the structure when setQueue() is used, and the disk is no longer read in paint of delegate.
 */
struct FolderQueueEntry {
    QString dirA;
    QString dirB;
    int     countA = 0;
    int     countB = 0;
    QString decision;        // ""=Undecided / "A" / "B" / "jump"
    QStringList previewA;    // Directory A preview image path (first/middle 2/end, up to 4)
    QStringList previewB;
    bool    current = false; // The current view is this line
    QVector<QImage> thumbsA; // Scaled to size required by delegate (max 4)
    QVector<QImage> thumbsB;
};

/* Queue model (pure data, without any file operations) */
class FolderQueueModel : public QAbstractListModel
{
    Q_OBJECT
public:
    explicit FolderQueueModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;

    void setItems(const QVector<FolderQueueEntry> &items);
    void setCurrentRow(int row);
    const FolderQueueEntry *itemAt(int row) const;

private:
    QVector<FolderQueueEntry> m_items;
    int m_currentRow = -1;
};

/* Queue delegation: thumbnails on both sides + two lines of text + conclusion logo, with background color when selected/hovered */
class FolderQueueDelegate : public QStyledItemDelegate
{
    Q_OBJECT
public:
    explicit FolderQueueDelegate(QObject *parent = nullptr);

    void paint(QPainter *painter, const QStyleOptionViewItem &option,
               const QModelIndex &index) const override;
    QSize sizeHint(const QStyleOptionViewItem &option,
                   const QModelIndex &index) const override;
};

/*
 * Directory-level comparison window ("manual review" link of half-selected internal collection judgment).
 *
 * Layout two sections: Left (the path/indicator/button of the current directory pair) | Right (the entire manual queue, each line with A/B and 2x2 previews).
 * The requirements clearly require "a maximum of 4 thumbnails on each side, and the first/middle/last ones are selected according to the recursive path", so the preview image is drawn on
 * In the queue row, **no longer open the preview panel on the right side** - one piece of data is drawn in two places, which takes up space and is prone to inconsistency.
 */
class FolderCompareWidget : public QWidget
{
    Q_OBJECT

public:
    using QueueEntry = FolderQueueEntry;

    explicit FolderCompareWidget(QWidget *parent = nullptr);
    ~FolderCompareWidget() override;

    /* Set the current directory pair to be compared (including statistics and thumbnail paths) */
    void setView(const foldercompare::CompareView &view);

    /* Queue progress (displayed on the title); total<=0 means single */
    void setQueueInfo(int index, int total);

    /* The entire artificial queue + the current item number */
    void setQueue(const QVector<QueueEntry> &items, int current);

    /* The current view (where the caller knows "who is this pair") */
    const foldercompare::CompareView &view() const { return m_view; }

signals:
    void keepA();
    void keepB();
    void skip();
    void previous();
    /* The user clicked another pair in the list (the parameter is the queue index) */
    void selectIndex(int index);
    /*
     * The user directly uses X in the title bar to close the window. The caller must end with "remaining directories for all jump",
     * Otherwise, the queue will always stay in place and the image pair will never be created (the interface will look stuck).
     */
    void closedByUser();

protected:
    void closeEvent(QCloseEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private slots:
    void on_btn_keep_a_clicked();
    void on_btn_keep_b_clicked();
    void on_btn_jump_clicked();
    void on_btn_previous_clicked();
    void on_list_row_clicked(const QModelIndex &index);

private:
    /* Two-column layout + window initial size (preview image in queue row, no longer open separate panel) */
    void setupLayout();
    void updateLabels();
    /*
     * Highlight the button on the "Auto-Suggestions" side.
     * setStyleSheet is the whole table replacement, and cannot be written when there is no suggestion. setStyleSheet(QString()) ——
     * That will erase the colors of the two buttons in .ui (the manual item has no suggestions in the first place, which means it is a sure win).
     */
    void applyHintHighlight();
    /* Directory: enter the directory itself; file: locate in the resource manager */
    void openFolderOf(const QString &path);
    /*
     * Path labels are "middle omitted" according to the available width.
     * There are no spaces in the complete path. wordWrap of QLabel will not wrap at all, and setText will be cut off directly.
     * The second half, looks like the path itself is incomplete. The complete value is still in tooltip.
     */
    void updatePathLabels();
    /* Queue line thumbnails: read according to the target size, and cache what has been read according to the path (no repeated decoding when switching queues) */
    QImage loadQueueThumb(const QString &path);

    Ui::FolderCompareWidget *ui;
    foldercompare::CompareView m_view;

    FolderQueueModel *m_queueModel = nullptr;
    /* Queue thumbnail cache: key = image path */
    QHash<QString, QImage> m_thumbCache;
    /* true = Programmatic synchronization of selected rows, do not post back selectIndex */
    bool m_syncingQueue = false;
    /* Full (native delimited) text of both paths for re-omitting by width */
    QString m_pathA;
    QString m_pathB;

    /* The button baseline style in .ui must be able to be restored after being overwritten by setStyleSheet */
    QString m_baseStyleKeepA;
    QString m_baseStyleKeepB;
};

#endif // FOLDERCOMPAREWIDGET_H
