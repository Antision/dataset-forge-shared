#include "litewidget2.h"

#include "litewidget.h"             // liteCenterOnFirstShow() (first show geometry)
#include "litewidget2geometry.h"
#include "windowglyphbutton.h"
#include "windowsnap.h"

#include <QApplication>
#include <QCloseEvent>
#include <QGuiApplication>
#include <QHash>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QRegion>
#include <QScreen>
#include <QVBoxLayout>

#ifdef Q_OS_WIN
#include <windows.h>
#include <windowsx.h>
#endif

namespace {
constexpr int kResizeBorder = 6;
constexpr int kSnapDistance = 8;                    // Drag to the top to maximize within +8px
constexpr int kTearOffDistance = 24;                // Drag down 24px and tear off
using litewidget2::kBodyColor;
using litewidget2::kContentInset;
using litewidget2::kOutlineColor;
using litewidget2::kStripColor;

/// In-process window geometry memory (key -> last geometry). Does not drop: Restart the program and return to the recommended size.
QHash<QString, QRect> s_savedGeometry;
} // namespace

LiteWidget2::LiteWidget2(QWidget* parent)
    : QWidget(parent)
{
    setWindowFlags(Qt::Window | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint);
    setAttribute(Qt::WA_TranslucentBackground, true);
    setAttribute(Qt::WA_NoSystemBackground, true);
    setMouseTracking(true);
    setMinimumSize(320, 160);
    setWindowTitle(QStringLiteral("LiteWidget2"));

    m_content = new QWidget(this);
    m_content->setObjectName(QStringLiteral("litewidget2Content"));
    m_content->setAutoFillBackground(false);

    /*
     * Unified background color for content panels (see kPanelColor). The rules are written on the window, press objectName
     * Select the panel: setupUi(contentWidget()) on the consumer side. If you don’t change the name, the panel will be this one by default.
     * Dark; the panel's own stylesheet can still be overridden. Without this rule, the panel will not draw the bottom, and the host's
     * `QWidget{background: rgb(15,31,23)}` will shine through directly.
     */
    setStyleSheet(QStringLiteral(
        "QWidget#litewidget2Content { background-color: rgb(14, 14, 14); }"));

    m_closeButton = new WindowGlyphButton(WindowGlyphButton::Glyph::Close, this);
    m_toggleButton = new WindowGlyphButton(WindowGlyphButton::Glyph::Restore, this);
    m_minimizeButton = new WindowGlyphButton(WindowGlyphButton::Glyph::Minimize, this);
    for (WindowGlyphButton* button : {m_closeButton, m_toggleButton, m_minimizeButton}) {
        button->setFixedSize(litewidget2::kCloseWidth, litewidget2::kStripHeight);
    }
    connect(m_closeButton, &QPushButton::clicked, this, &LiteWidget2::requestClose);
    connect(m_toggleButton, &QPushButton::clicked, this, [this] { setMaximizedFlag(false); });
    connect(m_minimizeButton, &QPushButton::clicked, this, &QWidget::showMinimized);
    // The two that only appear when maximized are hidden in the normal state (only closed in the raised bar).
    m_toggleButton->hide();
    m_minimizeButton->hide();

    // Without WS_THICKFRAME: system borders, the window will be gradually narrowed when switching across screens DPI.
    // Edge scaling is handled by the class itself (see resizeEdgesAt / performResize).
    m_content->installEventFilter(this);
    m_content->setMouseTracking(true);

    resize(480, 320);
    layoutChildren();
}

LiteWidget2::~LiteWidget2() = default;

void LiteWidget2::setContentWidget(QWidget* widget)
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

QVBoxLayout* LiteWidget2::contentLayout() const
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

