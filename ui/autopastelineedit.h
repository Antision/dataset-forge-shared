#ifndef AUTOPASTELINEEDIT_H
#define AUTOPASTELINEEDIT_H

/**
 * @file autopastelineedit.h
 * @brief A QLineEdit that accepts dragged folders and auto-pastes a path.
 *
 * Same gesture as gallery_info's GiDropLineEdit: focusing the field takes a
 * folder path from the clipboard (only when the clipboard really is an existing
 * directory, so copying a tag or a URL cannot wipe the field), and dropping a
 * folder from Explorer writes its path. Header-only: no Q_OBJECT, the optional
 * callback is a std::function, so both programs can include it without moc.
 */

#include <QApplication>
#include <QClipboard>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileInfo>
#include <QFocusEvent>
#include <QLineEdit>
#include <QMimeData>
#include <QUrl>

#include <functional>

class AutoPasteLineEdit : public QLineEdit
{
public:
    /// Path fields paste/clean a folder path; text fields (rename base name) take
    /// the clipboard verbatim and turn a dropped file into its base name.
    enum class InputMode {
        Path,
        Text
    };

    explicit AutoPasteLineEdit(QWidget* parent = nullptr)
        : QLineEdit(parent)
    {
        setAcceptDrops(true);
        setFocusPolicy(Qt::ClickFocus);
        installEventFilter(this);
    }

    void setInputMode(InputMode mode) { m_mode = mode; }
    InputMode inputMode() const { return m_mode; }

    /// Return false to skip auto-paste for this focus-in (e.g. merge mode).
    void setAutoPasteEnabled(std::function<bool()> enabled)
    {
        m_autoPasteEnabled = std::move(enabled);
    }

    /// Called after a folder was pasted or dropped.
    void setPathSink(std::function<void(const QString&)> sink)
    {
        m_pathSink = std::move(sink);
    }

    /// Whether `path` is acceptable for this field; defaults to "is a directory".
    void setPathAcceptor(std::function<bool(const QString&)> acceptor)
    {
        m_acceptor = std::move(acceptor);
    }

protected:
    void dragEnterEvent(QDragEnterEvent* event) override
    {
        if (event->mimeData()->hasUrls())
            event->acceptProposedAction();
        else
            event->ignore();
    }

    void dragMoveEvent(QDragMoveEvent* event) override
    {
        if (event->mimeData()->hasUrls())
            event->acceptProposedAction();
        else
            event->ignore();
    }

    void dropEvent(QDropEvent* event) override
    {
        const QList<QUrl> urls = event->mimeData()->urls();
        if (urls.isEmpty())
            return;
        event->acceptProposedAction();
        const QString path = QDir::fromNativeSeparators(urls.first().toLocalFile());
        if (path.isEmpty())
            return;
        if (m_mode == InputMode::Text) {
            // Dropping a file into a rename field means "use this name".
            const QString base = QFileInfo(path).completeBaseName();
            if (base.isEmpty())
                return;
            setText(base);
            selectAll();
            if (m_pathSink)
                m_pathSink(text());
            return;
        }
        const QString directory = QFileInfo(path).isDir()
                                      ? path
                                      : QFileInfo(path).absolutePath();
        if (!accepts(directory))
            return;
        setText(QDir::cleanPath(directory));
        selectAll();
        if (m_pathSink)
            m_pathSink(text());
    }

    bool eventFilter(QObject* watched, QEvent* event) override
    {
        if (watched != this)
            return QLineEdit::eventFilter(watched, event);
        if (event->type() == QEvent::FocusIn && (!m_autoPasteEnabled || m_autoPasteEnabled())) {
            // DS-06: only focus the user asked for may paste. A programmatic
            // setFocus() (dialog opening, Tab-less focus moves) must not wipe
            // what the field already shows.
            const auto* focusEvent = static_cast<const QFocusEvent*>(event);
            const Qt::FocusReason reason = focusEvent->reason();
            const bool userInitiated = reason == Qt::MouseFocusReason
                                       || reason == Qt::TabFocusReason
                                       || reason == Qt::BacktabFocusReason
                                       || reason == Qt::ShortcutFocusReason;
            if (!userInitiated)
                return QLineEdit::eventFilter(watched, event);

            const QString clip = QApplication::clipboard()->text().trimmed();
            if (!clip.isEmpty() && !clip.contains(QLatin1Char('\n'))) {
                if (m_mode == InputMode::Text) {
                    if (accepts(clip)) {
                        setText(clip);
                        selectAll();
                        if (m_pathSink)
                            m_pathSink(text());
                    }
                } else {
                    const QString path = QDir::fromNativeSeparators(clip);
                    if (accepts(path)) {
                        setText(QDir::cleanPath(path));
                        selectAll();
                        if (m_pathSink)
                            m_pathSink(text());
                    }
                }
            }
        } else if (event->type() == QEvent::FocusOut) {
            deselect();
        }
        return QLineEdit::eventFilter(watched, event);
    }

private:
    bool accepts(const QString& value) const
    {
        if (value.isEmpty())
            return false;
        if (m_acceptor)
            return m_acceptor(value);
        return m_mode == InputMode::Text || QFileInfo(value).isDir();
    }

    InputMode m_mode = InputMode::Path;
    std::function<bool()> m_autoPasteEnabled;
    std::function<void(const QString&)> m_pathSink;
    std::function<bool(const QString&)> m_acceptor;
};

#endif // AUTOPASTELINEEDIT_H
