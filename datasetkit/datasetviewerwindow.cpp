#include "datasetviewerwindow.h"

#include "datasetmultitagpanel.h"

#include "datasetcaptionsource.h"
#include "datasettypes.h"
#include "datasetops.h"
#include "datasetprompt.h"
#include "datasetstyle.h"
#include "imageview.h"
#include "movedialog.h"
#include "recyclebin.h"
#include "renamedialog.h"
#include "saveflash.h"
#include "svgicon.h"
#include "taglistview.h"

#include <QApplication>
#include <QCloseEvent>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QJsonObject>
#include <QLabel>
#include <QMimeData>
#include <QPushButton>
#include <QStackedWidget>
#include <QTextEdit>
#include <QScreen>
#include <QSet>
#include <QShortcut>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

namespace datasetkit {

DatasetViewerWindow::DatasetViewerWindow(QWidget* parent)
    : LiteWindow(parent)
{
    setWindowTitle(QStringLiteral("Dataset viewer"));
    setGeometryKey(QStringLiteral("datasetViewerWindow"));
    // The place is always derived from the browser: showEvent must not restore
    // a remembered geometry over it (that is what made the first open appear
    // inside the manager, right edges aligned).
    setGeometryManagedByHost(true);
    setAcceptDrops(true);
    m_captionSource = new DatasetCaptionSource;
    m_captionSource->setListGoneHandler([this](teTagList* list) {
        if (m_tags)
            m_tags->clear(list);
    });
    buildUi();
}

DatasetViewerWindow::~DatasetViewerWindow()
{
    // The tag view is a QObject child and is deleted after this body; it emits
    // dirtyChanged from its own destructor (clear()), which would reach a
    // half-destroyed viewer. Cut the connections before anything else dies.
    if (m_tags)
        disconnect(m_tags, nullptr, this, nullptr);
    delete m_captionSource;
}

void DatasetViewerWindow::buildUi()
{
    auto* content = new QWidget;
    content->setObjectName(QStringLiteral("datasetBody"));
    auto* root = new QVBoxLayout(content);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    auto* body = new QHBoxLayout;
    body->setContentsMargins(0, 0, 0, 0);
    body->setSpacing(1);

    m_previewStack = new QStackedWidget;
    m_canvas = new ImageViewCanvas;
    m_canvas->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    m_previewStack->addWidget(m_canvas);

    // Caption-only items are text files; they get their own page so a .txt never
    // goes through the image decoder (or the tag editor) at all.
    m_textView = new QTextEdit;
    m_textView->setObjectName(QStringLiteral("datasetTextPreview"));
    m_textView->setReadOnly(true);
    m_textView->setLineWrapMode(QTextEdit::WidgetWidth);
    m_previewStack->addWidget(m_textView);
    body->addWidget(m_previewStack, 1);

    m_tagPanel = new QWidget;
    m_tagPanel->setObjectName(QStringLiteral("datasetTagPanel"));
    m_tagPanel->setAttribute(Qt::WA_StyledBackground, true);
    m_tagPanel->setMinimumWidth(300);
    m_tagPanel->setMaximumWidth(420);
    auto* tagLayout = new QVBoxLayout(m_tagPanel);
    tagLayout->setContentsMargins(8, 8, 8, 8);
    tagLayout->setSpacing(6);

    // Two pages, one place: this image's tags, or the selection's tags. The
    // multi tag list is not a window of its own (see setMultiSelection).
    m_tagStack = new QStackedWidget;
    m_singleTagsPage = new QWidget;
    auto* singleLayout = new QVBoxLayout(m_singleTagsPage);
    singleLayout->setContentsMargins(0, 0, 0, 0);
    singleLayout->setSpacing(6);

    m_tags = new TagListView;
    m_tags->setCaptionSource(m_captionSource);
    m_tags->setEditorHost(&m_decorationHost);
    singleLayout->addWidget(m_tags, 1);

    m_saveButton = new QPushButton(QStringLiteral("Save"));
    m_saveButton->setIcon(svgicon::icon(QStringLiteral(":/common/check.svg"),
                                        QColor(0xd8, 0xd8, 0xd8), QSize(14, 14)));
    m_saveButton->setToolTip(QStringLiteral("Ctrl+S"));
    singleLayout->addWidget(m_saveButton);
    m_tagStack->addWidget(m_singleTagsPage);
    tagLayout->addWidget(m_tagStack, 1);
    body->addWidget(m_tagPanel, 0);

    root->addLayout(body, 1);

    m_buttonBar = new QWidget;
    m_buttonBar->setObjectName(QStringLiteral("datasetButtonBar"));
    m_buttonBar->setAttribute(Qt::WA_StyledBackground, true);
    auto* buttonLayout = new QHBoxLayout(m_buttonBar);
    buttonLayout->setContentsMargins(10, 8, 10, 8);
    buttonLayout->setSpacing(8);
    m_status = new QLabel;
    m_status->setObjectName(QStringLiteral("datasetStatus"));
    buttonLayout->addWidget(m_status, 1);
    // Same glyphs as the browser's context menu: Move and Remove are easy to
    // mix up when both are plain text.
    m_renameButton = new QPushButton(QStringLiteral("Rename…"));
    m_renameButton->setIcon(svgicon::icon(QStringLiteral(":/common/pen-line.svg"),
                                          QColor(0xd8, 0xd8, 0xd8), QSize(14, 14)));
    m_moveButton = new QPushButton(QStringLiteral("Move…"));
    m_moveButton->setIcon(svgicon::icon(QStringLiteral(":/common/folder-input.svg"),
                                        QColor(0xd8, 0xd8, 0xd8), QSize(14, 14)));
    m_removeButton = new QPushButton(QStringLiteral("Remove"));
    m_removeButton->setIcon(svgicon::icon(QStringLiteral(":/common/trash.svg"),
                                          QColor(0xd8, 0xd8, 0xd8), QSize(14, 14)));
    buttonLayout->addWidget(m_renameButton);
    buttonLayout->addWidget(m_moveButton);
    buttonLayout->addWidget(m_removeButton);
    root->addWidget(m_buttonBar);

    QString sheet = uiStyleSheet();
    sheet += QStringLiteral(
        "#datasetTagPanel{background:#161616;border-left:1px solid #333333;}"
        "#datasetTagPanel[saving=\"true\"]{border:1px solid #00d96d;}"
        "#datasetButtonBar{background:#1b1b1b;border-top:1px solid #333333;}"
        "#datasetTextPreview{background:#111111;color:#f0f0f0;border:0;"
        "font-family:Consolas,'Courier New',monospace;font-size:12px;}");
    content->setStyleSheet(sheet);
    setContentWidget(content);

    connect(m_saveButton, &QPushButton::clicked, this, &DatasetViewerWindow::saveCaption);
    connect(m_renameButton, &QPushButton::clicked, this, &DatasetViewerWindow::renameCurrent);
    connect(m_moveButton, &QPushButton::clicked, this, &DatasetViewerWindow::moveCurrent);
    connect(m_removeButton, &QPushButton::clicked, this, &DatasetViewerWindow::removeCurrent);
    connect(m_tags, &TagListView::dirtyChanged, this, [this](bool dirty) {
        updateHeader();
        emit dirtyChanged(dirty);
    });

    connect(m_canvas, &ImageViewCanvas::nextImageRequested, this, [this] { advance(1); });
    connect(m_canvas, &ImageViewCanvas::prevImageRequested, this, [this] { advance(-1); });
    connect(m_canvas, &ImageViewCanvas::imageChanged, this,
            &DatasetViewerWindow::onCanvasImageChanged);

    auto* saveShortcut = new QShortcut(QKeySequence::Save, this);
    saveShortcut->setContext(Qt::WidgetWithChildrenShortcut);
    connect(saveShortcut, &QShortcut::activated, this, &DatasetViewerWindow::saveCaption);

    connect(this, &LiteWindow::closed, this, [this] {
        if (m_inCloseEvent)
            return;
        // The close button hides first and then emits `closed`; a dirty caption
        // has to bring the window back when the user cancels.
        if (!confirmDiscard()) {
            show();
            liteRaiseOnTop(this);
        }
    });

    updateHeader();
    updateButtons();
    resize(900, 680);
}

void DatasetViewerWindow::setOwnerWindow(QWidget* owner)
{
    if (m_ownerWindow == owner)
        return;
    m_ownerWindow = owner;
}

void DatasetViewerWindow::positionNextToOwner()
{
    // Always recompute: the user wants the companion to line up with the
    // browser every time it opens, not only the first time. (Closing and
    // clicking a row, and clicking a row while it is open, both realign.)
    const QWidget* owner = m_ownerWindow ? m_ownerWindow : parentWidget();
    const QRect ownerRect = owner ? owner->frameGeometry() : QRect();
    QScreen* screen = nullptr;
    if (ownerRect.isValid())
        screen = QGuiApplication::screenAt(ownerRect.center());
    if (!screen)
        screen = this->screen();
    if (!screen)
        screen = QGuiApplication::primaryScreen();
    if (!screen)
        return;
    const QRect available = screen->availableGeometry();

    int width = 760;
    int x = available.center().x() - width / 2;
    int height = qMin(720, available.height());
    int y = available.center().y() - height / 2;

    if (ownerRect.isValid()) {
        const int leftSpace = ownerRect.left() - available.left();
        const int rightSpace = available.right() - ownerRect.right();
        const bool useRight = rightSpace >= leftSpace;
        const int space = qMax(0, useRight ? rightSpace : leftSpace);
        height = qMin(ownerRect.height(), available.height());
        y = ownerRect.top();
        /*
         * The viewer belongs BESIDE the manager, not on top of it.
         *
         * The old rule required 480px of free side; a normal 1180px manager on a
         * 1920px screen leaves ~370px on each side, so it took the "drawer"
         * branch and placed the viewer inside the manager, right edges aligned.
         * The user saw the viewer snap inside whenever its edges fell within the
         * manager's own span. 240px is the point where the picture would be gone;
         * only a manager that really covers the screen falls back to a drawer.
         */
        constexpr int kMinSideWidth = 240;
        constexpr int kMaxSideWidth = 1200;
        if (space >= kMinSideWidth) {
            width = qMin(space, kMaxSideWidth);
            x = useRight ? ownerRect.right() + 1 : ownerRect.left() - width;
        } else {
            // No free side (maximized / nearly full-width browser): sit on the
            // right like a drawer. This is the only case that overlaps.
            width = qBound(480, ownerRect.width() * 3 / 5, 960);
            x = useRight ? ownerRect.right() - width + 1 : ownerRect.left();
        }
    }

    QRect target(x, y, width, height);
    const int maxX = qMax(available.left(), available.right() - target.width() + 1);
    const int maxY = qMax(available.top(), available.bottom() - target.height() + 1);
    target.moveLeft(qBound(available.left(), target.left(), maxX));
    target.moveTop(qBound(available.top(), target.top(), maxY));
    setGeometry(target);
}

bool DatasetViewerWindow::openImage(const QString& path, const QStringList& playlist)
{
    if (path.isEmpty() || !QFileInfo::exists(path)) {
        showError(this, QStringLiteral("Open image"),
                  QStringLiteral("The image does not exist anymore:\n%1")
                      .arg(QDir::toNativeSeparators(path)));
        return false;
    }
    if (path.compare(m_currentPath, Qt::CaseInsensitive) == 0
        && m_canvas->currentImagePath().compare(path, Qt::CaseInsensitive) == 0) {
        // Already showing it: a second click should not decode the image again.
        positionNextToOwner();
        show();
        liteRaiseOnTop(this);
        return true;
    }
    if (path.compare(m_currentPath, Qt::CaseInsensitive) != 0 && !confirmDiscard())
        return false;

    m_playlist.clear();
    QSet<QString> seen;
    for (const QString& item : playlist) {
        const QString absolute = QFileInfo(item).absoluteFilePath();
        if (seen.contains(absolute.toCaseFolded()))
            continue;
        seen.insert(absolute.toCaseFolded());
        m_playlist.append(absolute);
    }
    if (!seen.contains(QFileInfo(path).absoluteFilePath().toCaseFolded()))
        m_playlist.append(QFileInfo(path).absoluteFilePath());

    int index = m_playlist.indexOf(QFileInfo(path).absoluteFilePath());
    if (index < 0)
        index = 0;

    positionNextToOwner();
    show();
    liteRaiseOnTop(this);
    m_previewStack->setCurrentWidget(m_canvas);
    m_tagPanel->show();
    m_canvas->setImageList(m_playlist, index);
    return true;
}

bool DatasetViewerWindow::openTextFile(const QString& path, const QStringList& playlist)
{
    if (path.isEmpty() || !QFileInfo::exists(path)
        || !isCaptionExtension(QFileInfo(path).suffix())) {
        showError(this, QStringLiteral("Open text file"),
                  QStringLiteral("The text file does not exist anymore:\n%1")
                      .arg(QDir::toNativeSeparators(path)));
        return false;
    }
    if (path.compare(m_currentPath, Qt::CaseInsensitive) == 0 && showingText()) {
        positionNextToOwner();
        show();
        liteRaiseOnTop(this);
        return true;
    }
    if (!m_currentPath.isEmpty()
        && path.compare(m_currentPath, Qt::CaseInsensitive) != 0
        && !confirmDiscard())
        return false;

    m_playlist.clear();
    QSet<QString> seen;
    for (const QString& item : playlist) {
        const QString absolute = QFileInfo(item).absoluteFilePath();
        if (seen.contains(absolute.toCaseFolded()))
            continue;
        seen.insert(absolute.toCaseFolded());
        m_playlist.append(absolute);
    }
    if (!seen.contains(QFileInfo(path).absoluteFilePath().toCaseFolded()))
        m_playlist.append(QFileInfo(path).absoluteFilePath());
    const int index = m_playlist.indexOf(QFileInfo(path).absoluteFilePath());

    // Keep the canvas list in step: arrow-key navigation also works when a
    // playlist mixes pictures and text files.
    m_canvas->setImageList(m_playlist, index < 0 ? 0 : index);

    positionNextToOwner();
    show();
    liteRaiseOnTop(this);
    showPathAt(index < 0 ? 0 : index);
    return true;
}

bool DatasetViewerWindow::showingText() const
{
    return !m_currentPath.isEmpty()
           && isCaptionExtension(QFileInfo(m_currentPath).suffix());
}

void DatasetViewerWindow::setPlaylist(const QStringList& playlist, const QString& keepPath)
{
    m_playlist.clear();
    QSet<QString> seen;
    for (const QString& item : playlist) {
        const QString absolute = QFileInfo(item).absoluteFilePath();
        if (seen.contains(absolute.toCaseFolded()))
            continue;
        seen.insert(absolute.toCaseFolded());
        m_playlist.append(absolute);
    }
    if (m_playlist.isEmpty()) {
        clear();
        return;
    }
    if (m_playlist.size() == 1 && m_playlist.first().compare(m_currentPath,
                                                             Qt::CaseInsensitive) == 0
        && m_canvas->currentImagePath().compare(m_currentPath,
                                                Qt::CaseInsensitive) == 0) {
        return;                          // nothing changed, do not decode again
    }

    QString target = keepPath;
    if (target.isEmpty() || !seen.contains(QFileInfo(target).absoluteFilePath().toCaseFolded()))
        target = m_playlist.first();
    int index = m_playlist.indexOf(QFileInfo(target).absoluteFilePath());
    if (index < 0)
        index = 0;
    m_canvas->setImageList(m_playlist, index);
    showPathAt(index);
}

void DatasetViewerWindow::showPathAt(int index)
{
    if (index < 0 || index >= m_playlist.size())
        return;
    const QString path = m_playlist.at(index);
    if (isCaptionExtension(QFileInfo(path).suffix())) {
        // A bounded read: a damaged multi-megabyte caption must not hang the UI.
        m_textView->setPlainText(readTextPrefix(path, 512 * 1024));
        m_previewStack->setCurrentWidget(m_textView);
        m_tagPanel->hide();              // no tag column for a text file
        m_tags->closeCaption();
        m_captionSource->clear();
        m_currentPath = path;
        updateHeader();
        updateButtons();
        return;
    }
    m_previewStack->setCurrentWidget(m_canvas);
    m_tagPanel->show();
    m_canvas->setCurrentIndex(index);
}

void DatasetViewerWindow::clear()
{
    m_playlist.clear();
    m_currentPath.clear();
    m_tags->closeCaption();
    m_captionSource->clear();
    m_textView->clear();
    m_previewStack->setCurrentWidget(m_canvas);
    m_tagPanel->show();
    m_canvas->setImageList({});
    updateHeader();
    updateButtons();
}

void DatasetViewerWindow::onCanvasImageChanged(const QString& path)
{
    if (isCaptionExtension(QFileInfo(path).suffix()))
        return;                       // the text page owns this list item
    m_currentPath = path;
    if (path.isEmpty()) {
        m_tags->closeCaption();
    } else if (m_tags->captionImagePath().compare(path, Qt::CaseInsensitive) != 0) {
        m_tags->loadCaption(path);
    }
    updateHeader();
    updateButtons();
}

int DatasetViewerWindow::indexOfCurrent() const
{
    if (m_currentPath.isEmpty())
        return -1;
    const QString key = QFileInfo(m_currentPath).absoluteFilePath().toCaseFolded();
    for (int i = 0; i < m_playlist.size(); ++i)
        if (QFileInfo(m_playlist.at(i)).absoluteFilePath().toCaseFolded() == key)
            return i;
    return -1;
}

void DatasetViewerWindow::advance(int delta)
{
    if (m_playlist.isEmpty() || delta == 0)
        return;
    const int current = indexOfCurrent();
    if (current < 0)
        return;
    const int next = (current + delta + m_playlist.size()) % m_playlist.size();
    if (next == current)
        return;
    if (!confirmDiscard())
        return;
    showPathAt(next);
}

void DatasetViewerWindow::updateHeader()
{
    if (m_currentPath.isEmpty()) {
        m_status->clear();
        setWindowTitle(QStringLiteral("Dataset viewer"));
        return;
    }
    const QFileInfo info(m_currentPath);
    if (showingText()) {
        // No tag column for an orphan caption: the text *is* the whole item.
        setWindowTitle(QStringLiteral("%1 — text").arg(info.fileName()));
        m_status->setText(QStringLiteral("Text file · read-only   ·   %1")
                              .arg(info.absolutePath().section(QLatin1Char('/'), -1)));
        m_status->setToolTip(QDir::toNativeSeparators(m_currentPath));
        return;
    }
    const int tagCount = m_tags->showing_list ? int(m_tags->showing_list->size()) : 0;
    // The LiteWindow title bar carries the file name; a second header bar would
    // be exactly the double title the user rejected.
    setWindowTitle(QStringLiteral("%1%2 — %3 tags")
                       .arg(info.fileName(),
                            m_tags->isDirty() ? QStringLiteral(" *") : QString(),
                            QString::number(tagCount)));
    // The bottom bar is narrow; a full path would be clipped mid-folder. Show
    // the folder name and keep the absolute path in the tooltip.
    m_status->setText((m_tags->isDirty()
                           ? QStringLiteral("Unsaved changes — Ctrl+S to save")
                           : QStringLiteral("Saved"))
                      + QStringLiteral("   ·   ") + info.absolutePath().section('/', -1));
    m_status->setToolTip(QDir::toNativeSeparators(info.absolutePath()));
}

void DatasetViewerWindow::updateButtons()
{
    const bool enabled = hasImage();
    m_saveButton->setEnabled(enabled);
    m_renameButton->setEnabled(enabled);
    m_moveButton->setEnabled(enabled);
    m_removeButton->setEnabled(enabled);
}

bool DatasetViewerWindow::saveCaption()
{
    if (!hasImage() || !m_tags->showing_list)
        return false;
    if (!m_captionSource->save(m_currentPath, *m_tags->showing_list)) {
        showError(this, QStringLiteral("Save caption"),
                  QStringLiteral("Could not write the caption of %1.\n%2")
                      .arg(QFileInfo(m_currentPath).fileName(),
                           m_captionSource->lastError()));
        return false;
    }
    m_tags->markSaved();
    widgets::flashSaved(m_tagPanel);
    updateHeader();
    return true;
}

void DatasetViewerWindow::setMultiSelection(const QStringList& selection,const QStringList& all,
                                           bool allImages)
{
    if(!m_tagStack)
        return;
    if(!allImages&&selection.size()<2){
        m_tagStack->setCurrentWidget(m_singleTagsPage);
        return;
    }
    // A text page hides the tag column; the selection's tag list lives there.
    m_tagPanel->show();
    if(!m_multiPanel){
        m_multiPanel=new DatasetMultiTagPanel;
        m_multiPanel->setObjectName(QStringLiteral("datasetMultiTagPanel"));
        connect(m_multiPanel,&DatasetMultiTagPanel::captionsChanged,this,
                [this](const QStringList& paths){
            reloadCaptions(paths);
            emit captionsChanged(paths);
        });
        m_tagStack->addWidget(m_multiPanel);
    }
    m_multiPanel->load(selection,all,allImages?DatasetMultiTagPanel::AllScope
                                             :DatasetMultiTagPanel::SelectionScope);
    m_tagStack->setCurrentWidget(m_multiPanel);
}

bool DatasetViewerWindow::multiSelectionActive() const
{
    return m_multiPanel&&m_tagStack&&m_tagStack->currentWidget()==m_multiPanel;
}

void DatasetViewerWindow::reloadCaptions(const QStringList& imagePaths)
{
    if (m_currentPath.isEmpty() || m_tags->isDirty())
        return;                       // the editor's unsaved state wins
    for (const QString& path : imagePaths) {
        if (m_currentPath.compare(path, Qt::CaseInsensitive) != 0)
            continue;
        const QString keep = m_currentPath;
        m_tags->closeCaption();
        m_captionSource->drop(keep);
        m_tags->loadCaption(keep);
        updateHeader();
        return;
    }
}

void DatasetViewerWindow::discardEdits()
{
    const QString path = m_currentPath;
    m_tags->closeCaption();
    if (!path.isEmpty()) {
        m_captionSource->drop(path);
        m_tags->loadCaption(path);
    }
    updateHeader();
}

bool DatasetViewerWindow::confirmDiscard()
{
    if (!m_tags->isDirty())
        return true;
    const SaveChoice choice =
        askSaveDiscard(this, hasImage() ? QFileInfo(m_currentPath).fileName()
                                       : QStringLiteral("the caption"));
    switch (choice) {
    case SaveChoice::Save:
        return saveCaption();
    case SaveChoice::Discard:
        discardEdits();
        return true;
    case SaveChoice::Cancel:
        break;
    }
    return false;
}

void DatasetViewerWindow::renameCurrent()
{
    if (!hasImage() || !confirmDiscard())
        return;

    const QString oldPath = m_currentPath;
    RenameDialog dialog(this);
    connect(&dialog, &RenameDialog::autoPasteChanged, this, [this](bool on) {
        m_autoPaste = on;
        emit autoPastePreferenceChanged(on);
    });
    dialog.setup(oldPath,
                 QStringLiteral("The image and its same-name .txt are renamed together."),
                 m_autoPaste,
                 [this, oldPath](const QString& base, const QString& suffix,
                                 QString* error) -> bool {
                     GroupPlan plan = DatasetGroupOps::planRename(
                         m_root.isEmpty() ? QFileInfo(oldPath).absolutePath() : m_root,
                         {oldPath}, base, suffix, ConflictPolicy::Abort, error);
                     if (plan.groups.isEmpty()) {
                         if (error && error->isEmpty())
                             *error = QStringLiteral("Nothing to rename.");
                         return false;
                     }
                     QJsonObject manifest;
                     QString applyError;
                     if (!DatasetGroupOps::apply(plan, &manifest, &applyError)) {
                         if (error)
                             *error = applyError;
                         return false;
                     }
                     const QString newPath = plan.groups.first().targetImage;
                     int index = -1;
                     for (int i = 0; i < m_playlist.size(); ++i) {
                         if (m_playlist.at(i).compare(oldPath, Qt::CaseInsensitive) == 0) {
                             index = i;
                             break;
                         }
                     }
                     if (index >= 0)
                         m_playlist[index] = newPath;
                     m_captionSource->drop(oldPath);
                     m_currentPath = newPath;
                     m_canvas->setImageList(m_playlist, index >= 0 ? index : 0);
                     emit imageRenamed(oldPath, newPath);
                     return true;
                 });
    dialog.run();
}

void DatasetViewerWindow::moveCurrent()
{
    if (!hasImage() || !confirmDiscard())
        return;

    const QString imagePath = m_currentPath;
    MoveDialog dialog(this);
    dialog.setup(m_root.isEmpty() ? QFileInfo(imagePath).absolutePath() : m_root,
                 {imagePath});
    if (dialog.run() && dialog.moved()) {
        emit imageMoved(imagePath);
        if (m_currentPath.compare(imagePath, Qt::CaseInsensitive) == 0
            && !QFileInfo::exists(imagePath)) {
            // No browser listening (or it did not update): do not keep showing a
            // file that is gone, or the next Save would recreate its .txt.
            clear();
        }
    }
}

void DatasetViewerWindow::removeCurrent()
{
    if (!hasImage())
        return;

    const QString imagePath = m_currentPath;
    const QStringList files = DatasetGroupOps::groupFilesForImage(imagePath);
    if (files.isEmpty())
        return;

    const bool recycleAvailable = RecycleBin::isAvailableFor(imagePath);
    const QString detail = m_tags->isDirty()
                               ? QStringLiteral("Unsaved tag changes will be discarded.")
                               : QString();
    const RemovePromptResult prompt = askRemove(this, files, recycleAvailable, detail);
    if (!prompt.accepted)
        return;

    TrashResult result = recycleAvailable ? RecycleBin::trash(files)
                                          : RecycleBin::deletePermanently(files);
    if (!result.ok) {
        showError(this, QStringLiteral("Remove"),
                  result.error.isEmpty()
                      ? QStringLiteral("The files could not be removed.")
                      : result.error);
        return;
    }

    // The files are gone; the in-memory edits have nowhere to go.
    m_tags->markSaved();
    emit imageRemoved(imagePath);
    if (m_currentPath.compare(imagePath, Qt::CaseInsensitive) == 0
        && !QFileInfo::exists(imagePath)) {
        clear();
    }
}

void DatasetViewerWindow::closeEvent(QCloseEvent* event)
{
    m_inCloseEvent = true;
    const bool allow = confirmDiscard();
    m_inCloseEvent = false;
    if (!allow) {
        event->ignore();
        return;
    }
    LiteWindow::closeEvent(event);
}

void DatasetViewerWindow::dragEnterEvent(QDragEnterEvent* event)
{
    if (!event->mimeData()->hasUrls())
        return;
    for (const QUrl& url : event->mimeData()->urls()) {
        if (isImageExtension(QFileInfo(url.toLocalFile()).suffix())) {
            event->acceptProposedAction();
            return;
        }
    }
}

void DatasetViewerWindow::dragMoveEvent(QDragMoveEvent* event)
{
    if (event->mimeData()->hasUrls())
        event->acceptProposedAction();
}

void DatasetViewerWindow::dropEvent(QDropEvent* event)
{
    QStringList images;
    for (const QUrl& url : event->mimeData()->urls()) {
        const QString local = url.toLocalFile();
        if (isImageExtension(QFileInfo(local).suffix()))
            images.append(QFileInfo(local).absoluteFilePath());
    }
    if (images.isEmpty())
        return;
    event->acceptProposedAction();
    m_playlist = images;
    m_previewStack->setCurrentWidget(m_canvas);
    m_tagPanel->show();
    m_canvas->setImageList(m_playlist, 0);
    show();
    liteRaiseOnTop(this);
}

} // namespace datasetkit