QRect LiteWidget2::stripRect() const { return litewidget2::stripRect(rect(), m_maximized); }
QRect LiteWidget2::handleRect() const { return litewidget2::handleRect(rect(), m_maximized); }
QRect LiteWidget2::closeRect() const { return litewidget2::closeRect(rect(), m_maximized); }
QRect LiteWidget2::toggleRect() const { return litewidget2::toggleRect(rect(), m_maximized); }
QRect LiteWidget2::minimizeRect() const { return litewidget2::minimizeRect(rect(), m_maximized); }
QRect LiteWidget2::bodyRect() const { return litewidget2::bodyRect(rect()); }

QSize LiteWidget2::sizeHint() const
{
    // Recommended size = the size calculated by the content + the side left by the outline (bar height + two circles of inner frame).
    QSize content;
    if (m_content) {
        if (QLayout* layout = m_content->layout())
            content = layout->sizeHint();
        else
            content = m_content->sizeHint();
    }
    if (!content.isValid() || content.isEmpty())
        return QSize(560, 420);
    return QSize(content.width() + 2 * kContentInset,
                 content.height() + litewidget2::kStripHeight + 2 * kContentInset);
}

QSize LiteWidget2::minimumSizeHint() const
{
    QSize content;
    if (m_content) {
        if (QLayout* layout = m_content->layout())
            content = layout->minimumSize();
        else
            content = m_content->minimumSizeHint();
    }
    if (!content.isValid())
        content = QSize(0, 0);
    return QSize(qMax(320, content.width() + 2 * kContentInset),
                 qMax(160, content.height() + litewidget2::kStripHeight + 2 * kContentInset));
}

void LiteWidget2::setGeometryKey(const QString& key)
{
    m_geometryKey = key;
}

QString LiteWidget2::geometryKey() const
{
    if (!m_geometryKey.isEmpty())
        return m_geometryKey;
    return QString::fromLatin1(metaObject()->className());
}

bool LiteWidget2::hasStoredGeometry() const
{
    return s_savedGeometry.contains(geometryKey());
}

void LiteWidget2::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    // When the child controls of the content panel are moved, the panel's own filters cannot be seen; application-level filters are only visible when
    // Loaded during display (see eventFilter).
    if (!m_cursorFilterInstalled) {
        qApp->installEventFilter(this);
        m_cursorFilterInstalled = true;
    }
    if (m_maximized)
        return;

    QScreen* screen = this->screen();
    if (!screen)
        screen = QGuiApplication::primaryScreen();

    // The lower limit follows the content: when the window is dragged smaller than the content, the rows originally supported by the layout will be stacked
    // Together (the one with multiple lines in the clothing window is the most obvious). The upper limit is the current screen, so that it cannot be opened on small screens.
    QSize minimum = minimumSizeHint();
    if (screen)
        minimum = minimum.boundedTo(screen->availableGeometry().size());
    if (minimum != minimumSize())
        setMinimumSize(minimum);

    const auto it = s_savedGeometry.constFind(geometryKey());
    if (it == s_savedGeometry.constEnd() || !it->isValid()) {
        // First show: centre over the owner instead of letting the system drop
        // the window at its parent widget's origin (see LiteWidget).
        liteCenterOnFirstShow(this);
        return;
    }

    QRect geometry = *it;
    // Press "last screen" to clip: the new window may be moved by the system to another screen where the cursor is, using the current screen
    // The judgment will mistakenly think that this piece of geometry is outside the screen, so it will not be restored at all.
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

void LiteWidget2::hideEvent(QHideEvent* event)
{
    if (m_snapPreview)
        m_snapPreview->hideNow();
    QWidget::hideEvent(event);
    if (m_cursorFilterInstalled) {
        qApp->removeEventFilter(this);
        m_cursorFilterInstalled = false;
    }
    // What is recorded when maximizing/minimizing is not the size adjusted by the user.
    if (m_maximized || isMinimized())
        return;
    if (geometry().isValid())
        s_savedGeometry.insert(geometryKey(), geometry());
}

