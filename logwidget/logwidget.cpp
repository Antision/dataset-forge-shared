#include "logwidget.h"
#include "ui_logwidget.h"

#include "audio.h"

#include <QDateTime>
#include <QPlainTextEdit>
#include <QScrollBar>
#include <QStyle>
#include <QTextCharFormat>
#include <QTextCursor>
#include <QThread>

namespace {

// The text color of each log level (consistent with the warning/error color matching of the button in designer)
QColor levelColor(LogWidget::Level level)
{
    switch (level) {
    case LogWidget::Level::Detail:  return QColor(0x7a, 0x7a, 0x7a);
    case LogWidget::Level::Good:    return QColor(0x7b, 0xd8, 0x8f);
    case LogWidget::Level::Warning: return QColor(0xeb, 0xc7, 0x5e);
    case LogWidget::Level::Error:   return QColor(0xff, 0x77, 0x77);
    case LogWidget::Level::Info:
    default:                          return QColor(0xc8, 0xc8, 0xc8);
    }
}

} // namespace

LogWidget::LogWidget(QWidget *parent)
    : LiteWindow(parent)
    , ui(new Ui::LogWidget)
{
    /*
     * There is a line in the style sheet of .ui: QWidget#LogWidget{...}(Panel background color + inherited to all
     * Text color/font size of the sub-control), press objectName to select "Window itself". setupUi will not change
     * The name of the panel (it is called litewindowContent, uic is only written when the name is empty), this rule
     * So it can never match - the panel background color can only be determined by the default rules of LiteWindow, and
     * color/font-size All properties that need to be cascaded to child controls are lost. First rename the panel.
     */
    contentWidget()->setObjectName(QStringLiteral("LogWidget"));
    // The content is the panel below the title bar of LiteWindow, and the layout of ui is installed on it.
    ui->setupUi(contentWidget());
    // connectSlotsByName of uic is hit on contentWidget, the slot is in this category, and it needs to be reconnected once
    QMetaObject::connectSlotsByName(this);
    setWindowTitle(QStringLiteral("Log"));

    // The log is read-only but retains the ability to select/copy
    ui->textEdit->setReadOnly(true);
    ui->textEdit->setUndoRedoEnabled(false);
    ui->textEdit->setMaximumBlockCount(20000);   // Prevent long-term running from filling up the memory

    setOkState(OkState::Normal);
}

LogWidget::~LogWidget()
{
    delete ui;
}

void LogWidget::setTitle(const QString &title)
{
    setWindowTitle(title);
}

void LogWidget::append(const QString &text, Level level)
{
    QTextCharFormat fmt;
    fmt.setForeground(levelColor(level));

    // The timestamp at the beginning of the line is darker gray to make it easier to distinguish the main text at a glance
    QTextCharFormat stampFmt;
    stampFmt.setForeground(QColor(0x60, 0x60, 0x60));

    QTextCursor cursor(ui->textEdit->document());
    cursor.movePosition(QTextCursor::End);

    cursor.insertText(QStringLiteral("[") + QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"))
                          + QStringLiteral("] "),
                      stampFmt);
    cursor.insertText(text, fmt);
    cursor.insertBlock();

    // Manually scroll to the bottom (QPlainTextEdit will not follow automatically)
    QScrollBar *bar = ui->textEdit->verticalScrollBar();
    bar->setValue(bar->maximum());

    // Warning / Error Should not be missed: OK The button lights up, the beep sounds, and the window is brought to the front.
    // The reason why the light is left on is because "there is an error in one line" will be missed by just reading the text after scrolling, and the user will click on it.
    // Only OK can be seen (setOkState has attribute comparison, repeated settings will not reset polish).
    if (level == Level::Warning || level == Level::Error) {
        setOkState(level == Level::Error ? OkState::Error : OkState::Warning);
        notifyImportant(level);
    }
}

void LogWidget::notifyImportant(Level level)
{
    /*
     * append has a bunch of callers, some of which are running in the log sink (worker thread):
     * Pop-up windows and playing sounds can only be done in the main thread. If you are not in the main thread, you will post yourself back.
     */
    if (QThread::currentThread() != thread()) {
        QMetaObject::invokeMethod(this, [this, level] { notifyImportant(level); },
                                  Qt::QueuedConnection);
        return;
    }

    /*
     * First get the window back on the screen.
     *
     * The user only needs to close the log window with close() (= hide). Only calling raise() has no effect on hidden windows.
     * Restore when minimized here, and re-show out when hidden.
     *
     * Be careful not to use activateWindow(): that will take away the focus of what the user is typing.
     */
    if (isMinimized())
        showNormal();
    else if (!isVisible())
        show();
    raise();

    /*
     * Sound: Use one for each level, each throttling - when the batch fails, Warning, at most once in 3 seconds,
     * Error can be heard at most once every 1.5 seconds, but Error will not be swallowed just because Warning has just sounded.
     */
    const bool isError = (level == Level::Error);
    qint64 &lastMs = isError ? m_lastErrorMs : m_lastWarningMs;
    const qint64 minGapMs = isError ? 1500 : 3000;

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (now - lastMs < minGapMs) return;
    lastMs = now;

    appaudio::playSound(isError ? appaudio::Sound::Error : appaudio::Sound::Warning);
}

void LogWidget::clearLog()
{
    ui->textEdit->clear();
}

void LogWidget::setOkState(OkState state)
{
    // error has the highest priority. Once entered, it will not be pushed out by the subsequent warning.
    if (m_okState == OkState::Error && state == OkState::Warning)
        return;

    m_okState = state;
    switch (state) {
    case OkState::Warning: applyOkClass(QStringLiteral("warning")); break;
    case OkState::Error:   applyOkClass(QStringLiteral("error"));   break;
    case OkState::Normal:
    default:               applyOkClass(QString());                 break;
    }
}

void LogWidget::applyOkClass(const QString &cls)
{
    if (!ui->btn_ok) return;

    const QVariant want = cls.isEmpty() ? QVariant() : QVariant(cls);
    if (ui->btn_ok->property("class") == want) return;

    ui->btn_ok->setProperty("class", want);
    if (QStyle *st = ui->btn_ok->style()) {
        st->unpolish(ui->btn_ok);
        st->polish(ui->btn_ok);
    }
    ui->btn_ok->update();
}

void LogWidget::on_btn_clear_clicked()
{
    clearLog();
}

void LogWidget::on_btn_ok_clicked()
{
    // Just confirm "I saw it", restore the button color to normal, and do not close the window
    setOkState(OkState::Normal);
}
