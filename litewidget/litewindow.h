#ifndef LiteWindow_H
#define LiteWindow_H

/*
 * LiteWindow - 普通窗口,长得就是 LiteWidget2 最大化之后的样子。
 *
 *   +------------------------------------+
 *   | title            [_] [口] [x]      |  <- 整宽标题栏(22px)
 *   +------------------------------------+
 *   |                                    |
 *   |              content               |
 *   |                                    |
 *   +------------------------------------+
 *
 * 和 LiteWidget2 的分工:
 *   · LiteWidget2 = 凸起条 + 不规则轮廓,只给"贴着别的东西弹出的一小块"
 *     用(控件弹层、wiki 渲染窗)。它没有标题文字,拖动区是一条不规则的把手;
 *   · LiteWindow  = 真正的窗体:整宽标题栏(带标题文字)、三颗标准按钮、
 *     四边都能拉,用于大图预览、筛选、日志这类"用户会一直摆在那儿"的窗口。
 *
 * 视觉沿用 LiteWidget2 的那套:外框 1px(浅灰)+ 内框 4px(条灰)+ body,
 * 圆角 2px;最大化时圆角归零、铺满工作区。
 *
 * 交互:标题栏拖动 / 双击最大化 / 拖到屏幕顶 8px 内**显示预览、松开才最大化** /
 * 最大化时下拖 24px 还原 / 四边 6px 缩放(最小 320x160)/ Esc 关闭 /
 * 关闭按钮 hide() + closed()。
 *
 * 几何记忆:和 LiteWidget2 一样,进程内按 `geometryKey()`(默认类名)记住
 * 尺寸和位置,show 时恢复(夹到当前屏幕),关掉重开不会复原。不落盘。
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

    /// 最大化状态由自己维护,不读系统状态。
    bool isMaximizedFlag() const { return m_maximized; }
    void setMaximizedFlag(bool on);
    /// 上一次还原时的矩形(没最大化过就是空的)。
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
     * sits beside the manager) must not be re-centred or put back at the
     * geometry it had last time: showEvent used to do exactly that, so the
     * first placement was overwritten and the window ended up inside the
     * manager, right edges aligned. With this flag showEvent leaves the
     * geometry alone and the host's setGeometry() wins.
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
     * the user is working in, and taking the focus there sent every arrow key to
     * the preview (2026-12-14). Override to return false.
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

    /// 轮廓(最大化时是直角矩形,否则是 2px 圆角),inset 按垂直距离内缩。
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
    /// 拖上边拉高度、光标到达屏幕顶部时:松开后要落到的"竖向最大化"矩形。
    QRect m_resizeSnapTarget;

    bool m_dragging = false;
    QPoint m_dragOffset;      // 按下时:光标 - 窗口左上角
    QPoint m_pressGlobal;     // 按下时的全局坐标(判断"撕下"的距离)
    QSize m_dragSize;         // 按下时的尺寸;拖动期间每帧重新 assert
    bool m_tornOff = false;
    /// Where a top-edge drag would maximize; empty when not snapping.
    QRect m_snapTarget;
    windowsnap::Preview* m_snapPreview = nullptr;

    // 跨屏 DPI 保护(和 LiteWidget2 同一套办法)。
    QSize m_stableSize;
    qreal m_stableDpr = 0.0;
    bool m_sizeLocked = false;

    QString m_geometryKey;
    bool m_geometryManaged=false;
};

#endif // LiteWindow_H
