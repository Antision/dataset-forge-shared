#ifndef TAGVISUAL_H
#define TAGVISUAL_H

#include <QColor>
#include <QString>
#include <QVector>

/// One icon shown on a tag row (emoji text or a PNG path).
struct TagIconSpec {
    QString value;
    QString tooltip;
    /// Chip id; empty means "icon:<index>" (the decorative icons). Merge chips
    /// carry "merge:added" / "merge:removed" / "merge:modified" (MERGE-06).
    QString id;
    /// Optional tint: merge chips are green/red/yellow, decorative icons are
    /// drawn in white. Invalid means "the delegate's default".
    QColor color;
    /// Drawn dimmed: a merge chip that is not active (the row will not be
    /// written, or the removal will not happen).
    bool dimmed=false;
    /**
     * @brief Draw this chip as a rounded text pill (the wiki alias chips).
     *
     * `value` is the text inside the pill instead of an emoji. The delegate
     * renders it after the tag text instead of before it (see tailChips).
     */
    bool pill=false;
    /// True when `value` is a file path rather than an emoji/character.
    bool isImage() const;
};

/// What a tag row should look like. Filled by the decoration editor control,
/// stored on the tag, read by the delegate and by the reftaglist QSS.
struct TagVisual {
    bool hasColor=false;
    /// Left-to-right gradient (rainbow / "gradient from a to b" / multicolored).
    bool gradient=false;
    /// Equal-width colour bands ("blue and white striped panties").
    bool striped=false;
    /// Hair streaks: base colour + one cell per streak colour.
    bool streaked=false;
    /// Raw "green streaked hair": no base colour, only the streak cells.
    bool rawStreak=false;
    /// White base / first gradient stop: white fill+border, black text.
    bool whiteDominant=false;
    /// Base colour of a streak tag (valid when `hasBase`).
    QColor baseColor;
    bool hasBase=false;
    QColor border;
    QColor fill;
    /// Gradient stops or stripe/streak colours, left to right.
    QVector<QColor> gradientStops;
    /// Left to right, after the merge chips.
    QVector<TagIconSpec> icons;
    /// Merge review chips (`+ − M`), always before `icons` (MARK-08).
    QVector<TagIconSpec> mergeChips;
    /**
     * @brief Chips drawn after the tag text (the wiki alias pills).
     *
     * They are kept apart from `icons` because the row must reserve room on the
     * right for them; the text is elided to what is left between the two groups.
     */
    QVector<TagIconSpec> tailChips;
    /// Colour of the tag text while a merge is being reviewed (MERGE-06).
    /// Invalid means "the delegate's normal white/black".
    QColor textColor;

    bool isEmpty() const { return !hasColor&&icons.isEmpty()&&mergeChips.isEmpty(); }
};

#endif // TAGVISUAL_H
