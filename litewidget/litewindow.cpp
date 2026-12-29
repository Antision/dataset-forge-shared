#include "litewindow.h"

#include "litewidget2geometry.h"
#include "windowglyphbutton.h"
#include "windowsnap.h"

#include <QApplication>
#include <QCloseEvent>
#include <QEvent>
#include <QGuiApplication>
#include <QHash>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QRegion>
#include <QScreen>
#include <QTimer>
#include <QVBoxLayout>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace {

constexpr int kResizeBorder = 6;
constexpr int kSnapDistance = 8;      // Drag to the top of the screen to maximize within +8px
constexpr int kTearOffDistance = 24;  // Drag 24px to restore in maximized state

/// In-process window geometry memory (key -> last geometry). Does not drop: Restart to return to recommended size.
QHash<QString, QRect> s_savedGeometry;

} // namespace

LiteWindow::LiteWindow(QWidget* parent)
    : LiteWidget(parent)
    , m_titleBarHeight(litewidget2::kStripHeight)
    , m_cornerRadius(litewidget2::kBodyRadius)
{
    setWindowFlags(Qt::Window | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint);
    setAttribute(Qt::WA_TranslucentBackground, true);
    setAttribute(Qt::WA_NoSystemBackground, true);
    setMouseTracking(true);
    setMinimumSize(320, 160);
    setWindowTitle(QStringLiteral("LiteWindow"));

    // The base class layer "1px Content Container in the Border" is not used: the content of this class is placed under the title bar and is placed by yourself.
    delete takeContentWidget();
    if (QLayout* outer = layout())
        outer->setContentsMargins(0, 0, 0, 0);

    m_content = new QWidget(this);
    m_content->setObjectName(QStringLiteral("litewindowContent"));
    m_content->setAutoFillBackground(false);

    /*
     * A unified background color for content panels. The rules are written on the window, press objectName to select the content panel:
     * The consumer's ui->setupUi(contentWidget()) will not change this name, so the panel defaults
     * That is kPanelColor; when the panel has its own style sheet (QSS priority is according to "own table is higher")
     * Can still be covered. Without this rule, the panel will not draw the bottom, and the QSS of the host window will directly be revealed——
     * This is how the `QWidget{background: rgb(15,31,23)}` in the main window leaked into the log window.
     */
    setStyleSheet(QStringLiteral(
        "QWidget#litewindowContent { background-color: rgb(14, 14, 14); }"));

    m_closeButton = new WindowGlyphButton(WindowGlyphButton::Glyph::Close, this);
    m_toggleButton = new WindowGlyphButton(WindowGlyphButton::Glyph::Maximize, this);
    m_minimizeButton = new WindowGlyphButton(WindowGlyphButton::Glyph::Minimize, this);
    connect(m_closeButton, &QPushButton::clicked, this, &LiteWindow::requestClose);
    connect(m_toggleButton, &QPushButton::clicked, this,
            [this] { setMaximizedFlag(!m_maximized); });
    connect(m_minimizeButton, &QPushButton::clicked, this, &QWidget::showMinimized);

    // There is no need to set resize: to resize here. If WA_Resized, show() is set, it will not be pressed again.
    // sizeHint() has fixed size, and sizeHint() overridden by derived classes is all invalid (filterWidget is
    // The vertical window of 430x780 turns out to be the horizontal window of 640x480 every time it is opened). First shown in
    // Press sizeHint in showEvent.
    layoutChildren();
}

LiteWindow::~LiteWindow() = default;

void LiteWindow::setContentWidget(QWidget* widget)
{
    if (widget == m_content)
        return;
    delete m_content;
    m_content = widget;
    if (m_content) {
        m_content->setParent(this);
        m_content->show();
    }
    layoutChildren();
}

QVBoxLayout* LiteWindow::contentLayout() const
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

QRect LiteWindow::titleBarRect() const
{
    return QRect(0, 0, width(), m_titleBarHeight);
}

QRect LiteWindow::closeRect() const
{
    return QRect(width() - litewidget2::kCloseWidth, 0,
                 litewidget2::kCloseWidth, m_titleBarHeight);
}

QRect LiteWindow::toggleRect() const
{
    return closeRect().translated(-litewidget2::kCloseWidth, 0);
}

QRect LiteWindow::minimizeRect() const
{
    return toggleRect().translated(-litewidget2::kCloseWidth, 0);
}

