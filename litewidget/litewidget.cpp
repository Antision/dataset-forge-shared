#include "litewidget.h"

#include <QApplication>
#include <QGuiApplication>
#include <QPainter>
#include <QPointer>
#include <QScreen>
#include <QTimer>
#include <QVBoxLayout>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace {
const QColor kBorderColor(74, 74, 82);     // dark gray border
/*
 * Content background color: Unified with kPanelColor of LiteWindow / LiteWidget2 (than title bar 26, 26, 26
 * deeper).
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
/// Raises `guard` once no popup menu is still the active popup, then confirms
/// once more. Windows restores the previous active window a beat after a menu
/// closes, which can undo the raise of a window the menu just opened.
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

bool liteWindowReallyShown(const QWidget* window)
{
    if (!window || !window->isVisible())
        return false;
#ifdef Q_OS_WIN
    const WId wid = window->internalWinId();
    if (!wid)
        return false;
    return ::IsWindowVisible(reinterpret_cast<HWND>(wid)) != FALSE;
#else
    return true;
#endif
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
    // Windows finishes activating the clicked window after the click handler
    // returns, so a single raise is often undone. Repeat it on the next event
    // loop turn; when a menu-bar action opened the window, wait for the popup
    // trigger to close and confirm once more after activation settles.
    QPointer<QWidget> guard(window);
    QTimer::singleShot(0, guard.data(), [guard, activate] {
        raiseAfterPopups(guard, activate, 0, true);
    });
}

void liteShowWindow(QWidget* window, bool activate)
{
    if (!window)
        return;
#ifdef Q_OS_WIN
    /*
     * Qt can keep WA_WState_Visible set while the native window is hidden
     * (e.g. a frameless window closed from the taskbar). QWidget::show() is a
     * no-op in that state, so reset the Qt-side visibility first and let
     * show() run the real show path (ShowWindow + showEvent geometry).
     */
    if (window->isVisible() && !liteWindowReallyShown(window)) {
        // Restore a sane size *before* hide(): hideEvent remembers the geometry,
        // and an empty/0x0 one must not be stored.
        if (window->width() <= 1 || window->height() <= 1) {
            QSize sane = window->sizeHint();
            if (!sane.isValid() || sane.isEmpty())
                sane = window->minimumSizeHint();
            if (sane.isValid() && !sane.isEmpty())
                window->resize(sane);
        }
        window->hide();
    }
#endif
    if (window->isHidden())
        window->show();
    liteRaiseOnTop(window, activate);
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
