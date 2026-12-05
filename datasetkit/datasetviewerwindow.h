#ifndef DATASETVIEWERWINDOW_H
#define DATASETVIEWERWINDOW_H

/**
 * @file datasetviewerwindow.h
 * @brief The companion window: big image + tag list (DS-04 / DS-12).
 *
 * It is resident: the close button hides it, the browser closes it when the
 * browser closes. First position is the wider free side of the browser, filling
 * that side and matching its height. Dropping an image anywhere on it shows that
 * image (and its tag list) - there is no separate receive mode.
 *
 * The window never touches a file on its own except through `datasetops` /
 * `recyclebin` (rename, move, remove) and `DatasetCaptionSource` (save), so the
 * "image + same-stem txt" rule is enforced in one place.
 */

#include "litewindow.h"
#include "tagdecorationhost.h"

#include <QStringList>
#include <QVector>

class QLabel;
class QPushButton;
class QStackedWidget;
class QTextEdit;
class TagListView;
class ImageViewCanvas;

namespace datasetkit {

class DatasetCaptionSource;
class DatasetMultiTagPanel;

class DatasetViewerWindow : public LiteWindow
{
    Q_OBJECT
public:
    explicit DatasetViewerWindow(QWidget* parent = nullptr);
    ~DatasetViewerWindow() override;

    /// The window the "wider side" rule is measured against (the browser).
    void setOwnerWindow(QWidget* owner);
    /// Dataset root, where rename/move manifests are written.
    void setRoot(const QString& root) { m_root = root; }
    /// DS-05's "auto paste" check box state; the host persists it.
    void setAutoPastePreference(bool on) { m_autoPaste = on; }
    bool autoPastePreference() const { return m_autoPaste; }

    /**
     * @brief Shows `path` and its playlist.
     *
     * Returns false when the user cancelled an unsaved-changes prompt.
     */
    bool openImage(const QString& path, const QStringList& playlist);
    /// Shows a caption-only .txt in the read-only text page of the preview.
    bool openTextFile(const QString& path, const QStringList& playlist);
    /// True when the preview shows a text file instead of a picture.
    bool showingText() const;
    /// Replaces the playlist after the browser rescanned, keeping `keepPath`.
    void setPlaylist(const QStringList& playlist, const QString& keepPath);
    void clear();

    /// Saves the shown caption. False when the write failed.
    bool saveCaption();
    /// Save / Discard / Cancel for the shown image; true = go ahead.
    bool confirmDiscard();
    /// Re-reads the shown caption when the multi tag panel rewrote it.
    void reloadCaptions(const QStringList& imagePaths);
    /**
     * @brief The tag column shows one image's tags, or the selection's tags.
     *
     * Selecting more than one image switches this window's tag list to the multi
     * tag panel - the same place the tags always are - and selecting one switches
     * back. It is not a window of its own: a second window put the tags the user
     * was editing somewhere else than the image.
     */
    void setMultiSelection(const QStringList& selection, const QStringList& all,
                           bool allImages = false);
    /// True while the tag column shows the selection's tags.
    bool multiSelectionActive() const;
    DatasetMultiTagPanel* multiTagPanel() const { return m_multiPanel; }

    QString currentImagePath() const { return m_currentPath; }
    TagListView* tagView() const { return m_tags; }
    ImageViewCanvas* canvas() const { return m_canvas; }
    /// Test hook: the same path a click on the canvas takes.
    void advanceForTest(int delta) { advance(delta); }

signals:
    /// The shown image was renamed on disk (old path first).
    void imageRenamed(const QString& oldPath, const QString& newPath);
    /// The shown image (and its caption) went to the recycle bin / was deleted.
    void imageRemoved(const QString& path);
    /// The shown image was moved to another folder.
    void imageMoved(const QString& oldPath);
    void dirtyChanged(bool dirty);
    void autoPastePreferenceChanged(bool on);
    /// The multi tag panel rewrote these captions (the browser refreshes them).
    void captionsChanged(const QStringList& imagePaths);

protected:
    void closeEvent(QCloseEvent* event) override;
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dragMoveEvent(QDragMoveEvent* event) override;
    void dropEvent(QDropEvent* event) override;

private:
    void buildUi();
    void positionNextToOwner();
    void onCanvasImageChanged(const QString& path);
    /// Shows `m_playlist[index]` on the right page (image or text).
    void showPathAt(int index);
    void advance(int delta);
    void updateHeader();
    void updateButtons();
    void renameCurrent();
    void moveCurrent();
    void removeCurrent();
    void discardEdits();
    bool hasImage() const { return !m_currentPath.isEmpty() && !showingText(); }
    int indexOfCurrent() const;

    ImageViewCanvas* m_canvas = nullptr;
    /// Image page and read-only text page share the preview area.
    QStackedWidget* m_previewStack = nullptr;
    QTextEdit* m_textView = nullptr;
    TagListView* m_tags = nullptr;
    QWidget* m_tagPanel = nullptr;
    QStackedWidget* m_tagStack = nullptr;
    QWidget* m_singleTagsPage = nullptr;
    DatasetMultiTagPanel* m_multiPanel = nullptr;
    QWidget* m_buttonBar = nullptr;
    QLabel* m_status = nullptr;
    QPushButton* m_saveButton = nullptr;
    QPushButton* m_renameButton = nullptr;
    QPushButton* m_moveButton = nullptr;
    QPushButton* m_removeButton = nullptr;

    DatasetCaptionSource* m_captionSource = nullptr;
    TagDecorationHost m_decorationHost;
    QWidget* m_ownerWindow = nullptr;
    QVector<QString> m_playlist;
    QString m_root;
    QString m_currentPath;
    bool m_autoPaste = true;
    bool m_inCloseEvent = false;
};

} // namespace datasetkit

#endif // DATASETVIEWERWINDOW_H