void LiteWidget2::layoutChildren()
{
    if (m_content) {
        // The top edge should also be free of the inner frame (4px) in the normal state, otherwise the dark bottom of the panel will cover the top frame;
        // When maximized, the title bar is inside the window and does not need to be left.
        const int top = litewidget2::kStripHeight + (m_maximized ? 0 : kContentInset);
        m_content->setGeometry(kContentInset, top,
                               width() - 2 * kContentInset,
                               height() - top - kContentInset);
        // The panel itself will be paved with a dark base (consumer QSS). If not cut, the lower left/lower right will be drawn at right angles.
        // Cover off the rounded corners of body. After two turns of indentation, the inner angle is now a right angle and the radius is 0.
        const QPainterPath clip = litewidget2::contentPath(
            QRectF(QPointF(0, 0), QSizeF(m_content->size())),
            qMax(0.0, qreal(litewidget2::kBodyRadius - kContentInset)));
        m_content->setMask(QRegion(clip.toFillPolygon().toPolygon()));
    }
    if (m_closeButton) {
        m_closeButton->setFixedSize(closeRect().size());
        m_closeButton->setGeometry(closeRect());
    }
    if (m_toggleButton) {
        m_toggleButton->setFixedSize(toggleRect().size());
        m_toggleButton->setGeometry(toggleRect());
    }
    if (m_minimizeButton) {
        m_minimizeButton->setFixedSize(minimizeRect().size());
        m_minimizeButton->setGeometry(minimizeRect());
    }
    if (m_closeButton)
        m_closeButton->raise();
    if (m_toggleButton)
        m_toggleButton->raise();
    if (m_minimizeButton)
        m_minimizeButton->raise();
}

void LiteWidget2::updateChrome()
{
    if (m_toggleButton) {
        m_toggleButton->setGlyph(m_maximized ? WindowGlyphButton::Glyph::Restore
                                             : WindowGlyphButton::Glyph::Maximize);
        m_toggleButton->setVisible(m_maximized);
    }
    if (m_minimizeButton)
        m_minimizeButton->setVisible(m_maximized);
    layoutChildren();
    update();
}

void LiteWidget2::paintEvent(QPaintEvent* event)
{
    Q_UNUSED(event);
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);

    // Three layers of filling: light gray outer frame → striped gray inner frame → body. No need for stroke, so zoom in at 150%/200%
    // The thickness of the four sides is the same (the stroke will be spread over two device pixels, and the upper border will look half as thin).
    const QRectF outer = QRectF(rect());
    // The task is in progress: the inner frame (the circle around the title bar) and the glass layer are changed to dark green.
    const QColor& strip = m_busy ? litewidget2::kStripColorBusy
                                 : litewidget2::kStripColor;

    // The amount of shrinkage is calculated as "perpendicular to the edge", and the cos^2 transition section is as wide as the straight edge.
    painter.fillPath(litewidget2::outlinePath(outer, m_maximized, 0), kOutlineColor);   // 1
    painter.fillPath(litewidget2::outlinePath(outer, m_maximized, litewidget2::kStroke),
                     strip);                                                           // 2
    painter.fillPath(litewidget2::bodyPath(outer, kContentInset, !m_maximized), kBodyColor); // 3

    // 4. Glass title bar: Change the pixels in the top bar (flat + cos² transition) to a translucent color.
    //    Cannot be stacked: alpha is stacked on an already opaque strip of gray. The result is still opaque, but just brightened.
    //    Source only works in the cropping area, so the outer frame of 1px and the inner frame strips on the left and right sides are still opaque.
    painter.save();
    painter.setClipPath(litewidget2::outlinePath(outer, m_maximized, litewidget2::kStroke));
    painter.setClipRect(QRectF(0, 0, outer.width(), litewidget2::kStripHeight),
                        Qt::IntersectClip);
    painter.setCompositionMode(QPainter::CompositionMode_Source);
    painter.fillRect(QRectF(0, 0, outer.width(), litewidget2::kStripHeight),
                     m_busy ? litewidget2::kStripGlassColorBusy
                            : litewidget2::kStripGlassColor);
    painter.restore();

    // 5. The title is drawn directly on the drag area of the raised bar. LiteWidget2 does not have a full-width title bar, so let the host
    //    Put one header yourself and it will become a two-layer title bar (reported by users). Default title "LiteWidget2"
    //    If it is not set by the user, it will not be drawn.
    const QString title = windowTitle();
    if (title.isEmpty() || title == QLatin1String("LiteWidget2"))
        return;
    QRect textRect = litewidget2::handleRect(rect(), m_maximized);
    if (!m_maximized)
        textRect.setLeft(textRect.left() + litewidget2::kSlopeWidth);
    textRect.adjust(8, 0, -6, 0);
    if (textRect.width() < 12)
        return;
    QFont titleFont = font();
    if (titleFont.pointSizeF() > 0.0)
        titleFont.setPointSizeF(qMax(8.0, titleFont.pointSizeF() - 1.5));
    painter.setFont(titleFont);
    painter.setPen(QColor(0xc9, 0xc9, 0xc9));
    const QString elided = painter.fontMetrics().elidedText(
        title, Qt::ElideRight, textRect.width());
    painter.drawText(textRect, Qt::AlignVCenter | Qt::AlignLeft, elided);
}

