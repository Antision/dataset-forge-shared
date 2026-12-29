#include "DedupImageDisplayWidget.h"
#include "dedupenv.h"

DedupImageDisplayWidget::DedupImageDisplayWidget(QWidget *parent) : QWidget(parent) {
    setAttribute(Qt::WA_OpaquePaintEvent);
    setFocusPolicy(Qt::StrongFocus);
}

quint64 DedupImageDisplayWidget::setPixmap(const QPixmap &pix) {
    bool hadPrevious = !m_pix.isNull();

    // Log the old viewport (so that it can be maintained if the dimensions are consistent or recoverable)
    Viewport prevVp = { m_scale, m_pan };

    m_pix = pix;
    ++m_serial;      // Change picture serial number: The window relies on this to determine "whether the picture I want to wait for has been displayed on the screen."
    // Don't use m_pix.toImage().hasAlphaChannel() - that will convert the entire large image back to QImage.
    // QPixmap::hasAlphaChannel() directly asks the underlying format, which is a constant overhead.
    m_pixHasAlpha = m_pix.hasAlphaChannel();

    // Update fit boundaries, but do not force a reset of m_scale
    adjustScaleToFit();

    if (!hadPrevious) {
        // Loading pictures for the first time: initializing scale/pan to adapt
        m_pan = QPointF(0,0);
        // ensure scale at least min
        m_scale = qBound(m_minScale, m_scale, m_maxScale);
    } else {
        // When there is a previous picture: try to keep the previous viewport
        // But need clamp scale to new min/max
        m_scale = qBound(m_minScale, prevVp.scale, m_maxScale);
        m_pan = prevVp.pan;
        // Prevent the picture from completely running out of the viewport when switching; slightly clamp ensures visibility
        clampViewport();
    }

    update();
    return m_serial;
}

void DedupImageDisplayWidget::setStatusBadge(const QString &text, bool busy) {
    if (m_badgeText == text && m_badgeBusy == busy)
        return;
    m_badgeText = text;
    m_badgeBusy = busy;
    /*
     * Only redraw, do not move m_serial - Partial redrawing of corner markers/highlights must be distinguished from "image change".
     * Otherwise, the window will think that "the picture you are waiting for is already on the screen" and unlock the button in advance.
     */
    update();
}

void DedupImageDisplayWidget::setScanningVisual(bool on) {
    if (m_scanning == on)
        return;
    m_scanning = on;
    /*
     * Don't touch m_serial:. This is just "changing the drawing method", not changing the picture.
     * Changing the serial number will cause the window to misjudge that "the picture you are waiting for is already on the screen."
     */
    update();
}

void DedupImageDisplayWidget::drawScanningOverlay(QPainter &p) const
{
    if (!m_scanning)
        return;

    // Apply a very light warm color to the whole piece: the picture will become "lighter" and can be distinguished from normal colors at a glance
    p.fillRect(rect(), QColor(255, 214, 130, 46));

    // Thick border: Even if the screen itself is black/white, the border will always be visible
    p.setRenderHint(QPainter::Antialiasing, false);
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(QColor(255, 190, 80), 3));
    p.drawRect(rect().adjusted(1, 1, -2, -2));
}

void DedupImageDisplayWidget::preserveViewportFrom(const DedupImageDisplayWidget *other) {
    if(!other) return;
    m_scale = other->m_scale;
    m_pan = other->m_pan;
    update();
}