void LiteWindow::setTitleBarHeight(int height)
{
    height = qMax(litewidget2::kStripHeight, height);
    if (m_titleBarHeight == height)
        return;
    m_titleBarHeight = height;
    layoutChildren();
    updateGeometry();
    update();
}

void LiteWindow::setCornerRadius(qreal radius)
{
    radius = qMax(0.0, radius);
    if (qFuzzyCompare(m_cornerRadius, radius))
        return;
    m_cornerRadius = radius;
    layoutChildren();
    update();
}

void LiteWindow::setTitleBarLeadingWidget(QWidget* widget)
{
    if (m_titleBarLeading == widget)
        return;
    if (m_titleBarLeading && m_titleBarLeading->parentWidget() == this)
        m_titleBarLeading->deleteLater();
    m_titleBarLeading = widget;
    if (m_titleBarLeading) {
        m_titleBarLeading->setParent(this);
        m_titleBarLeading->show();
    }
    layoutChildren();
    update();
}

QSize LiteWindow::sizeHint() const
{
    QSize content;
    if (m_content) {
        if (QLayout* contentLayout = m_content->layout())
            content = contentLayout->sizeHint();
        else
            content = m_content->sizeHint();
    }
    if (!content.isValid() || content.isEmpty())
        return QSize(640, 480);
    return QSize(content.width() + 2 * litewidget2::kContentInset,
                 content.height() + m_titleBarHeight + litewidget2::kContentInset);
}

QSize LiteWindow::minimumSizeHint() const
{
    QSize content;
    if (m_content) {
        if (QLayout* contentLayout = m_content->layout())
            content = contentLayout->minimumSize();
        else
            content = m_content->minimumSizeHint();
    }
    if (!content.isValid())
        content = QSize(0, 0);
    return QSize(qMax(320, content.width() + 2 * litewidget2::kContentInset),
                 qMax(160, content.height() + m_titleBarHeight
                               + litewidget2::kContentInset));
}

void LiteWindow::setGeometryKey(const QString& key)
{
    m_geometryKey = key;
}

QString LiteWindow::geometryKey() const
{
    if (!m_geometryKey.isEmpty())
        return m_geometryKey;
    return QString::fromLatin1(metaObject()->className());
}

bool LiteWindow::hasStoredGeometry() const
{
    return s_savedGeometry.contains(geometryKey());
}

void LiteWindow::layoutChildren()
{
    if (m_content) {
        const int inset = litewidget2::kContentInset;
        const int top = m_titleBarHeight;
        m_content->setGeometry(inset, top, width() - 2 * inset,
                               height() - top - inset);
        // Most of the panels will be laid with their own dark background (QSS), and the lower left/lower right will be drawn at right angles without cutting.
        const QPainterPath clip = litewidget2::contentPath(
            QRectF(QPointF(0, 0), QSizeF(m_content->size())),
            qMax(0.0, m_cornerRadius - inset));
        m_content->setMask(QRegion(clip.toFillPolygon().toPolygon()));
    }
    if (m_titleBarLeading) {
        QSize target=m_titleBarLeading->sizeHint();
        if (m_titleBarLeading->minimumSize() == m_titleBarLeading->maximumSize())
            target=m_titleBarLeading->size();
        const int height=qBound(20, target.height(), qMax(20, m_titleBarHeight - 8));
        const int width=qMax(20, target.width());
        const int x=litewidget2::kContentInset + 8;
        const int y=(m_titleBarHeight - height) / 2;
        m_titleBarLeading->setGeometry(x, y, width, height);
        m_titleBarLeading->raise();
    }
    if (m_closeButton) {
        m_closeButton->setFixedSize(closeRect().size());
        m_closeButton->setGeometry(closeRect());
        if (!m_maximized && m_cornerRadius > litewidget2::kBodyRadius + 0.5) {
            // The button's own hover corner is 2px; clip it to the window's
            // larger outer radius so the red close hover cannot fill the
            // transparent rounded corner.
            const QRectF r(m_closeButton->rect());
            const qreal rad=qMin(m_cornerRadius, qMin(r.width(), r.height()) / 2.0);
            QPainterPath clip;
            clip.moveTo(r.left(), r.top());
            clip.lineTo(r.right() - rad, r.top());
            clip.quadTo(r.right(), r.top(), r.right(), r.top() + rad);
            clip.lineTo(r.right(), r.bottom());
            clip.lineTo(r.left(), r.bottom());
            clip.closeSubpath();
            m_closeButton->setMask(QRegion(clip.toFillPolygon().toPolygon()));
        } else {
            m_closeButton->clearMask();
        }
        m_closeButton->raise();
    }
    if (m_toggleButton) {
        m_toggleButton->setFixedSize(toggleRect().size());
        m_toggleButton->setGeometry(toggleRect());
        m_toggleButton->raise();
    }
    if (m_minimizeButton) {
        m_minimizeButton->setFixedSize(minimizeRect().size());
        m_minimizeButton->setGeometry(minimizeRect());
        m_minimizeButton->raise();
    }
}

