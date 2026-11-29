#ifndef MENUSTYLE_H
#define MENUSTYLE_H

/**
 * @file menustyle.h
 * @brief Dark QMenu sheet shared by tqe's picture list and the dataset windows.
 *
 * A QMenu is a top-level popup on Windows and does not reliably inherit the
 * widget sheet of the button/list that opened it; without this it falls back to
 * the light system colours (white text on white, or black on grey).
 *
 * No frame around the popup and no generous padding: the menu should read as a
 * list of rows. (The first version put a purple border around it plus 4+5px of
 * air around every item; the user rejected that on sight.)
 */

#include <QString>

namespace commonui {

inline QString menuSheet()
{
    return QStringLiteral(
        "QMenu{background:#232323;color:#e8e8e8;border:1px solid #333333;padding:1px;}"
        "QMenu::item{padding:4px 16px 4px 28px;background:transparent;}"
        "QMenu::item:selected{background:#3d2b70;}"
        "QMenu::item:disabled{color:#777777;}"
        "QMenu::separator{height:1px;background:#3a3a3a;margin:2px 6px;}");
}

} // namespace commonui

#endif // MENUSTYLE_H
