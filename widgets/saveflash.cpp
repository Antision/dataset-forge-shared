#include "saveflash.h"

#include <QPointer>
#include <QStyle>
#include <QTimer>
#include <QWidget>

namespace widgets {

void flashSaved(QWidget* target, int durationMs)
{
    if (!target)
        return;
    target->setProperty("saving", true);
    target->style()->unpolish(target);
    target->style()->polish(target);
    target->update();

    QPointer<QWidget> guard(target);
    QTimer::singleShot(durationMs, target, [guard]() {
        if (!guard)
            return;
        guard->setProperty("saving", false);
        guard->style()->unpolish(guard);
        guard->style()->polish(guard);
        guard->update();
    });
}

} // namespace widgets