void DedupImageDisplayWidget::clampViewport() {
    if (m_pix.isNull()) return;

    // Calculate display size
    QSizeF s = QSizeF(m_pix.size()) * m_scale;
    // Current display rectangle
    double left = (width() - s.width()) / 2.0 + m_pan.x();
    double top  = (height() - s.height()) / 2.0 + m_pan.y();

    // We allow the image to move partially out of the viewport, but prevent it from moving completely:
    // Ensure that any side of displayedRect overlaps with the side of widget (at least 1 px)
    QRectF dr(left, top, s.width(), s.height());

    // If the image is completely outside the right/bottom/left/top side, adjust pan back so that the image overlaps the viewport by 1px
    if (dr.right() < 1.0) {
        m_pan.setX(m_pan.x() + (1.0 - dr.right()));
    }
    if (dr.bottom() < 1.0) {
        m_pan.setY(m_pan.y() + (1.0 - dr.bottom()));
    }
    if (dr.left() > (width() - 1.0)) {
        m_pan.setX(m_pan.x() - (dr.left() - (width() - 1.0)));
    }
    if (dr.top() > (height() - 1.0)) {
        m_pan.setY(m_pan.y() - (dr.top() - (height() - 1.0)));
    }

    // Extra clamp: Guaranteed scale is in range
    m_scale = qBound(m_minScale, m_scale, m_maxScale);
}

void DedupImageDisplayWidget::fitToWidget(bool center) {
    if (m_pix.isNull()) return;
    QSize img = m_pix.size();
    if (img.width() <= 0 || img.height() <= 0) return;

    // Calculate adaptation scaling (same logic as adjustScaleToFit, but here we *set* scale)
    double sx = double(width()) / img.width();
    double sy = double(height()) / img.height();
    double target = qMin(sx, sy);

    // Update minScale (for consistency)
    m_minScale = target;

    // Set scale to exactly fit (and clamp)
    m_scale = qBound(m_minScale, target, m_maxScale);

    // Optional: Reset pan to center (default true)
    if (center) {
        m_pan = QPointF(0,0);
    }

    // Prevent the image from completely running out of the viewport (minor adjustment)
    clampViewport();

    update();
}
void DedupImageDisplayWidget::adjustScaleToFit() {
    if (m_pix.isNull()) return;
    QSize img = m_pix.size();
    if (img.width() <= 0 || img.height() <= 0) return;

    double sx = double(width()) / img.width();
    double sy = double(height()) / img.height();
    double newMin = qMin(sx, sy);

    // Do not unconditionally overwrite m_scale - only update m_minScale and clamp current scale
    m_minScale = newMin;
    if (m_scale < m_minScale) m_scale = m_minScale;
    // Do not set m_scale directly to m_minScale (to avoid overriding user scaling)
}


QRectF DedupImageDisplayWidget::displayedRect() const {
    if (m_pix.isNull()) return QRectF();
    QSizeF s = QSizeF(m_pix.size()) * m_scale;
    double x = (width() - s.width()) / 2.0 + m_pan.x();
    double y = (height() - s.height()) / 2.0 + m_pan.y();
    return QRectF(x, y, s.width(), s.height());
}

// helper: Generate and cache the checkerboard pixmap
static QPixmap makeCheckerboardPixmap(int tileSize = 10) {
    static QHash<int, QPixmap> cache;
    if (cache.contains(tileSize)) return cache.value(tileSize);

    int w = tileSize * 2;
    int h = tileSize * 2;
    QPixmap px(w, h);
    px.fill(Qt::transparent);
    QPainter p(&px);
    p.setRenderHint(QPainter::Antialiasing, false);

    QColor light(220, 220, 220);
    QColor dark(160, 160, 160);

    p.fillRect(0, 0, tileSize, tileSize, light);
    p.fillRect(tileSize, tileSize, tileSize, tileSize, light);
    p.fillRect(tileSize, 0, tileSize, tileSize, dark);
    p.fillRect(0, tileSize, tileSize, tileSize, dark);

    p.end();
    cache.insert(tileSize, px);
    return px;
}