void LiteWindow::updateChrome()
{
    if (m_toggleButton) {
        m_toggleButton->setGlyph(m_maximized ? WindowGlyphButton::Glyph::Restore
                                             : WindowGlyphButton::Glyph::Maximize);
        m_toggleButton->show();
    }
    if (m_minimizeButton)
        m_minimizeButton->show();
    layoutChildren();
    update();
}

QPainterPath LiteWindow::silhouette(qreal inset) const
{
    const QRectF r = QRectF(rect()).adjusted(inset, inset, -inset, -inset);
    const qreal radius = m_maximized
                             ? 0.0
                             : qMax(0.0, m_cornerRadius - inset);
    QPainterPath path;
    path.addRoundedRect(r, radius, radius);
    return path;
}

void LiteWindow::paintEvent(QPaintEvent* event)
{
    Q_UNUSED(event);
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);

    // Three layers of filling: light gray outer frame → striped gray inner frame → body, the same set as LiteWidget2.
    // When the task is in progress, the inner frame (that is, the title bar) changes to dark green.
    const QColor& strip = m_busy ? litewidget2::kStripColorBusy
                                 : litewidget2::kStripColor;
    const qreal radius = m_maximized ? 0.0 : m_cornerRadius;
    const bool customFrame = m_titleBarHeight != litewidget2::kStripHeight
                             || !qFuzzyCompare(m_cornerRadius,
                                               qreal(litewidget2::kBodyRadius));
    if (customFrame) {
        QPainterPath outer;
        outer.addRoundedRect(QRectF(rect()), radius, radius);
        painter.fillPath(outer, litewidget2::kOutlineColor);
        QPainterPath inner;
        inner.addRoundedRect(QRectF(rect()).adjusted(litewidget2::kStroke,
                                                     litewidget2::kStroke,
                                                     -litewidget2::kStroke,
                                                     -litewidget2::kStroke),
                             qMax(0.0, radius - litewidget2::kStroke),
                             qMax(0.0, radius - litewidget2::kStroke));
        painter.fillPath(inner, strip);
        const QRectF bodyRect=QRectF(rect()).adjusted(
            litewidget2::kContentInset, m_titleBarHeight,
            -litewidget2::kContentInset, -litewidget2::kContentInset);
        const qreal bodyRadius=qMax(0.0, radius - litewidget2::kContentInset);
        QPainterPath body;
        body.moveTo(bodyRect.left(), bodyRect.top());
        body.lineTo(bodyRect.right(), bodyRect.top());
        body.lineTo(bodyRect.right(), bodyRect.bottom() - bodyRadius);
        if (bodyRadius >= 0.5)
            body.arcTo(QRectF(bodyRect.right() - 2 * bodyRadius,
                              bodyRect.bottom() - 2 * bodyRadius,
                              2 * bodyRadius, 2 * bodyRadius), 0, -90);
        else
            body.lineTo(bodyRect.right(), bodyRect.bottom());
        body.lineTo(bodyRect.left() + bodyRadius, bodyRect.bottom());
        if (bodyRadius >= 0.5)
            body.arcTo(QRectF(bodyRect.left(), bodyRect.bottom() - 2 * bodyRadius,
                              2 * bodyRadius, 2 * bodyRadius), 270, -90);
        else
            body.lineTo(bodyRect.left(), bodyRect.bottom());
        body.lineTo(bodyRect.left(), bodyRect.top());
        body.closeSubpath();
        painter.fillPath(body, litewidget2::kBodyColor);
    } else {
        painter.fillPath(silhouette(0), litewidget2::kOutlineColor);
        painter.fillPath(silhouette(litewidget2::kStroke), strip);
        painter.fillPath(litewidget2::bodyPath(QRectF(rect()), litewidget2::kContentInset, false),
                         litewidget2::kBodyColor);
    }

    if (!windowTitle().isEmpty()) {
        const int left = (m_titleBarLeading && m_titleBarLeading->isVisible())
                             ? m_titleBarLeading->geometry().right() + 10
                             : litewidget2::kContentInset + 10;
        const int right = minimizeRect().left() - 6;
        const QRect textRect(left, 0, qMax(0, right - left), m_titleBarHeight);
        if (textRect.width() > 8) {
            QFont titleFont = font();
            if (titleFont.pointSizeF() > 0.0)
                titleFont.setPointSizeF(qMax(8.0, titleFont.pointSizeF()
                                                 + (m_titleBarHeight > 32 ? 0.5 : -1.5)));
            painter.setFont(titleFont);
            painter.setPen(QColor(0xc9, 0xc9, 0xc9));
            const QString elided = painter.fontMetrics().elidedText(
                windowTitle(), Qt::ElideRight, textRect.width());
            painter.drawText(textRect, Qt::AlignVCenter | Qt::AlignLeft, elided);
        }
    }
}

