#ifndef LITEWIDGET_H
#define LITEWIDGET_H

/*
 * LiteWidget - 最简无边框顶层窗口:深灰 1px 边框 + 内容。
 *
 * 没有标题栏、没有圆角、没有关闭按钮、没有拖动把手 —— 显示 / 隐藏 / 关闭全由
 * 管理者决定(hide() 即视为关闭,它自己不会产生"关闭"语义)。它存在的理由是
 * 二级按钮的菜单(SC-02)、重命名对话框(DS-05)、溯源浮窗(MERGE-10)这类
 * "贴在别的东西旁边的一小块内容",不需要 LiteWidget2 那条凸起条。
 *
 * 约定:
 *   · 构造时不 show();尺寸由内容决定,管理者可以显式 resize()/move();
 *   · setContentWidget() 接管所有权,之后再设一次会删掉上一个;
 *   · 默认 Qt::Tool:不出现在任务栏,也不会被主窗口盖住;
 *   · 需要"鼠标穿透的预览态"时用 setNoActivate(true) 或直接设
 *     WA_TransparentForMouseEvents(菜单自己管,这里只提供开关)。
 */

#include <QWidget>

class QVBoxLayout;

/**
 * @brief Puts a window in the middle of its owner (or the screen) once.
 *
 * The first show of an owned window otherwise lands wherever its parent widget
 * happens to sit - a dialog owned by a page at the bottom of the editor column
 * opened at the bottom of the main window. A window the caller moved itself
 * (WA_Moved, e.g. the menus placed at the cursor) is left alone.
 */
void liteCenterOnFirstShow(QWidget* window);

/**
 * @brief Brings `window` to the front, and keeps it there for this event turn.
 *
 * A window that blocks its owner (a message box, a save prompt) is useless if it
 * comes up behind it - and that is what happens when it is raised from inside the
 * click that just activated the owner: Windows finishes activating the owner
 * *after* the handler returns, so a single synchronous raise() loses the race and
 * the dialog stays buried. The raise is therefore repeated once the event loop
 * turns, which is after the activation has settled.
 *
 * Used by LiteWindow::showEvent (every dialog) and by the viewers that have to
 * come forward on *every* double click, when show() is already a no-op.
 *
 * `activate` = false brings the window forward *without* taking the keyboard.
 * The image preview uses it: it is a viewer that appears next to the window the
 * user is working in, and taking the focus there silently moved every arrow key
 * (and Ctrl+C) to the preview until the user clicked back into the main window -
 * reported as "after the image display window is open the tag list arrows stop
 * working" (2026-12-14).
 */
void liteRaiseOnTop(QWidget* window, bool activate = true);

class LiteWidget : public QWidget
{
    Q_OBJECT
public:
    explicit LiteWidget(QWidget* parent = nullptr);
    ~LiteWidget() override;

    /// 接管 widget 的所有权并把它放进 1px 边框里面。
    void setContentWidget(QWidget* widget);
    QWidget* contentWidget() const { return m_content; }
    /// 内容区的布局;内容 widget 还没有布局时自动建一个(无边距)。
    QVBoxLayout* contentLayout() const;

    /// true = 显示时不激活、不接受焦点(菜单预览态用)。
    void setNoActivate(bool on);
    bool noActivate() const { return m_noActivate; }

protected:
    void paintEvent(QPaintEvent* event) override;

    /**
     * @brief 把内容容器从 1px 边框里拿出来交给调用方(不再拥有它)。
     *
     * 派生类要自己摆内容时用(LiteWindow 有标题栏,内容不在边框里)。
     */
    QWidget* takeContentWidget();

private:
    QWidget* m_content = nullptr;
    QVBoxLayout* m_outerLayout = nullptr;
    bool m_noActivate = false;
};

#endif // LITEWIDGET_H