void LiteWidget2::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    // The "user-set logical size" is only recorded when DPI has not changed. The cross-screen trigger resize will not be
    // Note it in, otherwise the protection value itself will be reduced along with it.
    const qreal dpr = devicePixelRatioF();
    if (!m_sizeLocked && qFuzzyCompare(dpr, m_stableDpr == 0.0 ? dpr : m_stableDpr)) {
        m_stableSize = size();
        m_stableDpr = dpr;
    }
    layoutChildren();
}

void LiteWidget2::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        const int edges = resizeEdgesAt(event->pos());
        if (edges != EdgeNone) {
            beginResize(edges, event->globalPosition().toPoint());
            event->accept();
            return;
        }
    }
    if ((event->button() == Qt::LeftButton || event->button() == Qt::RightButton)
        && handleRect().contains(event->pos())) {
        m_dragging = true;
        m_dragButton = event->button();
        m_pressGlobal = event->globalPosition().toPoint();
        m_dragOffset = m_pressGlobal - pos();
        m_dragSize = size();
        m_tornOff = false;
        m_snapTarget = QRect();
        event->accept();
        return;
    }
    QWidget::mousePressEvent(event);
}

void LiteWidget2::mouseMoveEvent(QMouseEvent* event)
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
        // After maximizing, continue dragging down beyond 24px before "tearing off", otherwise keep maximizing (to avoid hand shake restoration).
        if (m_tornOff || global.y() - m_pressGlobal.y() <= kTearOffDistance) {
            event->accept();
            return;
        }
        restoreFromMaximized(global);
        m_tornOff = true;
        event->accept();
        return;
    }

    QScreen* screen = (m_dragButton == Qt::LeftButton)
                          ? QGuiApplication::screenAt(global)
                          : nullptr;
    if (screen && windowsnap::atTopEdge(global, screen, kSnapDistance)) {
        // Only a preview is given during dragging; it is maximized when released (maximizing during dragging will lose the mouse capture, see LiteWindow).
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

    // When using setGeometry instead of move: across screens, the system may easily change the size. Here, change the size every time.
    // The size when pressed is written back together, and it will never "get smaller as you drag".
    const QPoint target = global - m_dragOffset;
    setGeometry(QRect(target, m_dragSize.isValid() ? m_dragSize : size()));
    event->accept();
}