void DedupImageDisplayWidget::paintEvent(QPaintEvent *ev) {
    Q_UNUSED(ev);
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, false);

    if (m_pix.isNull()) {
        p.fillRect(rect(), palette().window());
        drawScanningOverlay(p);     // You should be able to see "Scanning" even when there is no picture.
        drawStatusBadge(p);
        emit imagePainted(m_serial);
        return;
    }

    /*
     * Do blit only once - scaling and overlay composition are already in ensureRenderCache()
     * The parameter fingerprint is cached (see the instructions in the header file).
     * When the cache is normal, even a zoom will not occur here, and highlight timer/drag redraw will no longer resample the large image.
     */
    if (!ensureRenderCache()) {
        p.fillRect(rect(), palette().window());
        drawScanningOverlay(p);
        drawStatusBadge(p);
        emit imagePainted(m_serial);
        return;
    }

    p.drawPixmap(0, 0, m_renderCache);

    drawScanningOverlay(p);   // Mask the layer first, and then draw the corner mark on it (make sure the words "Scanning" are clear)
    drawStatusBadge(p);

    emit imagePainted(m_serial);
}

/*
 * Status badge in the lower left corner.
 *
 * Why should it be drawn in the display area instead of just relying on the sidebar/title:
 * · The sidebar is cleared when "switching", and the empty box looks broken, not like "loading";
 * · The title bar is easily ignored, and when the window is maximized, attention is focused on the middle of the picture;
 * · The most important thing is that when "two adjacent pairs of pictures look exactly the same", the picture does not change at all——
 * Users must have a signal that has nothing to do with the image content in order to know whether it is cut or not.
 * Therefore, the number pair is permanently displayed here, and is replaced by highlighted "Switching" during switching.
 */
void DedupImageDisplayWidget::drawStatusBadge(QPainter &p) const
{
    if (m_badgeText.isEmpty())
        return;

    QFont f(appFontFamily());
    f.setPixelSize(13);
    f.setBold(true);
    p.setFont(f);

    const QFontMetrics fm(f);
    const int padX = 10;
    const int padY = 6;
    const int textW = fm.horizontalAdvance(m_badgeText);
    const int textH = fm.height();
    QRect box(12, height() - textH - padY * 2 - 12,
              textW + padX * 2, textH + padY * 2);
    if (box.width() > width() - 24)
        box.setWidth(std::max(60, width() - 24));

    p.setRenderHint(QPainter::Antialiasing, true);
    p.setPen(Qt::NoPen);
    p.setBrush(m_badgeBusy ? QColor(60, 40, 0, 225) : QColor(0, 0, 0, 165));
    p.drawRoundedRect(box, 6, 6);

    p.setPen(m_badgeBusy ? QColor(255, 200, 90) : QColor(215, 215, 215));
    p.drawText(box, Qt::AlignCenter,
               fm.elidedText(m_badgeText, Qt::ElideMiddle, box.width() - padX));
    p.setRenderHint(QPainter::Antialiasing, false);
}


bool DedupImageDisplayWidget::ensureRenderCache() const
{
    const QRectF targetF = displayedRect();
    if (targetF.isEmpty()) return false;

    const QRect target = targetF.toRect();
    const QSize sz = size();
    const qreal dpr = devicePixelRatioF();
    const qint64 pixKey = m_pix.cacheKey();

    /*
     * If the parameter fingerprint hits, there is no need to resynthesize it.
     * Pan/zoom/size/image change/overlay switches will change the fingerprint, so there is no need to
     * Manual failure in setPixmap/setViewport/fitToWidget/resizeEvent is one missing point.
     */
    if (m_renderCacheValid
        && m_rcPixKey == pixKey
        && m_rcSize == sz
        && qFuzzyCompare(m_rcScale + 1.0, m_scale + 1.0)
        && m_rcPan == m_pan
        && qFuzzyCompare(m_rcDpr + 1.0, dpr + 1.0)) {
        return true;
    }

    // The cache is allocated according to the device pixel ratio. It will not be blurred under HiDPI.
    const QSize cacheSize(qCeil(sz.width() * dpr), qCeil(sz.height() * dpr));
    if (m_renderCache.isNull() || m_renderCache.size() != cacheSize) {
        m_renderCache = QPixmap(cacheSize);
    }
    m_renderCache.setDevicePixelRatio(dpr);

    QPainter rp(&m_renderCache);
    rp.setRenderHint(QPainter::Antialiasing, false);
    rp.fillRect(QRect(QPoint(0, 0), sz), palette().window());

    /*
     * Magnifying: nearest-neighbor. Shrinking: smooth.
     *
     * This window is used for pixel peeping - the user judges which image keeps more real
     * detail by zooming into the same region. Bilinear magnification resamples again at every
     * zoom level, so the higher the zoom, the softer both images look and the detail difference
     * between them fades. Nearest-neighbor turns each source pixel into a solid block (like a
     * normal image viewer above 100%), so real pixels stay visible.
     *
     * Only magnification pays this price: fit-to-widget shrinks the canvas, where nearest-neighbor
     * would alias and shimmer, so that direction keeps smooth filtering.
     *
     * The comparison must be in device pixels: multiply by dpr, because at fractional Windows
     * scaling (125%/150%) a logical 1:1 still enlarges on screen.
     */
    const bool magnifying = m_scale * dpr >= 1.0;
    rp.setRenderHint(QPainter::SmoothPixmapTransform, !magnifying);

    if (m_pixHasAlpha) {
        const int tileSize = 10;
        QPixmap checker = makeCheckerboardPixmap(tileSize);
        QBrush brush(checker);
        rp.save();
        rp.setBrushOrigin(target.topLeft());
        rp.fillRect(target, brush);
        rp.restore();
    }

    rp.drawPixmap(target, m_pix);
    rp.end();

    m_rcPixKey      = pixKey;
    m_rcSize        = sz;
    m_rcScale       = m_scale;
    m_rcPan         = m_pan;
    m_rcDpr         = dpr;
    m_renderCacheValid = true;
    return true;
}

