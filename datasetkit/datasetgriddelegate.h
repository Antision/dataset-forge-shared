#ifndef DATASETGRIDDELEGATE_H
#define DATASETGRIDDELEGATE_H

/**
 * @file datasetgriddelegate.h
 * @brief The grid card: thumbnail, two-line file name, red caption frame (DS-03/DS-09).
 *
 * A card is "thumbnail + file name", and the red frame of a missing/empty caption
 * wraps exactly that block with a 1px gap (left/top/right) and 1px below the name.
 * The two-line name keeps head and tail and elides in the middle; the extension
 * is never elided (but it counts towards the width, as DS-09 requires).
 *
 * Two other row kinds are painted here too:
 *  - a **folder divider**: a 1px line across the row with its middle cut out and
 *    the relative folder path sitting in the gap;
 *  - a **folder card** (non-recursive mode): a folder glyph where the thumbnail
 *    would be, so subfolders are browsable items.
 */

#include <QStyledItemDelegate>
#include <QString>

class QFontMetrics;

namespace datasetkit {

class DatasetGridModel;
class DatasetThumbnailCache;

struct DatasetNameLines {
    QString first;
    QString second;      ///< empty when the name fits on one line
    bool elided = false;
};

/// Pure layout rule, unit tested without a view. `width` is the text width.
DatasetNameLines layoutDatasetName(const QString& fileName, const QFontMetrics& metrics,
                                   int width);

class DatasetGridDelegate : public QStyledItemDelegate
{
    Q_OBJECT
public:
    explicit DatasetGridDelegate(DatasetGridModel* model, QObject* parent = nullptr);

    void setThumbnailCache(DatasetThumbnailCache* cache) { m_cache = cache; }
    DatasetThumbnailCache* thumbnailCache() const { return m_cache; }

    /// Images waiting to be moved by a clipboard cut are painted faded.
    void setCutImages(const QSet<QString>& paths) { m_cutImages = paths; }
    const QSet<QString>& cutImages() const { return m_cutImages; }

    void paint(QPainter* painter, const QStyleOptionViewItem& option,
               const QModelIndex& index) const override;
    QSize sizeHint(const QStyleOptionViewItem& option,
                   const QModelIndex& index) const override;

    /// The card rectangle inside a view item (used by tests and hit tests).
    QRect cardRect(const QStyleOptionViewItem& option) const;

    int padding() const { return m_padding; }
    int nameLineCount() const { return 2; }
    /// Height of a folder divider row.
    static int headerHeight() { return 30; }

private:
    int thumbnailSize() const;
    void paintFolderHeader(QPainter* painter, const QStyleOptionViewItem& option,
                           const QModelIndex& index) const;
    void paintFolderCard(QPainter* painter, const QStyleOptionViewItem& option,
                         const QModelIndex& index) const;
    /// A caption-only row: dark tile, white border, leading text as the icon.
    void paintCaptionCard(QPainter* painter, const QStyleOptionViewItem& option,
                          const QModelIndex& index) const;

    DatasetGridModel* m_model = nullptr;
    DatasetThumbnailCache* m_cache = nullptr;
    QSet<QString> m_cutImages;          // case-folded paths of cut (faded) cards
    int m_padding = 8;
    int m_gap = 5;
};

} // namespace datasetkit

#endif // DATASETGRIDDELEGATE_H
