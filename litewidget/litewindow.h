#ifndef LiteWindow_H
#define LiteWindow_H

/*
 * LiteWindow - An ordinary window, it looks like LiteWidget2 after it is maximized.
 *
 *   +------------------------------------+
 * | title [_] [_] [x] | <- Full width title bar (22px)
 *   +------------------------------------+
 *   |                                    |
 *   |              content               |
 *   |                                    |
 *   +------------------------------------+
 *
 * Division of labor with LiteWidget2:
 * · LiteWidget2 = raised strip + irregular outline, only a "small piece that pops up against other things"
 * Use (control spring layer, wiki rendering window). It has no title text, and the drag area is an irregular handle;
 * · LiteWindow = Real form: full width title bar (with title text), three standard buttons,
 * It can be pulled out from all four sides, and is used for windows such as large image preview, filtering, and logs that "users will always put there."
 *
 * The set visually follows LiteWidget2: outer frame 1px (light gray) + inner frame 4px (striped gray) + body,
 * Rounded corners 2px; When maximized, the rounded corners return to zero and fill the work area.
 *
 * Interaction: title bar drag / double-click to maximize / drag to the top of the screen 8px **Display preview, release to maximize** /
 * Drag down when maximized 24px Restore / Four sides 6px Zoom (minimum 320x160) / Esc Close /
 * Close button hide() + closed().
 *
 * Geometry memory: Same as LiteWidget2, press `geometryKey()` (default class name) to remember during the process
 * The size and position are restored when show (clip to the current screen), and will not be restored when turned off and on again. Don't settle.
 */

#include "litewidget.h"

#include <QSize>
#include <QString>

class QVBoxLayout;
class WindowGlyphButton;

namespace windowsnap {
class Preview;
}

class LiteWindow : public LiteWidget
{
    Q_OBJECT
public:
    explicit LiteWindow(QWidget* parent = nullptr);
    ~LiteWindow() override;

    void setContentWidget(QWidget* widget);
    QWidget* contentWidget() const { return m_content; }
    QVBoxLayout* contentLayout() const;

    QRect titleBarRect() const;
    QRect closeRect() const;
    QRect toggleRect() const;
    QRect minimizeRect() const;

    /**
     * @brief Optional taller title bar and rounder frame.
     *
     * The default stays the shared 22px strip / 2px radius. A window that puts
     * real controls (for example the wiki refresh button) into the title bar
     * can raise the bar and round the frame more strongly without changing
     * every other LiteWindow.
     */
    void setTitleBarHeight(int height);
    int titleBarHeight() const { return m_titleBarHeight; }
    void setCornerRadius(qreal radius);
    qreal cornerRadius() const { return m_cornerRadius; }
    /**
     * @brief A widget shown at the left of the title bar.
     *
     * Ownership passes to the window. The title text starts after it; the rest
     * of the bar stays available for dragging, double-click maximize and the
     * usual snap-to-top gesture.
     */
    void setTitleBarLeadingWidget(QWidget* widget);
    QWidget* titleBarLeadingWidget() const { return m_titleBarLeading; }

    /// The maximized state is maintained by itself and does not read the system state.
    bool isMaximizedFlag() const { return m_maximized; }
    void setMaximizedFlag(bool on);
    /// The rectangle when it was last restored (it is empty if it has not been maximized).
    QRect restoreGeometry() const { return m_restoreGeometry; }

    /**
     * @brief Marks the window as bound to a running task (title bar turns dark green).
     *
     * The windows that drive long jobs (clear file, sync-creator) are the only
     * place a user can see "this is still working" without reading the log. The
     * bar is tinted a muted green while the task runs and goes back to the
     * normal near-black when it ends.
     */
    void setBusy(bool on);
    bool isBusy() const { return m_busy; }

