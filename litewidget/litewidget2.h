#ifndef LITEWIDGET2_H
#define LITEWIDGET2_H

/*
 * LiteWidget2 - Borderless window with rounded corners and raised bar in the upper right corner (common).
 *
 * For the shape, see the strip on the upper right corner of litewidget2geometry.h: strip (handle + close), use on the left
 * The cos^2 curve transitions to the body top edge. Transition area + flat ground is moved according to 0.382 of the window width, the wider the window
 * The longer this section is. Rounded corners only 2px.
 *
 * Three layers of border: outermost light gray 1px → inner ring strip gray 1px → body background color. All drawn with fill difference,
 * No stroke required - the stroke will be spread over two device pixels at 150%/200% zoom, making it look smaller than
 * Other edges are thin.
 *
 * Interaction (LW-04):
 * · Press and hold the handle with the left button (in normal state, from the left end of the transition area to the left side of the close button) to drag the window;
 * Drag to the top of the screen 8px to display the preview, release it to maximize it, continue dragging down 24px and tear it off to restore the original size;
 * · Right-click on the handle to always minimize it (the window will follow when you press and drag, and it will be minimized when you release it);
 * · After maximizing, the raised bar becomes a full-width title bar: the left side can be dragged, and the right side is minimized/restored/
 * Close three buttons (without title text);
 * · The edges of 6px can be scaled: the left and right lower three edges, the bottom two corners, and the top edge (horizontal strip) of body
 * y≈kStripHeight, strip (I do not participate); minimum 320x160. **Not used WS_THICKFRAME**,
 * Do the zooming yourself - the system's borders will make the cross-screen DPI switch repeatedly deduct a circle, and the window will become smaller as you drag it;
 * · The maximized state is maintained by yourself (self-drawn windows do not participate in the system Aero Snap / IsZoomed).
 *
 * Close: Close button / Esc → hide() and emit closed();deleteLater are decided by the administrator.
 */

#include <QRect>
#include <QWidget>

class QVBoxLayout;
class WindowGlyphButton;

namespace windowsnap {
class Preview;
}

class LiteWidget2 : public QWidget
{
    Q_OBJECT
public:
    explicit LiteWidget2(QWidget* parent = nullptr);
    ~LiteWidget2() override;

    /// Take over the ownership of widget and put it inside body (giving up the inner and outer borders and top strip).
    void setContentWidget(QWidget* widget);
    QWidget* contentWidget() const { return m_content; }
    /// The layout of the content area; automatically create one if it does not exist (no borders, no spacing).
    QVBoxLayout* contentLayout() const;

    WindowGlyphButton* closeButton() const { return m_closeButton; }
    WindowGlyphButton* toggleButton() const { return m_toggleButton; }
    WindowGlyphButton* minimizeButton() const { return m_minimizeButton; }

    /// For testing: raised bar, handle, three buttons, rectangle inside the window of body.
    QRect stripRect() const;
    QRect handleRect() const;
    QRect closeRect() const;
    QRect toggleRect() const;
    QRect minimizeRect() const;
    QRect bodyRect() const;

    /// The maximized state is maintained by itself and does not read the system state.
    bool isMaximizedFlag() const { return m_maximized; }
    void setMaximizedFlag(bool on);
    /// The restored rectangle noted when maximized (empty when not maximized).
    QRect restoreGeometry() const { return m_restoreGeometry; }

    /**
     * @brief Marks the window as bound to a running task (strip turns dark green).
     *
     * Same semantics as LiteWindow::setBusy: the green strip is the "this window
     * is still working" cue for task windows (clear file, sync-creator) and goes
     * back to near-black when the task ends.
     */
    void setBusy(bool on);
    bool isBusy() const { return m_busy; }

    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

    /**
     * @brief Remember the size/position of this window when running (only in this process, not dropped).
     *
     * key takes the class name by default; when the same class has several completely different contents (such as colorsWidget
     * Color window / clothing window) are given different key by the caller.
     */
    void setGeometryKey(const QString& key);
    QString geometryKey() const;
    /// Do you have any memorized geometry? (If not, press sizeHint to open it. If so, restore it as last time).
    bool hasStoredGeometry() const;

signals:
    void closed();

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void closeEvent(QCloseEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;
    void changeEvent(QEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;
    bool nativeEvent(const QByteArray& eventType, void* message, qintptr* result) override;

private:
    enum ResizeEdge {
        EdgeNone = 0,
        EdgeLeft = 1,
        EdgeRight = 2,
        EdgeTop = 4,
        EdgeBottom = 8
    };
    int resizeEdgesAt(const QPoint& pos) const;
    void updateResizeCursor(int edges);
    void beginResize(int edges, const QPoint& global);
    void performResize(const QPoint& global);

    /// Last applied shape; the application filter calls update per mouse move.
    Qt::CursorShape m_resizeCursor = Qt::ArrowCursor;
    /// The application mouse filter is only installed while the window is shown.
    bool m_cursorFilterInstalled = false;

    void applyMaximized(bool on, const QRect& available);
    void restoreFromMaximized(const QPoint& globalCursor);
    void applyResizeSnapOnRelease();
    void layoutChildren();
    void updateChrome();
    void requestClose();

    QWidget* m_content = nullptr;
    WindowGlyphButton* m_closeButton = nullptr;
    WindowGlyphButton* m_toggleButton = nullptr;
    WindowGlyphButton* m_minimizeButton = nullptr;

    bool m_maximized = false;
    QRect m_restoreGeometry;
    bool m_busy = false;

    bool m_resizing = false;
    int m_resizeEdges = EdgeNone;
    QRect m_resizeStartGeometry;
    QPoint m_resizeStartGlobal;
    /// When you pull the upper edge to the top of the screen, release it to the "vertically maximized" rectangle it will land on.
    QRect m_resizeSnapTarget;

    bool m_dragging = false;
    Qt::MouseButton m_dragButton = Qt::NoButton;
    QPoint m_dragOffset;      // When pressed: Cursor - upper left corner of window
    QPoint m_pressGlobal;     // Global coordinates when pressed (to determine the distance of "tear off")
    QSize m_dragSize;         // Dimensions when pressed; resizes each time during dragging assert
    bool m_tornOff = false;
    /// Where a top-edge drag would maximize; empty when not snapping.
    QRect m_snapTarget;
    windowsnap::Preview* m_snapPreview = nullptr;

    // Cross-screen DPI protection: Windows/Qt When processing WM_DPICHANGED, the "Bordered Geometry" conversion window will be used
    // The rectangle will lose one circle once it crosses the screen, and finally shrink to the minimum size. Remember here the "logic set by the user"
    // Size", DPI Restore it as soon as it changes.
    QSize m_stableSize;
    QString m_geometryKey;
    qreal m_stableDpr = 0.0;
    bool m_sizeLocked = false;
};

#endif // LITEWIDGET2_H