void LiteWindow::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    const qreal dpr = devicePixelRatioF();
    if (!m_sizeLocked && qFuzzyCompare(dpr, m_stableDpr == 0.0 ? dpr : m_stableDpr)) {
        m_stableSize = size();
        m_stableDpr = dpr;
    }
    layoutChildren();
}

bool LiteWindow::event(QEvent* event)
{
    /*
     * The title bar is self-paint (paintEvent directly reads windowTitle()). Qt only for native
     * Title bar processing QEvent::WindowTitleChange, frameless window will not be automatically redrawn.
     * So the text after setWindowTitle() will not change until the next time focus/click brings paint.
     * Explicit update() is used here to refresh all real-time titles such as "A 12" / "B 11" immediately.
     */
    const bool handled = QWidget::event(event);
    if (event && event->type() == QEvent::WindowTitleChange)
        update();
    // Activated by a click but still drawn below the main window (Windows
    // sometimes hands activation without re-ordering a layered frameless
    // window): one deferred raise makes the click bring it to the front.
    if (event && event->type() == QEvent::WindowActivate) {
        QTimer::singleShot(0, this, [this] {
            if (!isVisible())
                return;
            // Qt says visible but the native window is hidden (stale visibility
            // after the taskbar closed it): activation alone cannot show a
            // hidden HWND. Reset the Qt state so show() really brings it back.
            if (!liteWindowReallyShown(this)) {
                if (width() <= 1 || height() <= 1) {
                    QSize sane = sizeHint();
                    if (!sane.isValid() || sane.isEmpty())
                        sane = minimumSizeHint();
                    if (sane.isValid() && !sane.isEmpty())
                        resize(sane);
                }
                hide();
                show();
            }
            raise();
        });
    }
    return handled;
}

void LiteWindow::changeEvent(QEvent* event)
{
    const bool dpiChange = event->type() == QEvent::ScreenChangeInternal
                           || event->type() == QEvent::DevicePixelRatioChange;
    if (!dpiChange) {
        QWidget::changeEvent(event);
        return;
    }

    const QSize keep = m_dragging ? m_dragSize : m_stableSize;
    const bool restore = !m_maximized && keep.isValid() && keep.width() > 0;
    m_sizeLocked = true;
    QWidget::changeEvent(event);
    m_sizeLocked = false;

    if (restore && size() != keep)
        resize(keep);
    m_stableDpr = devicePixelRatioF();
    if (!restore)
        m_stableSize = size();
    update();
}

