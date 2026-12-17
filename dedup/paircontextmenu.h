#ifndef PAIRCONTEXTMENU_H
#define PAIRCONTEXTMENU_H

/*
 * **Typesetting tool** for picture right-click menu (pure typesetting, not including business judgment).
 *
 * Just do three things:
 * 1) Use ordinary QMenu (native action), so that scrolling, keyboard, Esc, and screen edge flipping are all system behaviors;
 * 2) Draw a dividing line between segments (add QMenu::separator before each non-empty segment in sections),
 * Put Remove A / Remove B / Remove Both / Jump / other groups;
 * 3) Make a unified set of QSS that is consistent with the main interface (the color is taken from the QMenu section in imagededuplicatewindow.ui).
 *
 * Why not use QWidgetAction self-painted panel:
 * · The self-drawn button only supports a single line of plain text. QPushButton does not accept HTML. If you want to write "reason", you have to plug in <div>.
 * The results are displayed as text;
 * · There is also no native menu hover/keyboard/edge flip behavior.
 * Now "Why can't you click" is spelled directly in brackets after the entry text, and it's all in one line.
 */

#include <QPoint>
#include <QString>
#include <QVector>

#include <functional>

class QWidget;

namespace pairmenu {

struct Entry {
    QString text;
    bool    enabled = true;
    std::function<void()> trigger;   // Execute after clicking (execute after closing the menu)
};

/* Section = a contiguous group of items in a menu; separate lines are drawn between sections */
using Section = QVector<Entry>;

/*
 * In globalPos popup menu.
 * anchor is only used to locate/inherit the parent window (can be empty); sections will not pop up anything when it is empty.
 * The trigger is executed after menu.exec() returns - the pop-up menu is a nested event loop,
 * Moving files/rebuilding lists in it is equivalent to pulling the floor under your feet.
 */
void exec(QWidget *anchor, const QPoint &globalPos, const QVector<Section> &sections);

} // namespace pairmenu

#endif // PAIRCONTEXTMENU_H
