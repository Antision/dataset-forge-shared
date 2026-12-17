#include "animations.h"

#include <QCursor>
#include <QGraphicsOpacityEffect>
#include <QLabel>
#include <QPropertyAnimation>
#include <QTimer>
#include <QWidget>

void createFloatingLabel(QWidget*parent,const QString &text)
{
    Q_UNUSED(parent);
    /*
     * The top-level penetration window is no longer a child control of parent.
     *
     * Use independent top-level window + Qt::WindowTransparentForInput instead of child control +
     * WA_TransparentForMouseEvents:The latter searches for drag and drop targets (QWidget::childAt)
     * will still hit, ignore for Drag* will break the drop chain.
     * Windows is mapped to WS_EX_LAYERED|WS_EX_TRANSPARENT, and the system-level hit test is skipped directly.
     * Mouse and drag-and-drop are all penetrated, and the focus is not grabbed (WA_ShowWithoutActivating).
     */
    QLabel *label = new QLabel(nullptr);
    label->setText(text);
    label->setStyleSheet(
        "background-color: rgba(0, 160, 160, 60);"
        "color: white;"
        "padding: 2px 2px;"
        "border-radius: 4px;"
        );
    label->setWindowFlags(Qt::FramelessWindowHint
                          | Qt::WindowStaysOnTopHint
                          | Qt::Tool
                          | Qt::WindowTransparentForInput);
    label->setAttribute(Qt::WA_TransparentForMouseEvents);
    label->setAttribute(Qt::WA_ShowWithoutActivating);
    label->setAttribute(Qt::WA_TranslucentBackground);
    /*
     * When the text is very long, it must be done manually adjustSize:
     * Next, we need to use the size positioning of label (there is still one step left of the automatic layout of show()),
     * If you don't adjust it, you will still get the default size when long text, and the label will not be stretched by the text.
     */
    label->adjustSize();
    // The top-level window directly uses global coordinates: the cursor position is 1/4 of the size to the upper left, and does not cover the drop point.
    label->move(QCursor::pos() - QPoint{label->width()/4, label->height()/4});
    label->show();

    // transparency effect
    auto *opacityEffect = new QGraphicsOpacityEffect(label);
    label->setGraphicsEffect(opacityEffect);
    opacityEffect->setOpacity(1.0);

    // Start animation after 1 second
    QTimer::singleShot(1000, label, [=]() {
        // Displacement animation (floating upward)
        QPropertyAnimation *posAnim =
            new QPropertyAnimation(label, "pos");
        posAnim->setDuration(1000);
        posAnim->setStartValue(label->pos());
        posAnim->setEndValue(label->pos() + QPoint(0, -40));
        posAnim->setEasingCurve(QEasingCurve::OutCubic);

        // transparency animation
        QPropertyAnimation *opacityAnim =
            new QPropertyAnimation(opacityEffect, "opacity");
        opacityAnim->setDuration(1000);
        opacityAnim->setStartValue(1.0);
        opacityAnim->setEndValue(0.0);

        posAnim->start(QAbstractAnimation::DeleteWhenStopped);
        opacityAnim->start(QAbstractAnimation::DeleteWhenStopped);

        // Destroy the control after the animation ends
        QObject::connect(opacityAnim, &QPropertyAnimation::finished,
                         label, &QLabel::deleteLater);
    });
}
