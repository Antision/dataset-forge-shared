#include "windowsnap.h"

#include <QGuiApplication>
#include <QPainter>
#include <QScreen>

namespace windowsnap {

bool atTopEdge(const QPoint& globalCursor, const QScreen* screen, int margin)
{
    if (!screen)
        return false;
    // The *screen* top, not the work-area top: on a multi-monitor setup the work
    // area can start below the physical edge, and the edge is what the cursor
    // actually touches.
    const QRect full = screen->geometry();
    return globalCursor.y() <= full.top() + qMax(0, margin)
           && globalCursor.y() >= full.top() - qMax(0, margin);
}

QRect maximizeRect(const QScreen* screen)
{
    return screen ? screen->availableGeometry() : QRect();
}

Preview::Preview(QWidget* owner)
    : QWidget(owner,
              Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint
                  | Qt::WindowTransparentForInput | Qt::WindowDoesNotAcceptFocus)
{
    setAttribute(Qt::WA_ShowWithoutActivating, true);
    setAttribute(Qt::WA_TransparentForMouseEvents, true);
    setAttribute(Qt::WA_TranslucentBackground, true);
    setFocusPolicy(Qt::NoFocus);
}

void Preview::showFor(const QRect& rect)
{
    if (rect.isEmpty())
        return;
    // A small inset so the preview reads as a target, not as the window itself.
    const QRect target = rect.adjusted(4, 4, -4, -4);
    if (geometry() != target)
        setGeometry(target);
    if (!isVisible()) {
        show();
        raise();
    }
}

void Preview::hideNow()
{
    if (isVisible())
        hide();
}

void Preview::paintEvent(QPaintEvent*)
{
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);
    QColor fill(0x60, 0x45, 0xd6, 70);
    QColor border(0xa5, 0x8b, 0xff, 170);
    QPen pen(border);
    pen.setWidth(2);
    painter.setPen(pen);
    painter.setBrush(fill);
    painter.drawRoundedRect(rect().adjusted(2, 2, -2, -2), 8, 8);
}

} // namespace windowsnap