    void setGeometryKey(const QString& key);
    /**
     * @brief The host positions this window itself, on every show.
     *
     * A window whose place is derived from another window (the dataset viewer
     * sits beside the manager) must not be re-centred or restored to its last
     * geometry. With this flag showEvent leaves geometry alone and the host's
     * setGeometry() wins.
     */
    void setGeometryManagedByHost(bool on){ m_geometryManaged=on; }
    bool geometryManagedByHost() const { return m_geometryManaged; }
    QString geometryKey() const;
    bool hasStoredGeometry() const;

    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

    /**
     * @brief Whether showing this window should also take the keyboard focus.
     *
     * Dialogs and prompts must (a window that blocks its owner may not come up
     * behind it); the image preview must not - it is a viewer next to the window
     * the user is working in, and taking focus there sent every arrow key to the
     * preview. Override to return false.
     */
    virtual bool activatesOnShow() const { return true; }

signals:
    void closed();

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;
    void changeEvent(QEvent* event) override;
    bool event(QEvent* event) override;
    void closeEvent(QCloseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    bool nativeEvent(const QByteArray& eventType, void* message, qintptr* result) override;
    /**
     * @brief Keeps the resize cursor in step while the pointer is over a child.
     *
     * Qt sends mouse moves to the widget under the pointer, so the window's own
     * mouseMoveEvent never runs over the content - and the cursor set for an
     * edge stayed there for the whole window (pointing at the centre showed the
     * left-right resize arrow). An application filter sees every move and maps
     * it back into this window.
     */
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    enum ResizeEdge {
        EdgeNone = 0,
        EdgeLeft = 1,
        EdgeRight = 2,
        EdgeTop = 4,
        EdgeBottom = 8
    };

    void layoutChildren();
    void updateChrome();
    void requestClose();
    void applyMaximized(bool on, const QRect& available);
    void restoreFromMaximized(const QPoint& globalCursor);

    /// Outline (right rectangle when maximized, otherwise 2px rounded corners), inset shrinks in according to the vertical distance.
    QPainterPath silhouette(qreal inset) const;

    int resizeEdgesAt(const QPoint& pos) const;
    void updateResizeCursor(int edges);
    void beginResize(int edges, const QPoint& global);
    void performResize(const QPoint& global);

    /// The cursor most recently applied; repeated setCursor() calls are skipped.
    Qt::CursorShape m_resizeCursor = Qt::ArrowCursor;
    /// The application mouse filter is only installed while the window is shown.
    bool m_cursorFilterInstalled = false;

    QWidget* m_content = nullptr;
    WindowGlyphButton* m_closeButton = nullptr;
    WindowGlyphButton* m_toggleButton = nullptr;
    WindowGlyphButton* m_minimizeButton = nullptr;

    bool m_maximized = false;
    QRect m_restoreGeometry;
    bool m_busy = false;
    int m_titleBarHeight;
    qreal m_cornerRadius;
    QWidget* m_titleBarLeading = nullptr;

    bool m_resizing = false;
    int m_resizeEdges = EdgeNone;
    QRect m_resizeStartGeometry;
    QPoint m_resizeStartGlobal;
    /// Drag the height of the edge and when the cursor reaches the top of the screen: release it to the "vertical maximized" rectangle it will land on.
    QRect m_resizeSnapTarget;

    bool m_dragging = false;
    QPoint m_dragOffset;      // When pressed: Cursor - upper left corner of window
    QPoint m_pressGlobal;     // Global coordinates when pressed (to determine the distance of "tear off")
    QSize m_dragSize;         // Dimensions when pressed; rescaled every frame during dragging assert
    bool m_tornOff = false;
    /// Where a top-edge drag would maximize; empty when not snapping.
    QRect m_snapTarget;
    windowsnap::Preview* m_snapPreview = nullptr;

    // Cross-screen DPI protection (same method as LiteWidget2).
    QSize m_stableSize;
    qreal m_stableDpr = 0.0;
    bool m_sizeLocked = false;

    QString m_geometryKey;
    bool m_geometryManaged=false;
};

#endif // LiteWindow_H
