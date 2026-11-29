#include "datasetgriddelegate.h"

#include "datasetgridmodel.h"
#include "datasetthumbnailcache.h"
#include "fonts.h"
#include "svgicon.h"

#include <QAbstractItemView>
#include <QListView>
#include <QFileInfo>
#include <QFontMetrics>
#include <QPainter>
#include <QStyle>

namespace datasetkit {

namespace {

const QChar kEllipsis(0x2026);

/// Selected cards are green (the user's choice); purple is reserved for the
/// "expand" toggle and the accent lines.
const QColor kSelectedFill(0x1c, 0x5c, 0x37);
const QColor kSelectedBorder(0x2f, 0xe0, 0x7f);
const QColor kHoverFill(0x24, 0x24, 0x24);
const QColor kCardFill(0x1b, 0x1b, 0x1b);
const QColor kHeaderLine(0x3f, 0x3f, 0x3f);
const QColor kHeaderText(0x9a, 0x9a, 0x9a);

bool isNameSeparator(QChar ch)
{
    return ch == QLatin1Char('_') || ch == QLatin1Char('-') || ch == QLatin1Char(' ')
           || ch == QLatin1Char('.') || ch == QLatin1Char('(');
}

QString middleElide(const QString& text, const QFontMetrics& metrics, int width, bool* elided)
{
    if (elided)
        *elided = false;
    if (text.isEmpty())
        return text;
    if (width <= 0) {
        if (elided)
            *elided = true;
        return QString();
    }
    if (metrics.horizontalAdvance(text) <= width)
        return text;

    constexpr int keepHead = 3;
    constexpr int keepTail = 3;
    if (text.size() <= keepHead + keepTail) {
        // Too short for "head…tail": keep as much of the head as fits.
        QString head;
        for (const QChar ch : text) {
            if (metrics.horizontalAdvance(head + ch + kEllipsis) > width)
                break;
            head.append(ch);
        }
        if (head.isEmpty())
            head = text.left(1);
        if (elided)
            *elided = true;
        return head + kEllipsis;
    }

    int head = keepHead;
    int tail = keepTail;
    while (head + tail < text.size()) {
        const QString candidate = text.left(head + 1) + kEllipsis + text.right(tail);
        if (metrics.horizontalAdvance(candidate) > width)
            break;
        ++head;
    }
    while (head + tail < text.size()) {
        const QString candidate = text.left(head) + kEllipsis + text.right(tail + 1);
        if (metrics.horizontalAdvance(candidate) > width)
            break;
        ++tail;
    }
    if (elided)
        *elided = true;
    return text.left(head) + kEllipsis + text.right(tail);
}

QFont nameFont()
{
    static const QFont font(appFontFamily(), 11);
    return font;
}

QFont headerFont()
{
    static const QFont font(appFontFamily(), 10);
    return font;
}

/// Card background for the current state. One place so an image card and a
/// folder card can never drift apart.
void paintCardBackground(QPainter* painter, const QRect& card, bool selected, bool hovered)
{
    painter->setPen(Qt::NoPen);
    painter->setBrush(selected ? kSelectedFill : (hovered ? kHoverFill : kCardFill));
    painter->drawRoundedRect(card, 4, 4);
    if (selected) {
        QPen pen(kSelectedBorder);
        pen.setWidth(1);
        pen.setCosmetic(true);
        painter->setPen(pen);
        painter->setBrush(Qt::NoBrush);
        painter->drawRoundedRect(card.adjusted(0, 0, -1, -1), 4, 4);
    }
}

} // namespace

DatasetNameLines layoutDatasetName(const QString& fileName, const QFontMetrics& metrics,
                                   int width)
{
    DatasetNameLines out;
    if (fileName.isEmpty())
        return out;
    if (metrics.horizontalAdvance(fileName) <= width) {
        out.first = fileName;
        return out;
    }

    // The extension is never elided, but it does count towards the total width.
    QString base = fileName;
    QString extension;
    const int dot = fileName.lastIndexOf(QLatin1Char('.'));
    if (dot > 0) {
        base = fileName.left(dot);
        extension = fileName.mid(dot);
    }

    if (base.isEmpty()) {
        out.first = middleElide(fileName, metrics, width, &out.elided);
        return out;
    }

    // Split the base near its middle, preferring a separator so the break looks
    // deliberate ("character_sheet_001" -> "character_" / "sheet_001.png").
    // Splitting *after* the separator keeps the underscore on the first line.
    int split = base.size() / 2;
    // Only separators reasonably close to the middle are worth using; a name
    // with one far-away underscore still reads better split in the middle.
    int bestDistance = qMax(1, base.size() / 4) + 1;
    for (int pos = 0; pos < base.size(); ++pos) {
        if (!isNameSeparator(base.at(pos)))
            continue;
        const int candidate = pos + 1;
        if (candidate <= 0 || candidate >= base.size())
            continue;
        const int distance = qAbs(candidate - base.size() / 2);
        if (distance < bestDistance) {
            bestDistance = distance;
            split = candidate;
        }
    }

    const QString headText = base.left(split);
    const QString tailText = base.mid(split);

    bool headElided = false;
    out.first = middleElide(headText, metrics, width, &headElided);

    const int extensionWidth = metrics.horizontalAdvance(extension);
    bool tailElided = false;
    if (metrics.horizontalAdvance(tailText + extension) <= width) {
        out.second = tailText + extension;
    } else if (extensionWidth >= width) {
        // The extension alone is wider than the card: nothing can be preserved.
        out.second = middleElide(tailText + extension, metrics, width, &tailElided);
    } else {
        out.second = middleElide(tailText, metrics, width - extensionWidth, &tailElided)
                     + extension;
    }

    out.elided = headElided || tailElided;
    return out;
}

DatasetGridDelegate::DatasetGridDelegate(DatasetGridModel* model, QObject* parent)
    : QStyledItemDelegate(parent)
    , m_model(model)
{
}

int DatasetGridDelegate::thumbnailSize() const
{
    return m_model ? m_model->thumbnailSize() : 128;
}

QRect DatasetGridDelegate::cardRect(const QStyleOptionViewItem& option) const
{
    return option.rect.adjusted(2, 2, -2, -2);
}

QSize DatasetGridDelegate::sizeHint(const QStyleOptionViewItem& option,
                                    const QModelIndex& index) const
{
    if (index.data(DatasetGridModel::FolderHeaderRole).toBool()) {
        int width = 320;
        if (const QWidget* widget = option.widget) {
            if (const auto* view = qobject_cast<const QListView*>(widget)) {
                width = view->viewport()->width() - view->spacing() * 2;
            } else {
                width = widget->width();
            }
        }
        return QSize(qMax(160, width), headerHeight());
    }
    const int thumb = thumbnailSize();
    const QFontMetrics metrics(nameFont());
    const int nameHeight = metrics.height() * nameLineCount() + 2;
    return QSize(thumb + m_padding * 2,
                 thumb + m_padding * 2 + m_gap + nameHeight);
}

void DatasetGridDelegate::paint(QPainter* painter, const QStyleOptionViewItem& option,
                                const QModelIndex& index) const
{
    if (!m_model)
        return;
    if (index.data(DatasetGridModel::FolderHeaderRole).toBool()) {
        paintFolderHeader(painter, option, index);
        return;
    }
    if (index.data(DatasetGridModel::FolderRole).toBool()) {
        paintFolderCard(painter, option, index);
        return;
    }

    const DatasetEntry* entry = m_model->entryAt(index.row());
    if (!entry)
        return;

    painter->save();
    painter->setRenderHint(QPainter::Antialiasing, true);
    painter->setRenderHint(QPainter::SmoothPixmapTransform, true);

    const QRect card = cardRect(option);
    const int thumb = thumbnailSize();
    const bool selected = option.state & QStyle::State_Selected;
    const bool hovered = option.state & QStyle::State_MouseOver;

    paintCardBackground(painter, card, selected, hovered);

    const QRect thumbRect(card.left() + m_padding, card.top() + m_padding, thumb, thumb);
    painter->setBrush(QColor(0x11, 0x11, 0x11));
    painter->setPen(Qt::NoPen);
    painter->drawRect(thumbRect);

    if (m_cache) {
        const QImage image = m_cache->thumbnail(entry->path, thumb);
        if (!image.isNull()) {
            QSize target = image.size();
            target.scale(thumbRect.size(), Qt::KeepAspectRatio);
            const QRect targetRect(thumbRect.left() + (thumbRect.width() - target.width()) / 2,
                                   thumbRect.top() + (thumbRect.height() - target.height()) / 2,
                                   target.width(), target.height());
            painter->drawImage(targetRect, image);
        }
    }

    const QFontMetrics metrics(nameFont());
    const int lineHeight = metrics.height();
    const QRect nameRect(thumbRect.left(),
                         thumbRect.bottom() + 1 + m_gap,
                         thumb, lineHeight * nameLineCount() + 2);
    painter->setFont(nameFont());
    painter->setPen(QColor(0xe8, 0xe8, 0xe8));

    const DatasetNameLines lines = layoutDatasetName(entry->name, metrics, thumb);
    painter->drawText(QRect(nameRect.left(), nameRect.top(), nameRect.width(), lineHeight),
                      Qt::AlignLeft | Qt::AlignVCenter, lines.first);
    if (!lines.second.isEmpty()) {
        painter->drawText(QRect(nameRect.left(), nameRect.top() + lineHeight,
                                nameRect.width(), lineHeight),
                          Qt::AlignLeft | Qt::AlignVCenter, lines.second);
    }

    // DS-03: the red frame wraps thumbnail + file name, 1px away from all sides.
    const int captionState = index.data(DatasetGridModel::CaptionStateRole).toInt();
    if (captionState != DatasetGridModel::CaptionPresent) {
        const QRect frame = thumbRect.united(nameRect).adjusted(-1, -1, 1, 1);
        QPen pen(QColor(0xd0, 0x34, 0x2c));
        pen.setWidth(1);
        pen.setCosmetic(true);
        painter->setPen(pen);
        painter->setBrush(Qt::NoBrush);
        painter->drawRoundedRect(frame, 4, 4);
    }

    painter->restore();
}

void DatasetGridDelegate::paintFolderHeader(QPainter* painter,
                                            const QStyleOptionViewItem& option,
                                            const QModelIndex& index) const
{
    const QString text = index.data(DatasetGridModel::FolderHeaderTextRole).toString();
    if (text.isEmpty())
        return;

    painter->save();
    painter->setRenderHint(QPainter::Antialiasing, true);
    painter->fillRect(option.rect, kCardFill);

    const QFontMetrics metrics(headerFont());
    const int maxTextWidth = qMax(40, option.rect.width() - 80);
    const QString shown = metrics.elidedText(text, Qt::ElideMiddle, maxTextWidth);
    const int textWidth = metrics.horizontalAdvance(shown);
    const int centerX = option.rect.center().x();
    const int lineY = option.rect.center().y();
    const int gap = 10;

    QPen linePen(kHeaderLine);
    linePen.setWidth(1);
    linePen.setCosmetic(true);
    painter->setPen(linePen);
    const int leftEnd = centerX - textWidth / 2 - gap;
    const int rightStart = centerX + textWidth / 2 + gap;
    if (leftEnd > option.rect.left() + 8) {
        painter->drawLine(option.rect.left() + 8, lineY, leftEnd, lineY);
    }
    if (rightStart < option.rect.right() - 8) {
        painter->drawLine(rightStart, lineY, option.rect.right() - 8, lineY);
    }

    painter->setFont(headerFont());
    painter->setPen(kHeaderText);
    painter->drawText(QRect(centerX - textWidth / 2,
                            option.rect.top(), textWidth, option.rect.height()),
                      Qt::AlignCenter, shown);
    painter->restore();
}

void DatasetGridDelegate::paintFolderCard(QPainter* painter,
                                          const QStyleOptionViewItem& option,
                                          const QModelIndex& index) const
{
    const QString name = index.data(Qt::DisplayRole).toString();
    if (name.isEmpty())
        return;

    painter->save();
    painter->setRenderHint(QPainter::Antialiasing, true);
    painter->setRenderHint(QPainter::SmoothPixmapTransform, true);

    const QRect card = cardRect(option);
    const int thumb = thumbnailSize();
    const bool selected = option.state & QStyle::State_Selected;
    const bool hovered = option.state & QStyle::State_MouseOver;
    paintCardBackground(painter, card, selected, hovered);

    const QRect iconBox(card.left() + m_padding, card.top() + m_padding, thumb, thumb);
    const int iconSide = qBound(32, thumb / 2, 96);
    const QPixmap glyph = svgicon::tinted(QStringLiteral(":/common/folder.svg"),
                                          QColor(0xc9, 0xb6, 0xff),
                                          QSize(iconSide, iconSide));
    painter->drawPixmap(iconBox.left() + (iconBox.width() - iconSide) / 2,
                        iconBox.top() + (iconBox.height() - iconSide) / 2, glyph);

    const QFontMetrics metrics(nameFont());
    const int lineHeight = metrics.height();
    const QRect nameRect(iconBox.left(), iconBox.bottom() + 1 + m_gap,
                         thumb, lineHeight + 2);
    painter->setFont(nameFont());
    painter->setPen(QColor(0xe8, 0xe8, 0xe8));
    painter->drawText(nameRect, Qt::AlignLeft | Qt::AlignVCenter,
                      metrics.elidedText(name, Qt::ElideMiddle, thumb));
    painter->restore();
}

} // namespace datasetkit
