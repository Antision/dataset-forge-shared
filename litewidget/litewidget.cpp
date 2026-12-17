#include "litewidget.h"

#include <QApplication>
#include <QGuiApplication>
#include <QPainter>
#include <QPointer>
#include <QScreen>
#include <QTimer>
#include <QVBoxLayout>

namespace {
const QColor kBorderColor(74, 74, 82);     // 深灰边框
/*
 * 内容底色:和 LiteWindow / LiteWidget2 的 kPanelColor 统一(比标题栏 26,26,26
 * 更深)。原来这里是 27,27,31 —— 比 LiteWidget2 的标题条还亮一点,菜单弹出来
 * 显得"底比标题还浅"。
 */
const QColor kBodyColor(14, 14, 14, 250);
constexpr int kBorder = 1;
} // namespace

LiteWidget::LiteWidget(QWidget* parent)
    : QWidget(parent)
{
    setWindowFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint);
    setAttribute(Qt::WA_TranslucentBackground, false);
    setAutoFillBackground(false);

    m_outerLayout = new QVBoxLayout(this);
    m_outerLayout->setContentsMargins(kBorder, kBorder, kBorder, kBorder);
    m_outerLayout->setSpacing(0);

    m_content = new QWidget(this);
    m_content->setAutoFillBackground(false);
    m_outerLayout->addWidget(m_content);
}

LiteWidget::~LiteWidget() = default;

void liteCenterOnFirstShow(QWidget* window)
{
    if (!window)
        return;
    // A caller that placed the window itself (the menus and the add widget move
    // to the cursor before showing) keeps its position.
    if (window->testAttribute(Qt::WA_Moved))
        return;

    QScreen* screen = window->screen();
    if (!screen)
        screen = QGuiApplication::primaryScreen();
    const QRect available = screen ? screen->availableGeometry() : QRect();

    QRect frame(window->pos(), window->size());
    if (QWidget* owner = window->parentWidget()) {
        // Owned windows are placed by the system at the owner *widget's* origin,
        // so a dialog owned by a page deep in the editor column opened at the
        // bottom of the main window - half off-screen. The owner window's centre
        // is where these windows belong.
        frame.moveCenter(owner->window()->frameGeometry().center());
    } else if (available.isValid()) {
        frame.moveCenter(available.center());
    }

    if (available.isValid()) {
        frame.setWidth(qMin(frame.width(), available.width()));
        frame.setHeight(qMin(frame.height(), available.height()));
        frame.moveLeft(qBound(available.left(), frame.left(),
                              qMax(available.left(), available.right() - frame.width() + 1)));
        frame.moveTop(qBound(available.top(), frame.top(),
                             qMax(available.top(), available.bottom() - frame.height() + 1)));
    }
    window->setGeometry(frame);
}

namespace {
/// Raises `guard` once no popup menu is still the active popup, then keeps one
/// late confirmation. Windows restores the previously active window a beat
/// after a menu closes, which used to undo the raise of a window the menu had
/// just opened (Filter / Editor Layout ended up behind the main window).
void raiseAfterPopups(QPointer<QWidget> guard, bool activate, int popupWaits, bool confirm)
{
    if (!guard || !guard->isVisible())
        return;
    if (QApplication::activePopupWidget() && popupWaits < 50) {
        QTimer::singleShot(20, guard.data(), [guard, activate, popupWaits] {
            raiseAfterPopups(guard, activate, popupWaits + 1, true);
        });
        return;
    }
    if (guard->isMinimized())
        guard->setWindowState((guard->windowState() & ~Qt::WindowMinimized)
                              | Qt::WindowActive);
    guard->raise();
    if (activate)
        guard->activateWindow();
    if (confirm) {
        QTimer::singleShot(60, guard.data(), [guard, activate] {
            raiseAfterPopups(guard, activate, 50, false);
        });
    }
}
}

void liteRaiseOnTop(QWidget* window, bool activate)
{
    if (!window)
        return;
    // "Bring it to the front" has to include *un-minimizing* it: a window the
    // user minimized is not behind the owner, it is gone, and a raise() does
    // nothing for it. Cleared bit by bit so a maximized window stays maximized.
    if (window->isMinimized())
        window->setWindowState((window->windowState() & ~Qt::WindowMinimized) | Qt::WindowActive);
    if (window->isHidden())
        window->show();
    window->raise();
    if (activate)
        window->activateWindow();
    // Windows finishes activating the window that was clicked *after* the click
    // handler returns, so the raise above is often undone again. Repeating it on
    // the next event-loop turn is what makes the window stay in front - and when
    // a menu-bar action opened the window, the menu popup may still be active
    // for a moment after that turn, so wait for it to go away first and confirm
    // once more after the system has finished handing activation back.
    QPointer<QWidget> guard(window);
    QTimer::singleShot(0, guard.data(), [guard, activate] {
        raiseAfterPopups(guard, activate, 0, true);
    });
}

void LiteWidget::setContentWidget(QWidget* widget)
{
    if (widget == m_content)
        return;
    if (m_content) {
        m_outerLayout->removeWidget(m_content);
        delete m_content;
    }
    m_content = widget;
    if (m_content) {
        m_content->setParent(this);
        m_outerLayout->addWidget(m_content);
    }
}

QWidget* LiteWidget::takeContentWidget()
{
    if (!m_content)
        return nullptr;
    m_outerLayout->removeWidget(m_content);
    QWidget* taken = m_content;
    m_content = nullptr;
    taken->setParent(nullptr);
    return taken;
}

QVBoxLayout* LiteWidget::contentLayout() const
{
    if (!m_content)
        return nullptr;
    if (auto* existing = qobject_cast<QVBoxLayout*>(m_content->layout()))
        return existing;
    auto* layout = new QVBoxLayout(m_content);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    return layout;
}

void LiteWidget::setNoActivate(bool on)
{
    if (m_noActivate == on)
        return;
    m_noActivate = on;
    setAttribute(Qt::WA_ShowWithoutActivating, on);
    setAttribute(Qt::WA_X11DoNotAcceptFocus, on);
}

void LiteWidget::paintEvent(QPaintEvent* event)
{
    Q_UNUSED(event);
    QPainter painter(this);
    painter.fillRect(rect(), kBodyColor);
    QPen pen(kBorderColor);
    pen.setWidth(kBorder);
    painter.setPen(pen);
    painter.setBrush(Qt::NoBrush);
    painter.drawRect(rect().adjusted(0, 0, -1, -1));
}