void LiteWindow::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    // A window that blocks its owner must not come up behind it. Every dialog in
    // both programs is a LiteWindow (message boxes, save prompts, the viewers), so
    // this is the one place that has to get it right - the "Recover session" box
    // was open and invisible, and the main window's X looked dead because of it.
    // The image preview opts out: it is a viewer, not a prompt (see
    // activatesOnShow()).
    liteRaiseOnTop(this, activatesOnShow());
    // When child controls (tables, lists, buttons) receive mouse movement, the window's own mouseMoveEvent will not run.
    // The edge cursor can only be reset by an application-level filter (see eventFilter). Only installed during display.
    if (!m_cursorFilterInstalled) {
        qApp->installEventFilter(this);
        m_cursorFilterInstalled = true;
    }
    if (m_maximized)
        return;
    if (m_geometryManaged)
        return;                       // the host places this window (see header)

    QScreen* screen = this->screen();
    if (!screen)
        screen = QGuiApplication::primaryScreen();

    // It is displayed for the first time, and the caller did not display resize: press sizeHint() to set the size.
    // (Must be before setMinimumSize: there can be easily resize, put WA_Resized.)
    if (!testAttribute(Qt::WA_Resized) && !hasStoredGeometry()) {
        QSize hint = sizeHint();
        if (screen)
            hint = hint.boundedTo(screen->availableGeometry().size());
        if (hint.isValid() && !hint.isEmpty())
            resize(hint);
    }

    QSize minimum = minimumSizeHint();
    if (screen)
        minimum = minimum.boundedTo(screen->availableGeometry().size());
    if (minimum != minimumSize())
        setMinimumSize(minimum);

    const auto it = s_savedGeometry.constFind(geometryKey());
    if (it == s_savedGeometry.constEnd() || !it->isValid()) {
        // Never shown before: middle of the owner, not the system's default spot
        // (which is the parent widget's origin - the bottom of the main window
        // for a dialog owned by a page down the editor column).
        liteCenterOnFirstShow(this);
        return;
    }

    QRect geometry = *it;
    // Press "Last screen" to clip: the new window may be placed by the system on another screen where the cursor is.
    QScreen* target = QGuiApplication::screenAt(geometry.center());
    if (!target)
        target = screen;
    if (target) {
        const QRect available = target->availableGeometry();
        geometry.setWidth(qMin(geometry.width(), available.width()));
        geometry.setHeight(qMin(geometry.height(), available.height()));
        geometry.moveLeft(qBound(available.left(), geometry.left(),
                                 qMax(available.left(), available.right() - geometry.width() + 1)));
        geometry.moveTop(qBound(available.top(), geometry.top(),
                                qMax(available.top(), available.bottom() - geometry.height() + 1)));
    }
    setGeometry(geometry);
}

void LiteWindow::hideEvent(QHideEvent* event)
{
    if (m_snapPreview)
        m_snapPreview->hideNow();
    QWidget::hideEvent(event);
    if (m_cursorFilterInstalled) {
        qApp->removeEventFilter(this);
        m_cursorFilterInstalled = false;
    }
    if (m_maximized || isMinimized())
        return;
    if (geometry().isValid())
        s_savedGeometry.insert(geometryKey(), geometry());
}

void LiteWindow::closeEvent(QCloseEvent* event)
{
    event->accept();
    emit closed();
}

void LiteWindow::requestClose()
{
    // Hide first, then tell the owner: a window with unsaved content may choose
    // to show() itself again from the closed handler (Cancel), and an emit-first
    // order would hide it right after that. LiteWidget2 already works this way.
    hide();
    emit closed();
}

void LiteWindow::setMaximizedFlag(bool on)
{
    if (on == m_maximized)
        return;
    if (on) {
        QScreen* screen = this->screen();
        if (!screen)
            screen = QGuiApplication::primaryScreen();
        if (screen)
            applyMaximized(true, screen->availableGeometry());
    } else {
        m_maximized = false;
        if (m_restoreGeometry.isValid())
            setGeometry(m_restoreGeometry);
        updateChrome();
    }
}

void LiteWindow::setBusy(bool on)
{
    if (m_busy == on)
        return;
    m_busy = on;
    update();
}

void LiteWindow::applyMaximized(bool on, const QRect& available)
{
    if (on) {
        if (!m_maximized)
            m_restoreGeometry = geometry();
        m_maximized = true;
        setGeometry(available);
    } else {
        m_maximized = false;
        if (m_restoreGeometry.isValid())
            setGeometry(m_restoreGeometry);
    }
    updateChrome();
}

void LiteWindow::restoreFromMaximized(const QPoint& globalCursor)
{
    QRect restored = m_restoreGeometry;
    if (!restored.isValid())
        restored = QRect(QPoint(0, 0), sizeHint());

    const qreal relativeX = width() > 0 ? qreal(m_dragOffset.x()) / qreal(width()) : 0.5;
    m_maximized = false;
    setGeometry(restored);
    const int x = globalCursor.x() - qRound(relativeX * restored.width());
    const int y = globalCursor.y() - litewidget2::kStripHeight / 2;
    move(x, y);
    m_dragOffset = globalCursor - pos();
    m_dragSize = size();
    updateChrome();
}