void DedupImageDisplayWidget::zoomToScaleAtPoint(double newScale, const QPointF &pos) {
    if (m_pix.isNull()) return;
    // clamp
    newScale = qBound(m_minScale, newScale, m_maxScale);

    // Zoom with pos as focus
    QPointF mpos = pos;
    QPointF before = (mpos - QPointF(width()/2.0, height()/2.0) - m_pan) / m_scale;
    double oldScale = m_scale;
    m_scale = newScale;
    QPointF after = (mpos - QPointF(width()/2.0, height()/2.0) - m_pan) / m_scale;
    m_pan += (after - before) * m_scale;
    update();
}

void DedupImageDisplayWidget::performLargeZoomOrRestoreAt(const QPointF &pos) {
    if (m_pix.isNull()) return;

    if (!m_isLargeZoomed) {
        // Save the current viewport for restoration
        m_prevViewport = { m_scale, m_pan };

        // Target upscaling strategy (put widget to display approximately 256×256 image pixels, or at least 1:1, or currently * 8)
        double byPixelGoalW = double(width()) / 256.0;
        double byPixelGoalH = double(height()) / 256.0;
        double byPixelGoal = qMin(byPixelGoalW, byPixelGoalH); // Either width or height is the target.
        double candidate = qMax(m_scale * 8.0, qMax(1.0, byPixelGoal));
        candidate = qBound(m_minScale, candidate, m_maxScale);
        zoomToScaleAtPoint(candidate, pos);
        m_isLargeZoomed = true;
    } else {
        // Restore a previously saved viewport
        m_scale = qBound(m_minScale, m_prevViewport.scale, m_maxScale);
        m_pan = m_prevViewport.pan;
        m_isLargeZoomed = false;
        update();
    }
}

void DedupImageDisplayWidget::wheelEvent(QWheelEvent *ev) {
    if (m_pix.isNull()) { ev->ignore(); return; }

    // Prioritizes use of real Ctrl key state or external m_ctrlEnabled (compatible)
    bool ctrlActive = m_ctrlPressed || (ev->modifiers() & Qt::ControlModifier);

    if (ctrlActive) {
        // Ctrl The lower roller is used to cut pictures (send delta to the outside)
        int d = ev->angleDelta().y();
        emit wheelScrolled(d);
        return;
    } else {
        // Otherwise the scroll wheel is used for zooming. Improve sensitivity: Use exponential function to adjust according to delta
        double delta = double(ev->angleDelta().y());
        double factor = std::pow(1.003, delta);
        QPointF mpos = ev->position();
        QPointF before = (mpos - QPointF(width()/2.0, height()/2.0) - m_pan) / m_scale;
        double newScale = m_scale * factor;
        newScale = qBound(m_minScale, newScale, m_maxScale);
        m_scale = newScale;
        QPointF after = (mpos - QPointF(width()/2.0, height()/2.0) - m_pan) / m_scale;
        m_pan += (after - before) * m_scale;
        update();
    }
}

