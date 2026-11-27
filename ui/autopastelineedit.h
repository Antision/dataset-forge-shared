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
#include <QLineEdit>
#include <QMimeData>
#include <QUrl>

#include <functional>

class AutoPasteLineEdit : public QLineEdit
{
public:
    explicit AutoPasteLineEdit(QWidget* parent = nullptr)
        : QLineEdit(parent)
    {
        setAcceptDrops(true);
        setFocusPolicy(Qt::ClickFocus);
        installEventFilter(this);
    }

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
        if (event->type() == QEvent::FocusIn
            && (!m_autoPasteEnabled || m_autoPasteEnabled())) {
            const QString clip = QApplication::clipboard()->text().trimmed();
            if (!clip.isEmpty() && !clip.contains(QLatin1Char('\n'))) {
                const QString path = QDir::fromNativeSeparators(clip);
                if (accepts(path)) {
                    setText(QDir::cleanPath(path));
                    selectAll();
                    if (m_pathSink)
                        m_pathSink(text());
                }
            }
        } else if (event->type() == QEvent::FocusOut) {
            deselect();
        }
        return QLineEdit::eventFilter(watched, event);
    }

private:
    bool accepts(const QString& path) const
    {
        if (path.isEmpty())
            return false;
        if (m_acceptor)
            return m_acceptor(path);
        return QFileInfo(path).isDir();
    }

    std::function<bool()> m_autoPasteEnabled;
    std::function<void(const QString&)> m_pathSink;
    std::function<bool(const QString&)> m_acceptor;
};

#endif // AUTOPASTELINEEDIT_H