void LiteWidget2::mouseReleaseEvent(QMouseEvent* event)
{
    if (m_resizing) {
        m_resizing = false;
        m_resizeEdges = EdgeNone;
        updateResizeCursor(EdgeNone);
        applyResizeSnapOnRelease();
        event->accept();
        return;
    }
    if (!m_dragging) {
        QWidget::mouseReleaseEvent(event);
        return;
    }
    m_dragging = false;
    const Qt::MouseButton button = m_dragButton;
    m_dragButton = Qt::NoButton;
    if (m_snapPreview)
        m_snapPreview->hideNow();
    if (button == Qt::LeftButton && m_snapTarget.isValid()) {
        // Release at the top edge: this moment is maximized.
        m_restoreGeometry = geometry();
        applyMaximized(true, m_snapTarget);
    }
    m_snapTarget = QRect();
    // Right-click on the handle: click to minimize, release after dragging to minimize (LW-04).
    if (button == Qt::RightButton)
        showMinimized();
    event->accept();
}

void LiteWidget2::keyPressEvent(QKeyEvent* event)
{
    if (event->key() == Qt::Key_Escape) {
        requestClose();
        event->accept();
        return;
    }
    QWidget::keyPressEvent(event);
}

void LiteWidget2::closeEvent(QCloseEvent* event)
{
    // System paths such as Alt+F4 should also be notified to the administrator, maintaining the same semantics as the close button.
    event->accept();
    emit closed();
}

void LiteWidget2::changeEvent(QEvent* event)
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

void LiteWidget2::requestClose()
{
    hide();
    emit closed();
}

void LiteWidget2::setMaximizedFlag(bool on)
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
        const QRect restored = m_restoreGeometry;
        m_maximized = false;
        if (restored.isValid())
            setGeometry(restored);
        updateChrome();
    }
}

void LiteWidget2::setBusy(bool on)
{
    if (m_busy == on)
        return;
    m_busy = on;
    update();
}

void LiteWidget2::applyMaximized(bool on, const QRect& available)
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

void LiteWidget2::restoreFromMaximized(const QPoint& globalCursor)
{
    QRect restored = m_restoreGeometry;
    if (!restored.isValid())
        restored = QRect(QPoint(0, 0), sizeHint());

    // Keep the cursor in a relative horizontal position in the window so it doesn't jump to the side when you tear it off.
    const qreal relativeX = width() > 0 ? qreal(m_dragOffset.x()) / qreal(width()) : 0.5;
    m_maximized = false;
    setGeometry(restored);
    const int x = globalCursor.x() - qRound(relativeX * restored.width());
    const int y = globalCursor.y() - litewidget2::kStripHeight / 2;
    move(x, y);
    m_dragOffset = globalCursor - pos();
    // After tearing it off, the new size will be used for dragging, and it cannot continue to use the size when it was maximized.
    m_dragSize = size();
    updateChrome();
}

int LiteWidget2::resizeEdgesAt(const QPoint& pos) const
{
    if (m_maximized)
        return EdgeNone;
    const int border = kResizeBorder;
    int edges = EdgeNone;
    if (pos.x() < border)
        edges |= EdgeLeft;
    if (pos.x() >= width() - border)
        edges |= EdgeRight;
    if (pos.y() >= height() - border)
        edges |= EdgeBottom;
    // Only the flat top section of body on the top edge participates; strip (including the transition area) does not participate.
    const int flatTopEnd = width() - litewidget2::tabWidth(width());
    if (pos.y() >= litewidget2::kStripHeight - border
        && pos.y() <= litewidget2::kStripHeight + border
        && pos.x() < flatTopEnd) {
        edges |= EdgeTop;
    }
    return edges;
}

void LiteWidget2::updateResizeCursor(int edges)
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
        return;                     // called per mouse move by the app filter
    m_resizeCursor = shape;
    setCursor(shape);
    if (m_content)
        m_content->setCursor(shape);
}

void LiteWidget2::beginResize(int edges, const QPoint& global)
{
    m_resizing = true;
    m_resizeEdges = edges;
    m_resizeStartGeometry = geometry();
    m_resizeStartGlobal = global;
    m_resizeSnapTarget = QRect();
}

