#ifndef DEDUPIMAGEDISPLAYWIDGET_H
#define DEDUPIMAGEDISPLAYWIDGET_H
#include "deduppch.h"

class DedupImageDisplayWidget : public QWidget {
    Q_OBJECT
public:
    explicit DedupImageDisplayWidget(QWidget *parent = nullptr);

    /*
     * Change picture. The return value is the "upper screen serial number" (incremented by itself) of this picture.
     *
     * Why the serial number is needed: The window needs to determine what was drawn last time onDisplayImagePainted
     * It's not the picture I just replaced." It is not enough to just rely on "paint event has happened"——
     * Partial redrawing of the corner mark/highlight will also trigger paintEvent. If you press "paint is on the screen",
     * The button will be unlocked in advance and the "switching" icon will be cleared before the new picture arrives.
     * When changing pictures, the serial number is +1, and the window remembers which number it is waiting for; only when the two sides are aligned, it is considered to be on the screen.
     */
    quint64 setPixmap(const QPixmap &pix);

    /*
     * Status subscript in the lower left corner: empty string = not drawn.
     *
     * When busy=true, use the highlight color ("Switching · pair 12 / 340"), otherwise use the dark color
     * (The permanent display is "pair 12 / 340"). The permanent use is: when two adjacent pictures look exactly the same,
     * Users can't judge whether to cut or not by "whether the screen changes" - just look at the number on the corner mark.
     */
    void setStatusBadge(const QString &text, bool busy = false);

    /*
     * "Scanning" prompt: Apply a layer of translucent warm color to the entire screen + draw a thick border around it.
     *
     * Why not use QSS border: This control is drawn by myself paintEvent with full authority
     * (setAttribute(Qt::WA_OpaquePaintEvent)), border/background in the style sheet
     * It does not work for ordinary QWidget, it must be drawn in paint.
     * The purpose is to allow the user to see at a glance that the window status has changed during the period of "after dragging in the image and comparing it".
     * Don't drag in a new image while scanning.
     */
    void setScanningVisual(bool on);
    bool scanningVisual() const { return m_scanning; }

    quint64 paintedSerial() const { return m_serial; }
    void clearLargeZoomedFlag(){m_isLargeZoomed=false;}
    // preserve scale/pan from other display
    void preserveViewportFrom(const DedupImageDisplayWidget* other);

    struct Viewport { double scale; QPointF pan; };
    Viewport getViewport() const { return { m_scale, m_pan }; }
    void setViewport(const Viewport &v) { m_scale = v.scale; m_pan = v.pan; update(); }
    void fitToWidget(bool center = true);
signals:
    void imagePainted(quint64 serial);   // Parameter = Which number is this frame drawn? pixmap
    void leftClicked();
    void rightClicked();
    void toggleRequested();            // Short click (in dragEnabled mode) -> switch to A/B
    void wheelScrolled(int delta);     // delta >0 forward, <0 backward

protected:
    void paintEvent(QPaintEvent *ev) override;
    void wheelEvent(QWheelEvent *ev) override;
    void mousePressEvent(QMouseEvent *ev) override;
    void mouseMoveEvent(QMouseEvent *ev) override;
    void mouseReleaseEvent(QMouseEvent *ev) override;
    void resizeEvent(QResizeEvent *ev) override;

    // New: Handling keyboard status (Ctrl/Space)
    void keyPressEvent(QKeyEvent *ev) override;
    void keyReleaseEvent(QKeyEvent *ev) override;

    // New: Clean the key state when the control loses focus (prevent keyRelease from being lost)
    void focusOutEvent(QFocusEvent *ev) override;

private:
    QPixmap m_pix;
    bool m_pixHasAlpha = false;      // NEW: Whether the current pixmap contains the alpha channel
    quint64 m_serial = 0;            // Change the picture serial number (see the description of setPixmap)
    QString m_badgeText;             // Status badge in the lower left corner
    bool    m_badgeBusy = false;
    bool    m_scanning = false;      // Scanning (see setScanningVisual)
    double m_scale = 1.0;
    QPointF m_pan{0,0};
    bool m_dragging = false;
    QPoint m_lastMouse;
    bool m_maybeClick=false;

    /*
     * ===== Render cache =====
     *
     * paintEvent directly performs two very expensive operations on the original image (12.6MP actual measurement):
     * 1) drawPixmap smoothly scales the image of 12.6MP to the control size ~7ms;
     *
     * Now pre-synthesize the "zoomed display image" into a pixmap that is the same size as the control,
     * paintEvent There is only one left drawPixmap.
     *
     * For failure determination, you do not need to manually insert invalidation (easy to leak), but compare one when paint
     * Parameter fingerprint: If any parameter changes, it will be resynthesized. Fingerprint comparison itself is a constant overhead.
     */
    mutable QPixmap m_renderCache;
    mutable bool     m_renderCacheValid = false;
    mutable qint64   m_rcPixKey      = 0;
    mutable double   m_rcScale       = 0.0;
    mutable QPointF  m_rcPan;
    mutable QSize    m_rcSize;
    mutable qreal    m_rcDpr         = 1.0;

    /* (Re)synthesize the render cache on demand; return false to indicate that no drawing is currently required */
    bool ensureRenderCache() const;
    /* Status icon in the lower left corner (see the description in .cpp) */
    void drawStatusBadge(QPainter &p) const;
    /* "Scanning" mask + border (see setScanningVisual) */
    void drawScanningOverlay(QPainter &p) const;
    // New: keyboard status (keys press/release may be lost -> also cleaned in focusOutEvent)
    bool m_ctrlPressed = false;
    bool m_spacePressed = false;

    // scale bounds
    double m_minScale = 0.01;
    double m_maxScale = 64.0;

    // Right click to enlarge/restore related
    bool m_isLargeZoomed = false;
    Viewport m_prevViewport{};             // Save the viewport before right-clicking to enlarge for restoration

    void adjustScaleToFit();
    QRectF displayedRect() const;

    // helper for zooming (guarantee zooming with pos as the focus, while doing clamp)
    void zoomToScaleAtPoint(double newScale, const QPointF &pos);

    // Right-click only: a large amount of zoom (at the pos position); if large-zoom has been set, restore saved viewport
    void performLargeZoomOrRestoreAt(const QPointF &pos);
    void clampViewport();

};
#endif // DEDUPIMAGEDISPLAYWIDGET_H
