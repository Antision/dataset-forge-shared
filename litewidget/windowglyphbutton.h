#ifndef WINDOWGLYPHBUTTON_H
#define WINDOWGLYPHBUTTON_H

/*
 * WindowGlyphButton - Window buttons shared by the main window and LiteWidget2 (Close / Maximize /
 * restore/minimize).
 *
 * The three states of PNG: (normal / hover / pressed) are all drawn in paintEvent, 1.5px
 * Line, 10x10 graphics centered. In this way, under 150% / 200% zoom, it will not be as blurry as the bitmap, and it will not
 * Used in qrc to prepare two pictures for each button.
 *
 * Size: Default sizeHint 30x24; in the main window, put it into the menu bar, LiteWidget2 into strip,
 * Only setFixedWidth(30) / setFixedHeight(bar height) is required on both sides.
 */

#include <QIcon>
#include <QPushButton>

class WindowGlyphButton : public QPushButton
{
    Q_OBJECT
public:
    enum class Glyph {
        Close,
        Maximize,
        Restore,
        Minimize
    };
    Q_ENUM(Glyph)

    explicit WindowGlyphButton(Glyph glyph, QWidget* parent = nullptr);
    explicit WindowGlyphButton(QWidget* parent = nullptr);

    void setGlyph(Glyph glyph);
    Glyph glyph() const { return m_glyph; }

    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

protected:
    void paintEvent(QPaintEvent* event) override;
    void enterEvent(QEnterEvent* event) override;
    void leaveEvent(QEvent* event) override;

private:
    Glyph m_glyph = Glyph::Close;
};

#endif // WINDOWGLYPHBUTTON_H
