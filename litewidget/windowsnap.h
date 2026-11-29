#ifndef WINDOWSNAP_H
#define WINDOWSNAP_H

/**
 * @file windowsnap.h
 * @brief "Drag to the top = maximize", the way a normal window does it.
 *
 * The first implementation maximized the window the moment the cursor touched
 * the top edge. Two things were wrong with that: the window jumped away under
 * the cursor, and (because maximizing can re-create the native window) the mouse
 * grab was lost, so the user could not drag it back down without releasing.
 *
 * A native window instead shows a translucent preview while the cursor is at the
 * edge and applies the maximize on mouse **release**. That is what this helper
 * is for: `atTopEdge()` decides, `maximizeRect()` is the target geometry and
 * `Preview` is the rectangle drawn meanwhile. It never accepts input.
 */

#include <QRect>
#include <QWidget>

class QScreen;

namespace windowsnap {

/// Distance from the top edge of a screen that counts as "snap here".
constexpr int kEdgeMargin = 8;

bool atTopEdge(const QPoint& globalCursor, const QScreen* screen,
               int margin = kEdgeMargin);

/// The geometry a maximized window gets on `screen` (its available area).
QRect maximizeRect(const QScreen* screen);

/**
 * @brief The translucent "it will land here" rectangle.
 *
 * Owned by the window that creates it (a child, but a tool window on screen):
 * it is transparent for input and never takes focus, so the drag continues
 * underneath it.
 */
class Preview : public QWidget
{
    Q_OBJECT
public:
    explicit Preview(QWidget* owner);

    /// Shows (or moves) the preview over `rect`; no-op when already there.
    void showFor(const QRect& rect);
    void hideNow();
    bool isShown() const { return isVisible(); }

protected:
    void paintEvent(QPaintEvent* event) override;
};

} // namespace windowsnap

#endif // WINDOWSNAP_H
