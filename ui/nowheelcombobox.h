#ifndef NOWHEELCOMBOBOX_H
#define NOWHEELCOMBOBOX_H

/**
 * @file nowheelcombobox.h
 * @brief A QComboBox must not change its value because the pointer scrolled.
 *
 * The merge decision combos sit in a table: scrolling that table with the wheel
 * over a combo used to flip the decision one step per notch - and one notch too
 * many lands on "Remove both", which recycles a training image on Save all.
 * A wheel belongs to the list under the pointer, not to a closed combo.
 *
 * The filter is installed on the application (once per process) so every combo
 * gets the behaviour without touching each construction site. An *open* popup is
 * left alone: there the wheel is how the user browses the entries.
 */

#include <QApplication>
#include <QComboBox>
#include <QEvent>
#include <QObject>
#include <QWidget>

class NoWheelComboBoxFilter : public QObject
{
public:
    explicit NoWheelComboBoxFilter(QObject* parent = nullptr) : QObject(parent) {}

protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        if (event->type() != QEvent::Wheel)
            return QObject::eventFilter(watched, event);
        auto* combo = qobject_cast<QComboBox*>(watched);
        if (!combo)
            return QObject::eventFilter(watched, event);
        // The popup is open: its list scrolls with the wheel as usual.
        if (QWidget* view = combo->view(); view && view->isVisible())
            return QObject::eventFilter(watched, event);
        // Swallow it: QComboBox::wheelEvent() would move the current index.
        event->ignore();
        return true;
    }
};

/// Installs the filter on the application, once. Safe to call from any window.
inline void installNoWheelComboBoxFilter()
{
    if (!qApp)
        return;
    const QString name = QStringLiteral("noWheelComboBoxFilter");
    if (qApp->findChild<QObject*>(name))
        return;
    auto* filter = new NoWheelComboBoxFilter(qApp);
    filter->setObjectName(name);
    qApp->installEventFilter(filter);
}

#endif // NOWHEELCOMBOBOX_H
