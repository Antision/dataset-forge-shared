#ifndef LOGWIDGET_H
#define LOGWIDGET_H

/*
 * LogWidget - Log window shared by both projects.
 *
 * Shared by two projects: download, deduplication, clear, file and tag_quick_editor both use it, support logs
 * Rating, tones and re-pops.
 *
 * The window itself is LiteWindow (full width title bar + three buttons to minimize/maximize/close,
 * Matches the "always there" positioning of the log window); the content and buttons are below the title bar.
 *
 * Its positioning is always "a subsidiary window of a certain window": owner is given when constructing, when parent - the result is a
 * independent window, but
 * · It will always be pressed on owner and will not be covered by the main interface or other programs;
 * · When owner is hidden/destroyed, it will be hidden/destroyed (no one needs to go to detach);
 * · When Warning/Error is received, show() will return (if the user manually turns it off, it will also return).
 *
 * The color matching is QPlainTextEdit and QTextCharFormat, and the button status is written in designer.
 * QPushButton[class="warning"] / QPushButton[class="error"] attribute selector.
 * Once inside error there will no longer be a spontaneous return to warning - errors are more noteworthy than "warnings".
 * Press OK to clear class properties and return to normal state (you can click repeatedly, disable is not needed).
 *
 * Tones are separated by level (see appaudio::Sound):
 *   Warning -> universfield-warning-notification
 *   Error   -> universfield-error-notification
 * The two sounds are throttled separately. Error will not be swallowed just because Warning has just sounded.
 *
 * The consumer needs `QT += multimedia` and `include(common/common.pri)` in .pro.
 */

#include "litewindow.h"

namespace Ui {
class LogWidget;
}

class LogWidget : public LiteWindow
{
    Q_OBJECT

public:
    /// Log level: Determine the text color, as well as whether to sound a beep and bring the window to the front.
    enum class Level {
        Info,     // general information
        Detail,   // Minor information (skip existing files, try again, etc.)
        Good,     // success
        Warning,  // It can be done but you need to pay attention (the file does not exist on the server, writing to disk failed...)
        Error     // Other failures
    };

    /// OK button status color.
    enum class OkState {
        Normal,
        Warning,
        Error
    };

    explicit LogWidget(QWidget *parent = nullptr);
    ~LogWidget();

    /// Append a line of color log (with timestamp and line break automatically). Any thread can be adjusted.
    void append(const QString &text, Level level = Level::Info);
    void clearLog();

    /// Sets the style state of the OK button; Warning will not overwrite the Error that is already in it.
    void setOkState(OkState state);
    OkState okState() const { return m_okState; }

    /// Title bar text (default "Log"); the download log window of gi uses "Download Log".
    void setTitle(const QString& title);

private slots:
    void on_btn_clear_clicked();
    void on_btn_ok_clicked();

private:
    /// After changing the dynamic attributes, you must unpolish/polish once before the style will be recalculated.
    void applyOkClass(const QString &cls);
    /*
     * The "wake up" process of Warning / Error: sound the beep + bring the window back to the screen + bring it to the front.
     * append may be adjusted by the working thread (various logs sink), so the one that actually does the work must be in
     * Main thread running - the main body is this function, which uses queue connection to deliver itself back when crossing threads.
     */
    Q_INVOKABLE void notifyImportant(Level level);

    Ui::LogWidget *ui;
    OkState m_okState = OkState::Normal;
    /*
     * The timestamp (milliseconds) used for throttling, one copy for each level.
     * When refreshing the screen, the maximum beep time is Warning 3 seconds / Error 1.5 seconds, otherwise the beeps will be continuous;
     * Window "display + bring to front" is not subject to throttling - there is no cost, whereas missing a warning is costly.
     */
    qint64 m_lastWarningMs = 0;
    qint64 m_lastErrorMs = 0;
};

#endif // LOGWIDGET_H
