#ifndef LITEWIDGET_H
#define LITEWIDGET_H

/*
 * LiteWidget - The simplest borderless top-level window: dark gray 1px border + content.
 *
 * No title bar, no rounded corners, no close button, no drag handle - show/hide/close all by yourself
 * The manager decides (hide() is considered closed, it does not generate "closed" semantics by itself). its reason for existence is
 * Secondary button menu (SC-02), rename dialog box (DS-05), traceability floating window (MERGE-10), etc.
 * "A small piece of content posted next to something else" does not need the raised strip of LiteWidget2.
 *
 * Agreement:
 * · The show(); size is not determined by the content when constructing, and the administrator can explicitly resize()/move();
 * · setContentWidget() takes over ownership, and setting it again will delete the previous one;
 * · By default, Qt::Tool: does not appear in the taskbar, nor is it covered by the main window;
 * · When you need "mouse penetration preview state", use setNoActivate (true) or set it directly
 * WA_TransparentForMouseEvents (Manage the menu yourself, only switches are provided here).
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
 * The image preview uses it: it is a viewer beside the active window, and
 * taking focus there would redirect arrow keys and Ctrl+C to the preview until
 * the user clicked back into the main window.
 */
void liteRaiseOnTop(QWidget* window, bool activate = true);

/**
 * @brief Whether Qt considers `window` visible *and* the native window is really shown.
 *
 * Qt's own visibility state and the native window can get out of sync: a
 * frameless LiteWindow closed from the taskbar can keep WA_WState_Visible set
 * while the HWND is hidden. QWidget::show() is a no-op in that state, so a
 * caller that has to bring a window back must detect it and reset the Qt side.
 */
bool liteWindowReallyShown(const QWidget* window);

/**
 * @brief Shows `window` for real and brings it to the front.
 *
 * Unlike a bare show(), this also recovers from the "Qt says visible, native
 * window hidden" state: hide() resets Qt's visibility state first so show()
 * runs the normal show path (ShowWindow + showEvent geometry restore).
 */
void liteShowWindow(QWidget* window, bool activate = true);

class LiteWidget : public QWidget
{
    Q_OBJECT
public:
    explicit LiteWidget(QWidget* parent = nullptr);
    ~LiteWidget() override;

    /// Takes ownership of widget and puts it inside the 1px frame.
    void setContentWidget(QWidget* widget);
    QWidget* contentWidget() const { return m_content; }
    /// The layout of the content area; content widget will automatically create one if there is no layout yet (no borders).
    QVBoxLayout* contentLayout() const;

    /// true = Inactive when displayed, does not accept focus (used in menu preview state).
    void setNoActivate(bool on);
    bool noActivate() const { return m_noActivate; }

protected:
    void paintEvent(QPaintEvent* event) override;

    /**
     * @brief takes the content container out of the 1px bounding box and hands it to the caller (no longer owns it).
     *
     * Use it when the derived class wants to place its own content (LiteWindow has a title bar, but the content is not in the border).
     */
    QWidget* takeContentWidget();

private:
    QWidget* m_content = nullptr;
    QVBoxLayout* m_outerLayout = nullptr;
    bool m_noActivate = false;
};

#endif // LITEWIDGET_H