void LiteWidget2::performResize(const QPoint& global)
{
    if (!m_resizing)
        return;

    /*
     * Drag the top edge of body to increase the height and drag it all the way to the top of the screen = vertical maximize (the behavior of a normal window):
     * The width and left side remain unchanged, and the height fills the work area; only the preview is displayed during dragging, and it will be dropped after releasing.
     * Only the pure top edge (excluding left and right corners) is adsorbed, and corner pull-up is an operation to change the width.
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

/*
 * Position after pulling the height to the top of the screen: If the adsorption target is still valid when releasing the mouse, maximize it vertically
 * (The width/left side remains unchanged, and the height fills the work area), and clears the preview.
 */
void LiteWidget2::applyResizeSnapOnRelease()
{
    if (m_snapPreview)
        m_snapPreview->hideNow();
    if (m_resizeSnapTarget.isValid()) {
        setGeometry(m_resizeSnapTarget);
        m_resizeSnapTarget = QRect();
    }
}

bool LiteWidget2::eventFilter(QObject* watched, QEvent* event)
{
    // Application-level filter: When the child control of the content panel is moved, the following section (only see m_content) will not run.
    // The edge cursor will always stop on the last shape. Any child controls belonging to this window are counted here.
    if (watched != m_content) {
        if (event->type() == QEvent::MouseMove) {
            auto* widget = qobject_cast<QWidget*>(watched);
            if (widget && widget->window() == this && !m_resizing && !m_dragging) {
                auto* mouse = static_cast<QMouseEvent*>(event);
                const QPoint local = mapFromGlobal(mouse->globalPosition().toPoint());
                updateResizeCursor(rect().contains(local) ? resizeEdgesAt(local) : EdgeNone);
            }
        } else if (event->type() == QEvent::Leave && watched == this) {
            updateResizeCursor(EdgeNone);
        }
    }
    // The content panel covers the entire window except for the 3px border; the edge 6px's scaled band half falls on
    // on the panel, so the mouse events of the panel must go through here first.
    if (watched == m_content) {
        switch (event->type()) {
        case QEvent::MouseButtonPress: {
            auto* mouse = static_cast<QMouseEvent*>(event);
            if (mouse->button() == Qt::LeftButton) {
                const QPoint pos = m_content->mapTo(this, mouse->position().toPoint());
                const int edges = resizeEdgesAt(pos);
                if (edges != EdgeNone) {
                    beginResize(edges, mouse->globalPosition().toPoint());
                    mouse->accept();
                    return true;
                }
            }
            break;
        }
        case QEvent::MouseMove: {
            auto* mouse = static_cast<QMouseEvent*>(event);
            if (m_resizing) {
                performResize(mouse->globalPosition().toPoint());
                mouse->accept();
                return true;
            }
            const QPoint pos = m_content->mapTo(this, mouse->position().toPoint());
            updateResizeCursor(resizeEdgesAt(pos));
            break;
        }
        case QEvent::MouseButtonRelease: {
            if (m_resizing) {
                m_resizing = false;
                m_resizeEdges = EdgeNone;
                updateResizeCursor(EdgeNone);
                applyResizeSnapOnRelease();
                event->accept();
                return true;
            }
            break;
        }
        default:
            break;
        }
    }
    return QWidget::eventFilter(watched, event);
}

bool LiteWidget2::nativeEvent(const QByteArray& eventType, void* message, qintptr* result)
{
#ifdef Q_OS_WIN
    if (eventType == "windows_generic_MSG") {
        MSG* msg = static_cast<MSG*>(message);
        if (msg->message == WM_NCCALCSIZE && msg->wParam) {
            // Borderless: The entire window is the client area. To maximize it, you can also set geometry by yourself without changing the system status.
            // So there is no need to narrow the work area.
            *result = 0;
            return true;
        }
    }
#endif
    return QWidget::nativeEvent(eventType, message, result);
}