int LiteWindow::resizeEdgesAt(const QPoint& pos) const
{
    if (m_maximized)
        return EdgeNone;
    const int border = kResizeBorder;
    int edges = EdgeNone;
    if (pos.x() < border)
        edges |= EdgeLeft;
    if (pos.x() >= width() - border)
        edges |= EdgeRight;
    if (pos.y() < border)
        edges |= EdgeTop;
    if (pos.y() >= height() - border)
        edges |= EdgeBottom;
    return edges;
}

void LiteWindow::updateResizeCursor(int edges)
{
    Qt::CursorShape shape = Qt::ArrowCursor;
    switch (edges) {
    case EdgeLeft:
    case EdgeRight:
        shape = Qt::SizeHorCursor;
        break;
    case EdgeTop:
    case EdgeBottom:
        shape = Qt::SizeVerCursor;
        break;
    case EdgeLeft | EdgeTop:
    case EdgeRight | EdgeBottom:
        shape = Qt::SizeFDiagCursor;
        break;
    case EdgeRight | EdgeTop:
    case EdgeLeft | EdgeBottom:
        shape = Qt::SizeBDiagCursor;
        break;
    default:
        break;
    }
    if (shape == m_resizeCursor)
        return;                     // an application filter calls this per move
    m_resizeCursor = shape;
    setCursor(shape);
    if (m_content)
        m_content->setCursor(shape);
}

bool LiteWindow::eventFilter(QObject* watched, QEvent* event)
{
    switch (event->type()) {
    case QEvent::MouseMove: {
        auto* widget = qobject_cast<QWidget*>(watched);
        // Only this window's own widgets: menus and other popups are top level
        // windows of their own and must keep their cursor.
        if (!widget || widget->window() != this || m_resizing || m_dragging)
            break;
        auto* mouse = static_cast<QMouseEvent*>(event);
        const QPoint local = mapFromGlobal(mouse->globalPosition().toPoint());
        updateResizeCursor(rect().contains(local) ? resizeEdgesAt(local) : EdgeNone);
        break;
    }
    case QEvent::Leave:
        if (watched == this)
            updateResizeCursor(EdgeNone);
        break;
    default:
        break;
    }
    return LiteWidget::eventFilter(watched, event);
}

void LiteWindow::beginResize(int edges, const QPoint& global)
{
    m_resizing = true;
    m_resizeEdges = edges;
    m_resizeStartGeometry = geometry();
    m_resizeStartGlobal = global;
    m_resizeSnapTarget = QRect();
}

void LiteWindow::performResize(const QPoint& global)
{
    if (!m_resizing)
        return;

    /*
     * Drag the upper edge to pull the height, and drag the cursor all the way to the top of the screen = vertical maximize (this is the case for ordinary windows):
     * The width and left side remain unchanged, and the height fills the work area. Only the preview is displayed here, and it will be placed when you release the mouse.
     * Drag it back away from the top edge to cancel.
     */
    if (m_resizeEdges == EdgeTop) {
        QScreen* screen = QGuiApplication::screenAt(global);
        if (screen && windowsnap::atTopEdge(global, screen, kSnapDistance)) {
            const QRect available = screen->availableGeometry();
            m_resizeSnapTarget = QRect(m_resizeStartGeometry.x(), available.top(),
                                       m_resizeStartGeometry.width(), available.height());
            if (!m_snapPreview)
                m_snapPreview = new windowsnap::Preview(this);
            m_snapPreview->showFor(m_resizeSnapTarget);
            return;
        }
        if (m_snapPreview)
            m_snapPreview->hideNow();
        m_resizeSnapTarget = QRect();
    }

    const QPoint delta = global - m_resizeStartGlobal;
    QRect rect = m_resizeStartGeometry;
    const int minWidth = minimumWidth();
    const int minHeight = minimumHeight();

    if (m_resizeEdges & EdgeLeft)
        rect.setLeft(qMin(rect.right() - minWidth + 1, rect.left() + delta.x()));
    if (m_resizeEdges & EdgeRight)
        rect.setRight(qMax(rect.left() + minWidth - 1, rect.right() + delta.x()));
    if (m_resizeEdges & EdgeTop)
        rect.setTop(qMin(rect.bottom() - minHeight + 1, rect.top() + delta.y()));
    if (m_resizeEdges & EdgeBottom)
        rect.setBottom(qMax(rect.top() + minHeight - 1, rect.bottom() + delta.y()));

    if (rect != geometry())
        setGeometry(rect);
}