void DedupImageDisplayWidget::mousePressEvent(QMouseEvent *ev) {
    if (ev->button() == Qt::LeftButton) {
        m_lastMouse = ev->pos();
        m_dragging = false;
        m_maybeClick = true;
    }
    // Right-click processing at release (distinguish drag/short click)
}

void DedupImageDisplayWidget::mouseMoveEvent(QMouseEvent *ev) {
    // Drag only works when m_ctrlEnabled (external enable) or space/ctrl is pressed
    if(ev->buttons() & Qt::LeftButton){

        bool dragAllowed = !m_ctrlPressed;
        if (dragAllowed) {
            QPoint dp = ev->pos() - m_lastMouse;
            if (!m_dragging) {
                if (std::abs(dp.x()) > 4 || std::abs(dp.y()) > 4) {
                    m_dragging = true;
                    m_maybeClick = false;
                }
            }
            if (m_dragging) {
                m_pan += QPointF(dp);
                m_lastMouse = ev->pos();
                update();
            }
        }
    }
}

void DedupImageDisplayWidget::mouseReleaseEvent(QMouseEvent *ev) {
    if (ev->button() == Qt::LeftButton) {
        if (m_dragging) {
            m_dragging = false;
            m_maybeClick = false;
            return;
        }
        // short click (distance small)
        if (ev->modifiers() & Qt::ControlModifier) {
            emit leftClicked(); // Local operation - recorded as local short switch
        } else {
            emit toggleRequested();
        }
        return;
    } else if (ev->button() == Qt::RightButton) {
        // Right click: perform zoom or restore
        performLargeZoomOrRestoreAt(ev->position());
        // Not automatic emit rightClicked() (if you still need to right-click the signal, add emit)
        return;
    }
}

void DedupImageDisplayWidget::resizeEvent(QResizeEvent *ev) {
    QWidget::resizeEvent(ev);
    adjustScaleToFit();
    // When the control size changes, if it is in the large-zoom state, the proportion is maintained but clamp
    m_scale = qBound(m_minScale, m_scale, m_maxScale);
    update();
}

void DedupImageDisplayWidget::keyPressEvent(QKeyEvent *ev) {
    if (ev->isAutoRepeat()) {
        QWidget::keyPressEvent(ev);
        return;
    }
    if (ev->key() == Qt::Key_Control) {
        m_ctrlPressed = true;
    } else if (ev->key() == Qt::Key_Space) {
        m_spacePressed = true;
        // In order to make space drag more reliable, force acquisition of focus (to avoid keyRelease loss situation)
        if (!hasFocus())
            setFocus(Qt::MouseFocusReason);
        QWidget::keyPressEvent(ev);
    } else {
        QWidget::keyPressEvent(ev);
    }
    update();
}

void DedupImageDisplayWidget::keyReleaseEvent(QKeyEvent *ev) {
    if (ev->isAutoRepeat()) {
        QWidget::keyReleaseEvent(ev);
        return;
    }
    if (ev->key() == Qt::Key_Control) {
        m_ctrlPressed = false;
    } else if (ev->key() == Qt::Key_Space) {
        m_spacePressed = false;
    } else {
        QWidget::keyReleaseEvent(ev);
    }
    update();
}

void DedupImageDisplayWidget::focusOutEvent(QFocusEvent *ev) {
    // If the control loses focus (such as external window interference), clear the key state to avoid "sticky key" problems
    Q_UNUSED(ev);
    m_ctrlPressed = false;
    m_spacePressed = false;
    QWidget::focusOutEvent(ev);
    update();
}
