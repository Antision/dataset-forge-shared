#include "paircontextmenu.h"

#include "deduppch.h"

#include <QAction>
#include <QMenu>

namespace {

/*
 * Menu style = copy of QMenu QSS in imagededuplicatewindow.ui.
 *
 * The purpose of writing it directly here is to use the same rule for "list row right-click" and "button right-click" -
 * The button is a sub-control, and the QSS inherited when the menu is set to parent may not be the same, so setting it explicitly is the most stable.
 */
const char *kMenuQss = R"(
QMenu {
    background-color: #000000;
    color: #cacaca;
    border: 1px solid #383838;
    border-radius: 2px;
    padding: 2px;
}
QMenu::item {
    padding: 8px 28px;
    border-radius: 4px;
    background-color: transparent;
}
QMenu::item:selected {
    background-color: #202538;
    color: white;
}
QMenu::item:disabled {
    color: #777D89;
}
QMenu::separator {
    height: 1px;
    background-color: #414550;
    margin: 5px 8px;
}
)";

} // namespace

namespace pairmenu {

void exec(QWidget *anchor, const QPoint &globalPos, const QVector<Section> &sections)
{
    QMenu menu(anchor);
    menu.setStyleSheet(QString::fromUtf8(kMenuQss));

    std::function<void()> chosen;
    bool anyAdded = false;

    for (const Section &sec : sections) {
        if (sec.isEmpty())
            continue;
        if (anyAdded)
            menu.addSeparator();     // Separator line between sections (arrange vertically, a horizontal line separates two groups)
        for (const Entry &e : sec) {
            QAction *act = menu.addAction(e.text);
            act->setEnabled(e.enabled);
            std::function<void()> trig = e.trigger;
            QObject::connect(act, &QAction::triggered, &menu,
                             [&chosen, trig]() { chosen = trig; });
        }
        anyAdded = true;
    }

    if (!anyAdded)
        return;

    menu.exec(globalPos);
    // Menu is closed: execute the action again to avoid changing m_pairs / moving files in the nested event loop
    if (chosen)
        chosen();
}

} // namespace pairmenu