void LiteWindow::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        const int edges = resizeEdgesAt(event->pos());
        if (edges != EdgeNone) {
            beginResize(edges, event->globalPosition().toPoint());
            event->accept();
            return;
        }
        if (titleBarRect().contains(event->pos())) {
            m_dragging = true;
            m_pressGlobal = event->globalPosition().toPoint();
            m_dragOffset = m_pressGlobal - pos();
            m_dragSize = size();
            m_tornOff = false;
            m_snapTarget = QRect();
            event->accept();
            return;
        }
    }
    QWidget::mousePressEvent(event);
}

void LiteWindow::mouseMoveEvent(QMouseEvent* event)
{
    if (m_resizing) {
        performResize(event->globalPosition().toPoint());
        event->accept();
        return;
    }
    if (!m_dragging) {
        updateResizeCursor(resizeEdgesAt(event->pos()));
        QWidget::mouseMoveEvent(event);
        return;
    }

    const QPoint global = event->globalPosition().toPoint();
    if (m_maximized) {
        if (m_tornOff || global.y() - m_pressGlobal.y() <= kTearOffDistance) {
            event->accept();
            return;
        }
        restoreFromMaximized(global);
        m_tornOff = true;
        event->accept();
        return;
    }

    QScreen* screen = QGuiApplication::screenAt(global);
    if (screen && windowsnap::atTopEdge(global, screen, kSnapDistance)) {
        /*
         * During dragging, only a preview of "it will fall here" is displayed, and it is truly maximized when you release the mouse.
         * Do not drag applyMaximized(): Maximizing will rebuild the native window handle and lose this time
         * When dragging and grabbing the mouse, the window will jump away from under the cursor and cannot be dragged back.
         */
        m_snapTarget = windowsnap::maximizeRect(screen);
        if (!m_snapPreview)
            m_snapPreview = new windowsnap::Preview(this);
        m_snapPreview->showFor(m_snapTarget);
        event->accept();
        return;
    }
    if (m_snapPreview)
        m_snapPreview->hideNow();
    m_snapTarget = QRect();

    // Write the position and size together: the system may easily change the size when crossing screens. Here, the size when pressed is displayed in each frame.
    // Also if assert goes back, the window will not "get smaller and smaller".
    const QPoint target = global - m_dragOffset;
    setGeometry(QRect(target, m_dragSize.isValid() ? m_dragSize : size()));
    event->accept();
}

void LiteWindow::mouseReleaseEvent(QMouseEvent* event)
{
    if (m_resizing) {
        m_resizing = false;
        m_resizeEdges = EdgeNone;
        updateResizeCursor(EdgeNone);
        if (m_snapPreview)
            m_snapPreview->hideNow();
        if (m_resizeSnapTarget.isValid()) {
            // Pull the height to the top of the screen: release it to maximize it vertically (the width/left side remains unchanged).
            setGeometry(m_resizeSnapTarget);
            m_resizeSnapTarget = QRect();
        }
        event->accept();
        return;
    }
    if (m_dragging) {
        m_dragging = false;
        if (m_snapPreview)
            m_snapPreview->hideNow();
        if (m_snapTarget.isValid()) {
            // Released at the top edge: this is the moment the window maximizes.
            m_restoreGeometry = geometry();
            applyMaximized(true, m_snapTarget);
            m_snapTarget = QRect();
        }
        event->accept();
        return;
    }
    QWidget::mouseReleaseEvent(event);
}

void LiteWindow::mouseDoubleClickEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton && titleBarRect().contains(event->pos())) {
        setMaximizedFlag(!m_maximized);
        event->accept();
        return;
    }
    QWidget::mouseDoubleClickEvent(event);
}

void LiteWindow::keyPressEvent(QKeyEvent* event)
{
    if (event->key() == Qt::Key_Escape) {
        requestClose();
        event->accept();
        return;
    }
    QWidget::keyPressEvent(event);
}

bool LiteWindow::nativeEvent(const QByteArray& eventType, void* message, qintptr* result)
{
#ifdef Q_OS_WIN
    if (eventType == "windows_generic_MSG") {
        MSG* msg = static_cast<MSG*>(message);
        if (msg->message == WM_NCCALCSIZE && msg->wParam) {
            *result = 0;   // Borderless: the entire window is the client area
            return true;
        }
    }
#endif
    return QWidget::nativeEvent(eventType, message, result);
}
