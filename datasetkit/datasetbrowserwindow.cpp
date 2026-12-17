#include "datasetbrowserwindow.h"

#include "autopastelineedit.h"
#include "datasetgriddelegate.h"
#include "datasetissues.h"

#include "datasetops.h"
#include "datasetprompt.h"
#include "datasetstyle.h"
#include "datasetmultitagpanel.h"
#include "datasetthumbnailcache.h"
#include "datasetviewerwindow.h"
#include "menustyle.h"
#include "movedialog.h"
#include "recyclebin.h"
#include "renamedialog.h"
#include "revealfile.h"
#include "svgicon.h"
#include "taglistview.h"

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QCloseEvent>
#include <QComboBox>
#include <QKeyEvent>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QItemSelectionModel>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QMenu>
#include <QMimeData>
#include <QPushButton>
#include <QScreen>
#include <QSet>
#include <QShortcut>
#include <QSignalBlocker>
#include <QSlider>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>

namespace datasetkit {

namespace {

QToolButton* makeIconButton(const QString& iconPath, const QString& toolTip,
                            bool checkable = false)
{
    auto* button = new QToolButton;
    button->setObjectName(QStringLiteral("datasetIconButton"));
    button->setIcon(svgicon::icon(iconPath, QColor(0xd8, 0xd8, 0xd8), QSize(16, 16)));
    button->setIconSize(QSize(16, 16));
    button->setToolTip(toolTip);
    button->setAutoRaise(true);
    button->setCheckable(checkable);
    button->setCursor(Qt::PointingHandCursor);
    return button;
}

bool pathIsInside(const QString& path, const QString& folder)
{
    const QString p = QDir::cleanPath(path);
    const QString f = QDir::cleanPath(folder);
    return p.compare(f, Qt::CaseInsensitive) == 0
           || p.startsWith(f + QLatin1Char('/'), Qt::CaseInsensitive);
}

} // namespace

DatasetBrowserWindow::DatasetBrowserWindow(QWidget* parent)
    : LiteWindow(parent)
{
    setWindowTitle(QStringLiteral("Dataset manager"));
    setGeometryKey(QStringLiteral("datasetBrowserWindow"));
    setAcceptDrops(true);
    m_model = new DatasetGridModel(this);
    m_thumbs = new DatasetThumbnailCache(this);
    m_model->setThumbnailCache(m_thumbs);
    buildUi();
    resize(1180, 760);
    updateNavigationState();
    updateStatus();
}

DatasetBrowserWindow::~DatasetBrowserWindow()
{
    // The index is a value member and dies before the QObject children (the
    // view and its model). Detach first so nothing can ask a dangling index a
    // question during the view's own destruction.
    if (m_grid)
        m_grid->setModel(nullptr);
    if (m_model) {
        m_model->setThumbnailCache(nullptr);
        m_model->setIndex(nullptr);
    }
}

void DatasetBrowserWindow::buildUi()
{
    auto* content = new QWidget;
    content->setObjectName(QStringLiteral("datasetBody"));
    auto* root = new QVBoxLayout(content);
    root->setContentsMargins(10, 10, 10, 8);
    root->setSpacing(8);

    auto* pathRow = new QHBoxLayout;
    pathRow->setSpacing(6);
    m_upButton = makeIconButton(QStringLiteral(":/common/arrow-up.svg"),
                                QStringLiteral("Go to the parent folder (Esc)\n"
                                               "Enters the non-recursive view"));
    pathRow->addWidget(m_upButton);
    pathRow->addWidget(new QLabel(QStringLiteral("Folder")));
    auto* pathEdit = new AutoPasteLineEdit;
    pathEdit->setPlaceholderText(QStringLiteral("Open a dataset folder (Enter)"));
    m_pathEdit = pathEdit;
    pathRow->addWidget(m_pathEdit, 1);
    // "Open" (the confirm button the path box was missing) and "Browse": both
    // keep their label and get an icon, so the row reads as text buttons.
    m_goButton = new QPushButton(QStringLiteral("Open"));
    m_goButton->setIcon(svgicon::icon(QStringLiteral(":/common/arrow-right.svg"),
                                      QColor(0xe8, 0xe8, 0xe8), QSize(14, 14)));
    m_goButton->setToolTip(QStringLiteral("Open this folder (Enter)"));
    pathRow->addWidget(m_goButton);
    m_browseButton = new QPushButton(QStringLiteral("Browse…"));
    m_browseButton->setIcon(svgicon::icon(QStringLiteral(":/common/folder-open.svg"),
                                          QColor(0xe8, 0xe8, 0xe8), QSize(14, 14)));
    m_browseButton->setToolTip(QStringLiteral("Browse for a folder…"));
    pathRow->addWidget(m_browseButton);
    m_expandButton = makeIconButton(QStringLiteral(":/common/folder-tree.svg"),
                                    QStringLiteral("Show pictures of every subfolder\n"
                                                   "Off: only this folder (subfolders are cards)"),
                                    true);
    m_expandButton->setObjectName(QStringLiteral("datasetToggleButton"));
    m_expandButton->setChecked(true);
    pathRow->addWidget(m_expandButton);
    root->addLayout(pathRow);

    auto* toolsRow = new QHBoxLayout;
    toolsRow->setSpacing(6);
    toolsRow->addWidget(new QLabel(QStringLiteral("Size")));
    m_sizeSlider = new QSlider(Qt::Horizontal);
    m_sizeSlider->setRange(64, 320);
    m_sizeSlider->setSingleStep(8);
    m_sizeSlider->setPageStep(32);
    m_sizeSlider->setValue(128);
    m_sizeSlider->setFixedWidth(150);
    toolsRow->addWidget(m_sizeSlider);
    m_sizeLabel = new QLabel(QStringLiteral("128 px"));
    m_sizeLabel->setMinimumWidth(52);
    toolsRow->addWidget(m_sizeLabel);

    m_filterCombo = new QComboBox;
    m_filterCombo->addItem(QStringLiteral("All images"),
                           int(DatasetGridModel::AllImages));
    m_filterCombo->addItem(QStringLiteral("No caption"),
                           int(DatasetGridModel::NoCaptionFilter));
    m_filterCombo->addItem(QStringLiteral("Has caption"),
                           int(DatasetGridModel::HasCaptionFilter));
    m_filterCombo->addItem(QStringLiteral("Caption only"),
                           int(DatasetGridModel::CaptionOnlyFilter));
    toolsRow->addWidget(m_filterCombo);

    m_sortCombo = new QComboBox;
    m_sortCombo->addItem(QStringLiteral("Name"), int(DatasetGridModel::SortByName));
    m_sortCombo->addItem(QStringLiteral("Size"), int(DatasetGridModel::SortBySize));
    m_sortCombo->addItem(QStringLiteral("Modified"), int(DatasetGridModel::SortByModified));
    toolsRow->addWidget(m_sortCombo);

    m_searchEdit = new QLineEdit;
    m_searchEdit->setPlaceholderText(QStringLiteral("Search name or path"));
    m_searchEdit->setClearButtonEnabled(true);
    m_searchEdit->setMinimumWidth(180);
    toolsRow->addWidget(m_searchEdit, 1);

    m_tagsButton = makeIconButton(QStringLiteral(":/common/tags.svg"),
                                  QStringLiteral("Multi tag list: the union of tags over "
                                                 "the selection (or the whole dataset)"));
    toolsRow->addWidget(m_tagsButton);
    root->addLayout(toolsRow);

    m_grid = new QListView;
    m_grid->setViewMode(QListView::IconMode);
    m_grid->setResizeMode(QListView::Adjust);
    m_grid->setWrapping(true);
    m_grid->setUniformItemSizes(false);
    m_grid->setMovement(QListView::Static);
    m_grid->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_grid->setSelectionBehavior(QAbstractItemView::SelectItems);
    m_grid->setMouseTracking(true);
    m_grid->setSpacing(2);
    m_grid->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_grid->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_grid->setContextMenuPolicy(Qt::CustomContextMenu);
    m_grid->setModel(m_model);
    m_grid->installEventFilter(this);
    m_delegate = new DatasetGridDelegate(m_model, this);
    m_delegate->setThumbnailCache(m_thumbs);
    m_grid->setItemDelegate(m_delegate);
    root->addWidget(m_grid, 1);

    m_status = new QLabel;
    m_status->setObjectName(QStringLiteral("datasetStatus"));
    root->addWidget(m_status);

    content->setStyleSheet(uiStyleSheet());
    setContentWidget(content);

    m_searchTimer = new QTimer(this);
    m_searchTimer->setSingleShot(true);
    m_searchTimer->setInterval(150);

    connect(m_browseButton, &QPushButton::clicked, this, &DatasetBrowserWindow::browseFolder);
    connect(m_goButton, &QPushButton::clicked, this, &DatasetBrowserWindow::openFromEdit);
    connect(m_upButton, &QToolButton::clicked, this, [this] { goUp(); });
    connect(m_pathEdit, &QLineEdit::returnPressed, this, &DatasetBrowserWindow::openFromEdit);
    // The Open button enables/disables with the typed path: without this the
    // button stays grey until something else calls updateNavigationState().
    connect(m_pathEdit, &QLineEdit::textChanged, this,
            [this] { updateNavigationState(); });
    connect(m_expandButton, &QToolButton::toggled, this, [this](bool on) {
        if (on != m_expanded)
            setExpanded(on);
    });
    connect(m_tagsButton, &QToolButton::clicked, this, [this] { showMultiTags(true); });
    connect(m_sizeSlider, &QSlider::valueChanged, this, [this](int value) {
        m_model->setThumbnailSize(value);
        m_sizeLabel->setText(QStringLiteral("%1 px").arg(value));
        if (m_grid)
            m_grid->doItemsLayout();     // item size hints changed
    });
    connect(m_filterCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int index) {
                m_model->setFilter(
                    DatasetGridModel::Filter(m_filterCombo->itemData(index).toInt()));
                updateStatus();
            });
    connect(m_sortCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int index) {
                m_model->setSort(
                    DatasetGridModel::Sort(m_sortCombo->itemData(index).toInt()));
            });
    connect(m_searchEdit, &QLineEdit::textChanged, this, [this] {
        m_searchTimer->start();
    });
    connect(m_searchTimer, &QTimer::timeout, this, [this] {
        m_model->setSearch(m_searchEdit->text());
        updateStatus();
    });
    connect(m_model, &DatasetGridModel::countChanged, this,
            [this](int, int) { updateStatus(); });
    connect(m_grid, &QListView::clicked, this, [this](const QModelIndex& index) {
        if (QApplication::keyboardModifiers() & (Qt::ControlModifier | Qt::ShiftModifier))
            return;
        activateRow(index);
    });
    connect(m_grid, &QListView::doubleClicked, this,
            [this](const QModelIndex& index) {
                // One click already opens the viewer; a double click on an image
                // means "where is this file" instead (the viewer is up anyway).
                if (const DatasetEntry* entry = m_model->entryAt(index.row())) {
                    locateInExplorer(entry->path);
                    return;
                }
                activateRow(index);
            });
    connect(m_grid, &QListView::customContextMenuRequested, this,
            &DatasetBrowserWindow::showContextMenu);
    connect(m_grid->selectionModel(), &QItemSelectionModel::selectionChanged, this,
            [this] { updateSelectionStatus(); });
    connect(this, &LiteWindow::closed, this, [this] {
        if (m_inCloseEvent)
            return;
        // The close button hides first and then emits `closed`; a dirty viewer
        // has to be able to cancel closing the browser.
        if (m_viewer && m_viewer->isVisible()) {
            if (!m_viewer->confirmDiscard()) {
                show();
                liteRaiseOnTop(this);
                return;
            }
            m_viewer->hide();
        }
    });

    // F2 / Delete work on the grid only: a Delete while the search box has the
    // focus must edit text, not delete files.
    // F2 sits on the whole window (not just the grid): clicking an image raises
    // the viewer window and the grid loses focus, so a grid-only F2 was dead
    // exactly when the user had just clicked the picture they want to rename.
    auto* renameShortcut = new QShortcut(QKeySequence(Qt::Key_F2), this);
    renameShortcut->setContext(Qt::WidgetWithChildrenShortcut);
    connect(renameShortcut, &QShortcut::activated, this, [this] {
        const QModelIndex current = m_grid->currentIndex();
        if (!current.isValid())
            return;
        if (const DatasetFolder* folder = m_model->folderAt(current.row()))
            renameFolderEntry(*folder);
        else if (const DatasetEntry* entry = m_model->entryAt(current.row()))
            renameEntry(*entry);
    });
    auto* removeShortcut = new QShortcut(QKeySequence::Delete, m_grid);
    removeShortcut->setContext(Qt::WidgetWithChildrenShortcut);
    connect(removeShortcut, &QShortcut::activated, this,
            &DatasetBrowserWindow::removeSelection);

    // Escape: one level up, in the non-recursive view. A text field keeps its
    // own Escape (closing a completer, reverting an edit), so it is skipped.
    auto* upShortcut = new QShortcut(QKeySequence(Qt::Key_Escape), this);
    upShortcut->setContext(Qt::WindowShortcut);
    connect(upShortcut, &QShortcut::activated, this, [this] {
        if (qobject_cast<QLineEdit*>(QApplication::focusWidget()))
            return;
        goUp();
    });
}

bool DatasetBrowserWindow::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == m_grid && event->type() == QEvent::Resize) {
        // A folder divider is as wide as the viewport, so its size hint has to
        // be recomputed after the view changed width.
        QTimer::singleShot(0, m_grid, [this] {
            if (m_grid)
                m_grid->doItemsLayout();
        });
    }
    if (watched == m_grid && event->type() == QEvent::KeyPress) {
        auto* key = static_cast<QKeyEvent*>(event);
        if (key->matches(QKeySequence::Copy)) {
            copySelectionToClipboard(false);
            return true;
        }
        if (key->matches(QKeySequence::Cut)) {
            copySelectionToClipboard(true);
            return true;
        }
        if (key->matches(QKeySequence::Paste)) {
            pasteClipboard();
            return true;
        }
        if (key->key() == Qt::Key_Delete && key->modifiers() == Qt::NoModifier) {
            removeSelection();
            return true;
        }
        // Arrow keys stay with QListView: its moveCursor() knows about the
        // wrapped icon grid, Shift/Ctrl selection and scrolling.
    }
    return LiteWindow::eventFilter(watched, event);
}

void DatasetBrowserWindow::setPathText(const QString& path)
{
    if (!m_pathEdit)
        return;
    const QSignalBlocker blocker(m_pathEdit);
    m_pathEdit->setText(QDir::toNativeSeparators(path));
    m_pathEdit->setToolTip(QDir::toNativeSeparators(path));
    // The blocker keeps textChanged silent, so refresh the Open button here.
    updateNavigationState();
}

void DatasetBrowserWindow::openFromEdit()
{
    const QString path = QDir::fromNativeSeparators(m_pathEdit->text().trimmed());
    if (!path.isEmpty())
        openDirectory(path, true);
}

void DatasetBrowserWindow::browseFolder()
{
    const QString start = m_index.root().isEmpty() ? QDir::homePath() : m_index.root();
    const QString path = QFileDialog::getExistingDirectory(
        this, QStringLiteral("Open dataset folder"), start);
    if (!path.isEmpty())
        openDirectory(path, true);
}

bool DatasetBrowserWindow::goUp()
{
    if (m_index.root().isEmpty())
        return false;
    QDir dir(m_index.root());
    if (!dir.cdUp())
        return false;
    // Browsing the tree means "show me what is here", not "load every picture
    // below here": the parent always opens non-recursively.
    return openDirectory(dir.absolutePath(), false);
}

void DatasetBrowserWindow::updateNavigationState()
{
    const QString root = m_index.root();
    bool canUp = false;
    if (!root.isEmpty()) {
        QDir dir(root);
        canUp = dir.cdUp();
    }
    if (m_upButton)
        m_upButton->setEnabled(canUp);
    if (m_expandButton) {
        const QSignalBlocker blocker(m_expandButton);
        m_expandButton->setChecked(m_expanded);
        m_expandButton->setEnabled(!root.isEmpty());
    }
    if (m_tagsButton)
        m_tagsButton->setEnabled(m_index.imageCount() > 0);
    if (m_goButton)
        m_goButton->setEnabled(!m_pathEdit->text().trimmed().isEmpty());
}

bool DatasetBrowserWindow::openDirectory(const QString& path, bool expand)
{
    const QString clean = normalizedPath(path);
    const QFileInfo info(clean);
    if (!info.exists() || !info.isDir()) {
        showError(this, QStringLiteral("Open folder"),
                  QStringLiteral("Not a folder:\n%1").arg(QDir::toNativeSeparators(clean)));
        setPathText(m_index.root());
        return false;
    }

    if (clean.compare(m_index.root(), Qt::CaseInsensitive) == 0
        && expand == m_expanded && !m_index.isEmpty()) {
        refresh();
        return true;
    }

    if (m_viewer && m_viewer->isVisible() && !m_viewer->confirmDiscard())
        return false;

    // Scan into a temporary index: a failed scan must not leave the window (and
    // its model) pointing at an index that scan() has already cleared.
    DatasetIndex fresh;
    m_scanning = true;
    QApplication::setOverrideCursor(Qt::WaitCursor);
    QString error;
    const bool ok = fresh.scan(clean, expand, &error);
    QApplication::restoreOverrideCursor();
    m_scanning = false;
    if (!ok) {
        showError(this, QStringLiteral("Open folder"),
                  error.isEmpty() ? QStringLiteral("The folder could not be read.") : error);
        setPathText(m_index.root());
        return false;
    }

    m_index = fresh;
    m_expanded = expand;
    m_viewerKeepHint.clear();
    m_model->setIndex(&m_index);
    if (m_grid)
        m_grid->scrollToTop();
    setPathText(m_index.root());
    setWindowTitle(QStringLiteral("Dataset manager — %1")
                       .arg(QFileInfo(m_index.root()).fileName()));

    if (m_viewer) {
        const QString shown = m_viewer->currentImagePath();
        m_viewer->setRoot(m_index.root());
        if (m_viewer->isVisible() && !shown.isEmpty()
            && m_model->rowForPath(shown) >= 0) {
            syncViewerPlaylist(shown);
        } else {
            // The shown picture is not part of this listing any more (another
            // folder, or the mode hid its subfolder): do not leave a blank
            // viewer hanging around.
            m_viewer->clear();
            m_viewer->hide();
        }
    }

    if (m_viewer) {
        // Another dataset: the multi tag lists belong to files that may not even
        // be on screen any more. Drop them and go back to the single image view.
        m_viewer->setMultiSelection({}, {});
        if (auto* panel = m_viewer->multiTagPanel())
            panel->updateScopes({}, allImagePaths());
    }

    runIssueScan();
    updateNavigationState();
    updateStatus();
    emit directoryOpened(m_index.root());
    return true;
}

void DatasetBrowserWindow::setExpanded(bool on)
{
    if (m_index.root().isEmpty()) {
        m_expanded = on;
        updateNavigationState();
        return;
    }
    if (on == m_expanded)
        return;
    openDirectory(m_index.root(), on);
}

void DatasetBrowserWindow::refresh()
{
    if (m_index.root().isEmpty())
        return;
    const int currentRow = m_grid->currentIndex().isValid()
                               ? m_grid->currentIndex().row()
                               : -1;
    const QString oldPath = m_model->entryAt(currentRow)
                                ? m_model->entryAt(currentRow)->path
                                : (m_model->captionAt(currentRow)
                                       ? m_model->captionAt(currentRow)->path
                                       : QString());
    const int oldRow = firstSelectedRow();

    DatasetIndex fresh;
    m_scanning = true;
    QApplication::setOverrideCursor(Qt::WaitCursor);
    QString error;
    const bool ok = fresh.scan(m_index.root(), m_expanded, &error);
    QApplication::restoreOverrideCursor();
    m_scanning = false;
    if (!ok) {
        showError(this, QStringLiteral("Refresh"),
                  error.isEmpty() ? QStringLiteral("The folder could not be read.") : error);
        return;
    }
    m_index = fresh;
    m_model->setIndex(&m_index);

    QModelIndex restore;
    if (!oldPath.isEmpty())
        restore = m_model->indexForPath(oldPath);
    if (!restore.isValid() && !oldPath.isEmpty())
        restore = m_model->indexForCaption(oldPath);
    if (!restore.isValid() && oldRow >= 0 && oldRow < m_model->rowCount())
        restore = m_model->index(oldRow, 0);
    if (restore.isValid()) {
        m_grid->setCurrentIndex(restore);
        m_grid->scrollTo(restore, QAbstractItemView::EnsureVisible);
    }

    if (m_viewer && m_viewer->isVisible()) {
        QString keep = m_viewerKeepHint;
        if (keep.isEmpty())
            keep = m_viewer->currentImagePath();
        syncViewerPlaylist(keep);
    }
    m_viewerKeepHint.clear();
    if (m_viewer && m_viewer->multiTagPanel())
        m_viewer->multiTagPanel()->updateScopes(selectedImagePaths(), allImagePaths());

    runIssueScan();
    updateNavigationState();
    updateStatus();
}

QStringList DatasetBrowserWindow::visiblePaths() const
{
    QStringList paths;
    paths.reserve(m_model->rowCount());
    for (int row = 0; row < m_model->rowCount(); ++row) {
        if (const DatasetEntry* entry = m_model->entryAt(row))
            paths.append(entry->path);
        else if (const DatasetEntry* caption = m_model->captionAt(row))
            paths.append(caption->path);
    }
    return paths;
}

QStringList DatasetBrowserWindow::selectedImagePaths() const
{
    QStringList paths;
    const QModelIndexList rows = m_grid->selectionModel()->selectedRows();
    for (const QModelIndex& row : rows)
        if (const DatasetEntry* entry = m_model->entryAt(row.row()))
            paths.append(entry->path);
    return paths;
}

QStringList DatasetBrowserWindow::selectedCaptionPaths() const
{
    QStringList paths;
    const QModelIndexList rows = m_grid->selectionModel()->selectedRows();
    for (const QModelIndex& row : rows)
        if (const DatasetEntry* caption = m_model->captionAt(row.row()))
            paths.append(caption->path);
    return paths;
}

QStringList DatasetBrowserWindow::selectedFolderPaths() const
{
    QStringList paths;
    const QModelIndexList rows = m_grid->selectionModel()->selectedRows();
    for (const QModelIndex& row : rows)
        if (const DatasetFolder* folder = m_model->folderAt(row.row()))
            paths.append(folder->path);
    return paths;
}

void DatasetBrowserWindow::flashStatus(const QString& text)
{
    if (!m_status)
        return;
    m_status->setText(m_baseStatus + QStringLiteral(" · ") + text);
    QTimer::singleShot(1800, this, [this] {
        if (m_status && !m_baseStatus.isEmpty())
            m_status->setText(m_baseStatus);
    });
}

void DatasetBrowserWindow::copySelectionToClipboard(bool cut)
{
    const QStringList images = selectedImagePaths();
    const QStringList captions = selectedCaptionPaths();
    const QStringList folders = selectedFolderPaths();
    if (!folders.isEmpty()) {
        showWarning(this, QStringLiteral("Copy"),
                    QStringLiteral("Folders cannot be copied or cut here."));
        return;
    }
    if (images.isEmpty() && captions.isEmpty())
        return;

    QStringList files;
    for (const QString& imagePath : images)
        files.append(DatasetGroupOps::groupFilesForImage(imagePath));
    files.append(captions);
    files.removeDuplicates();
    if (files.isEmpty())
        return;

    m_clipboardImagePaths = images;
    m_clipboardFiles = files;
    m_clipboardCut = cut;

    // The delegate fades every cut image until the cut is pasted or replaced.
    QSet<QString> cutSet;
    if (cut) {
        for (const QString& imagePath : images)
            cutSet.insert(imagePath.toCaseFolded());
    }
    if (m_delegate)
        m_delegate->setCutImages(cutSet);
    if (m_grid)
        m_grid->viewport()->update();

    auto* mime = new QMimeData;
    QList<QUrl> urls;
    urls.reserve(files.size());
    for (const QString& file : files)
        urls.append(QUrl::fromLocalFile(file));
    mime->setUrls(urls);
    mime->setData(QStringLiteral("application/x-dataset-forge-clipboard"),
                  cut ? QByteArrayLiteral("cut") : QByteArrayLiteral("copy"));
    QApplication::clipboard()->setMimeData(mime);
    flashStatus(cut ? QStringLiteral("Cut %1 file(s)").arg(files.size())
                    : QStringLiteral("Copied %1 file(s)").arg(files.size()));
}

QString DatasetBrowserWindow::pasteTargetFolder(QString* error) const
{
    QModelIndexList rows = m_grid->selectionModel()->selectedRows();
    if (rows.isEmpty() && m_grid->currentIndex().isValid())
        rows.append(m_grid->currentIndex());

    QStringList folders;
    QSet<QString> seen;
    for (const QModelIndex& row : rows) {
        QString folder;
        if (const DatasetFolder* folderRow = m_model->folderAt(row.row())) {
            folder = normalizedPath(folderRow->path);
        } else if (const DatasetEntry* entry = m_model->entryAt(row.row())) {
            folder = normalizedPath(QFileInfo(entry->path).absolutePath());
        } else if (const DatasetEntry* caption = m_model->captionAt(row.row())) {
            folder = normalizedPath(QFileInfo(caption->path).absolutePath());
        }
        if (folder.isEmpty())
            continue;
        const QString key = folder.toCaseFolded();
        if (!seen.contains(key)) {
            seen.insert(key);
            folders.append(folder);
        }
    }
    if (folders.size() == 1)
        return folders.first();
    if (error) {
        *error = folders.isEmpty()
                     ? QStringLiteral("Select a row in the destination folder first.")
                     : QStringLiteral("Select files from one folder before pasting.");
    }
    return {};
}

void DatasetBrowserWindow::pasteClipboard()
{
    if (m_index.root().isEmpty())
        return;
    QString targetError;
    const QString target = pasteTargetFolder(&targetError);
    if (target.isEmpty()) {
        if (!targetError.isEmpty())
            showWarning(this, QStringLiteral("Paste"), targetError);
        return;
    }

    const QMimeData* mime = QApplication::clipboard()->mimeData();
    const bool ours = mime
                      && mime->hasFormat(
                          QStringLiteral("application/x-dataset-forge-clipboard"));
    QStringList imagePaths;
    QStringList plainFiles;
    bool cut = false;
    if (ours) {
        imagePaths = m_clipboardImagePaths;
        cut = m_clipboardCut;
        QSet<QString> imageStems;
        for (const QString& imagePath : imagePaths) {
            imageStems.insert(normalizedPath(QFileInfo(imagePath).absolutePath())
                                  .toCaseFolded()
                              + QLatin1Char('\x1f')
                              + stemKeyOf(QFileInfo(imagePath).fileName()));
        }
        for (const QString& file : m_clipboardFiles) {
            if (isImageExtension(QFileInfo(file).suffix()))
                continue;                       // copied with its group
            const QString key = normalizedPath(QFileInfo(file).absolutePath())
                                    .toCaseFolded()
                                + QLatin1Char('\x1f')
                                + stemKeyOf(QFileInfo(file).fileName());
            if (!imageStems.contains(key))
                plainFiles.append(file);
        }
    } else if (mime && mime->hasUrls()) {
        QStringList urlPaths;
        for (const QUrl& url : mime->urls()) {
            if (!url.isLocalFile())
                continue;
            const QFileInfo info(url.toLocalFile());
            if (info.isDir()) {
                showWarning(this, QStringLiteral("Paste"),
                            QStringLiteral("Folders cannot be pasted here."));
                return;
            }
            urlPaths.append(info.absoluteFilePath());
        }
        QStringList captionPaths;
        for (const QString& path : urlPaths) {
            const QString suffix = QFileInfo(path).suffix();
            if (isImageExtension(suffix))
                imagePaths.append(path);
            else if (isCaptionExtension(suffix))
                captionPaths.append(path);
            else
                plainFiles.append(path);
        }
        // A caption that belongs to one of the copied images travels with its
        // group; copying it again would create a stray `_1.txt`.
        QSet<QString> imageStems;
        for (const QString& imagePath : imagePaths) {
            imageStems.insert(normalizedPath(QFileInfo(imagePath).absolutePath())
                                  .toCaseFolded()
                              + QLatin1Char('\x1f')
                              + stemKeyOf(QFileInfo(imagePath).fileName()));
        }
        for (const QString& captionPath : captionPaths) {
            const QString key = normalizedPath(QFileInfo(captionPath).absolutePath())
                                    .toCaseFolded()
                                + QLatin1Char('\x1f')
                                + stemKeyOf(QFileInfo(captionPath).fileName());
            if (!imageStems.contains(key))
                plainFiles.append(captionPath);
        }
    } else {
        return;
    }
    if (imagePaths.isEmpty() && plainFiles.isEmpty())
        return;

    QStringList pastedImages;
    QString error;
    bool ok = true;
    int pastedCount = 0;
    if (cut) {
        QVector<MoveRequest> requests;
        requests.reserve(imagePaths.size());
        for (const QString& imagePath : imagePaths) {
            MoveRequest request;
            request.imagePath = imagePath;
            request.targetDir = target;
            requests.append(request);
        }
        if (!requests.isEmpty()) {
            const GroupPlan plan = DatasetGroupOps::planMove(
                m_index.root(), requests, ConflictPolicy::AppendSuffix, &error);
            if (!plan.groups.isEmpty()) {
                if (!DatasetGroupOps::apply(plan, nullptr, &error)) {
                    ok = false;
                } else {
                    for (const GroupOperation& group : plan.groups)
                        pastedImages.append(group.targetImage);
                    pastedCount += plan.groups.size();
                }
            } else if (!error.isEmpty()) {
                ok = false;
            }
            // An empty plan without an error means "already in this folder".
        }
        if (ok && !plainFiles.isEmpty()) {
            for (const QString& file : plainFiles) {
                const QString name = QFileInfo(file).fileName();
                QString freeName;
                for (int attempt = 0; attempt < 10000 && freeName.isEmpty(); ++attempt) {
                    const QFileInfo info(name);
                    const QString candidateBase =
                        attempt == 0 ? info.completeBaseName()
                                     : QStringLiteral("%1_%2")
                                           .arg(info.completeBaseName())
                                           .arg(attempt);
                    const QString candidate = info.suffix().isEmpty()
                                                  ? candidateBase
                                                  : candidateBase + QLatin1Char('.')
                                                        + info.suffix();
                    if (!QFileInfo::exists(target + QLatin1Char('/') + candidate))
                        freeName = candidate;
                }
                if (freeName.isEmpty()) {
                    ok = false;
                    error = QStringLiteral("Could not find a free name for %1").arg(name);
                    break;
                }
                if (!DatasetGroupOps::moveFileNoReplace(
                        file, target + QLatin1Char('/') + freeName, &error)) {
                    ok = false;
                    break;
                }
                ++pastedCount;
            }
        }
        if (ok) {
            // A cut is consumed by its paste; a second Ctrl+V must not move ghosts.
            m_clipboardImagePaths.clear();
            m_clipboardFiles.clear();
            m_clipboardCut = false;
            if (m_delegate)
                m_delegate->setCutImages({});
            if (m_grid)
                m_grid->viewport()->update();
        }
    } else {
        if (!imagePaths.isEmpty()
            && !DatasetGroupOps::copyGroupsTo(imagePaths, target, &pastedImages,
                                              nullptr, &error)) {
            ok = false;
        }
        pastedCount += pastedImages.size();
        if (ok && !plainFiles.isEmpty()) {
            QStringList copiedFiles;
            if (!DatasetGroupOps::copyFilesTo(plainFiles, target, &copiedFiles, &error)) {
                ok = false;
            } else {
                pastedCount += copiedFiles.size();
            }
        }
    }

    if (!ok) {
        showError(this, cut ? QStringLiteral("Move") : QStringLiteral("Paste"),
                  error.isEmpty() ? QStringLiteral("The files could not be written.")
                                  : error);
        return;
    }

    refresh();
    if (!pastedImages.isEmpty()) {
        QItemSelection selection;
        QModelIndex first;
        for (const QString& imagePath : pastedImages) {
            const QModelIndex index = m_model->indexForPath(imagePath);
            if (!index.isValid())
                continue;
            selection.select(index, index);
            if (!first.isValid())
                first = index;
        }
        if (first.isValid()) {
            m_grid->selectionModel()->select(selection, QItemSelectionModel::ClearAndSelect);
            m_grid->setCurrentIndex(first);
            m_grid->scrollTo(first, QAbstractItemView::EnsureVisible);
        }
    }
    if (pastedCount == 0)
        flashStatus(QStringLiteral("Nothing to paste"));
    else
        flashStatus(cut ? QStringLiteral("Moved %1 file(s)").arg(pastedCount)
                        : QStringLiteral("Pasted %1 file(s)").arg(pastedCount));
}

void DatasetBrowserWindow::syncViewerPlaylist(const QString& keepPath)
{
    if (!m_viewer)
        return;
    const QStringList paths = visiblePaths();
    if (paths.isEmpty()) {
        m_viewer->clear();
        return;
    }
    QString keep = keepPath;
    bool found = false;
    for (const QString& path : paths) {
        if (path.compare(keep, Qt::CaseInsensitive) == 0) {
            found = true;
            break;
        }
    }
    if (!found)
        keep = paths.first();
    m_viewer->setPlaylist(paths, keep);
}

int DatasetBrowserWindow::firstSelectedRow() const
{
    const QModelIndexList rows = m_grid->selectionModel()->selectedRows();
    if (!rows.isEmpty())
        return rows.first().row();
    if (m_grid->currentIndex().isValid())
        return m_grid->currentIndex().row();
    return -1;
}

void DatasetBrowserWindow::selectRow(int row)
{
    // Header rows are not selectable; land on the next picture instead.
    while (row < m_model->rowCount() && m_model->isHeaderRow(row))
        ++row;
    if (row < 0 || row >= m_model->rowCount())
        return;
    const QModelIndex index = m_model->index(row, 0);
    m_grid->setCurrentIndex(index);
    m_grid->scrollTo(index, QAbstractItemView::EnsureVisible);
}

bool DatasetBrowserWindow::activateRowForTest(int row)
{
    if (row < 0 || row >= m_model->rowCount())
        return false;
    activateRow(m_model->index(row, 0));
    return true;
}

void DatasetBrowserWindow::setFilterForTest(DatasetGridModel::Filter filter)
{
    const int index = m_filterCombo->findData(int(filter));
    if (index >= 0)
        m_filterCombo->setCurrentIndex(index);
}

void DatasetBrowserWindow::setSearchForTest(const QString& text)
{
    m_searchEdit->setText(text);
    m_searchTimer->stop();
    m_model->setSearch(text);
}

void DatasetBrowserWindow::activateRow(const QModelIndex& index)
{
    if (!index.isValid())
        return;
    if (const DatasetFolder* folder = m_model->folderAt(index.row())) {
        activateFolder(*folder);
        return;
    }
    if (const DatasetEntry* caption = m_model->captionAt(index.row())) {
        ensureViewer();
        if (!m_viewer)
            return;
        m_viewer->setRoot(m_index.root());
        m_viewer->setMultiSelection({}, {});
        m_viewer->openTextFile(caption->path, visiblePaths());
        return;
    }
    const DatasetEntry* entry = m_model->entryAt(index.row());
    if (!entry)
        return;
    ensureViewer();
    if (!m_viewer)
        return;
    m_viewer->setRoot(m_index.root());
    // Clicking one image is "show me this image's tags": the tag column goes back
    // from the selection's list to that image's own list.
    m_viewer->setMultiSelection({}, {});
    m_viewer->openImage(entry->path, visiblePaths());
}

void DatasetBrowserWindow::activateFolder(const DatasetFolder& folder)
{
    // Keep the mode the user is in: from a non-recursive parent a subfolder
    // opens non-recursively; from the expanded view a subfolder expands too.
    openDirectory(folder.path, m_expanded);
}

void DatasetBrowserWindow::ensureViewer()
{
    if (m_viewer)
        return;
    m_viewer = new DatasetViewerWindow(this);
    m_viewer->setOwnerWindow(this);
    m_viewer->setRoot(m_index.root());
    m_viewer->setAutoPastePreference(m_autoPaste);
    connect(m_viewer, &DatasetViewerWindow::imageRenamed, this,
            [this](const QString& oldPath, const QString& newPath) {
                m_viewerKeepHint = newPath;
                refresh();
                emit imageRenamed(oldPath, newPath);
            });
    connect(m_viewer, &DatasetViewerWindow::imageRemoved, this,
            [this](const QString& oldPath) {
                const int row = m_model->rowForPath(oldPath);
                if (row >= 0 && row + 1 < m_model->rowCount()) {
                    const DatasetEntry* next = m_model->entryAt(row + 1);
                    if (next)
                        m_viewerKeepHint = next->path;
                } else if (row > 0) {
                    const DatasetEntry* previous = m_model->entryAt(row - 1);
                    if (previous)
                        m_viewerKeepHint = previous->path;
                }
                refresh();
            });
    connect(m_viewer, &DatasetViewerWindow::imageMoved, this,
            [this](const QString& oldPath) {
                const int row = m_model->rowForPath(oldPath);
                if (row >= 0 && row + 1 < m_model->rowCount()) {
                    const DatasetEntry* next = m_model->entryAt(row + 1);
                    if (next)
                        m_viewerKeepHint = next->path;
                }
                refresh();
            });
    connect(m_viewer, &DatasetViewerWindow::autoPastePreferenceChanged, this,
            [this](bool on) {
                m_autoPaste = on;
                emit autoPastePreferenceChanged(on);
            });

    // F2 while the viewer has the focus renames the image shown in it (the one
    // the user just clicked). The tag list keeps tag editing on Ctrl+E and
    // Enter; F2 belongs to file rename everywhere in the manage window.
    auto* viewerRename = new QShortcut(QKeySequence(Qt::Key_F2), m_viewer);
    viewerRename->setContext(Qt::WidgetWithChildrenShortcut);
    connect(viewerRename, &QShortcut::activated, this, [this] {
        const QString path = m_viewer ? m_viewer->currentImagePath() : QString();
        if (path.isEmpty())
            return;
        const int row = m_model->rowForPath(path);
        if (row < 0)
            return;
        if (const DatasetEntry* entry = m_model->entryAt(row))
            renameEntry(*entry);
    });
}

void DatasetBrowserWindow::showContextMenu(const QPoint& pos)
{
    const QModelIndex index = m_grid->indexAt(pos);
    if (!index.isValid())
        return;                       // right click must never open or select
    if (m_model->isHeaderRow(index.row()))
        return;

    QMenu menu(this);
    menu.setStyleSheet(commonui::menuSheet());

    // The cursor row is part of the selection: Remove acts on every selected
    // row (images, folders and orphan captions), Rename stays single-item.
    const QModelIndexList selectedRows = m_grid->selectionModel()->selectedRows();
    const bool bulk = m_grid->selectionModel()->isSelected(index)
                      && selectedRows.size() > 1;

    if (const DatasetFolder* folder = m_model->folderAt(index.row())) {
        QAction* openAction =
            menu.addAction(svgicon::menuIcon(QStringLiteral(":/common/folder-open.svg")),
                           QStringLiteral("Open"));
        QAction* renameAction =
            menu.addAction(svgicon::menuIcon(QStringLiteral(":/common/pen-line.svg")),
                           QStringLiteral("Rename…"));
        QAction* removeAction = menu.addAction(
            svgicon::menuIcon(QStringLiteral(":/common/trash.svg")),
            bulk ? QStringLiteral("Remove %1 items").arg(selectedRows.size())
                 : QStringLiteral("Remove"));
        // Paste into this folder: the clicked folder becomes the paste target
        // regardless of what the current selection says.
        const bool pasteEnabled =
            QApplication::clipboard()->mimeData()
            && (QApplication::clipboard()->mimeData()->hasUrls()
                || QApplication::clipboard()->mimeData()->hasFormat(
                    QStringLiteral("application/x-dataset-forge-clipboard")));
        QAction* pasteAction = menu.addAction(
            svgicon::menuIcon(QStringLiteral(":/common/folder-input.svg")),
            QStringLiteral("Paste"));
        pasteAction->setEnabled(pasteEnabled);
        menu.addSeparator();
        QAction* locateAction =
            menu.addAction(svgicon::menuIcon(QStringLiteral(":/common/folder-search.svg")),
                           QStringLiteral("Show in Explorer"));
        QAction* chosen = menu.exec(m_grid->viewport()->mapToGlobal(pos));
        if (!chosen)
            return;
        if (chosen == openAction)
            activateFolder(*folder);
        else if (chosen == renameAction)
            renameFolderEntry(*folder);
        else if (chosen == removeAction) {
            if (bulk)
                removeSelection();
            else
                removePaths({}, {folder->path});
        }
        else if (chosen == pasteAction) {
            // Make the clicked folder the sole selection so pasteTargetFolder()
            // resolves to it, then run the shared paste path.
            m_grid->selectionModel()->select(index, QItemSelectionModel::ClearAndSelect
                                                        | QItemSelectionModel::Rows);
            pasteClipboard();
        }
        else if (chosen == locateAction)
            locateInExplorer(folder->path);
        return;
    }

    if (const DatasetEntry* caption = m_model->captionAt(index.row())) {
        // An orphan caption is a plain text file: no image group to rename or
        // move with, so only the actions that make sense for a .txt are offered.
        QAction* openAction =
            menu.addAction(svgicon::menuIcon(QStringLiteral(":/common/arrow-right.svg")),
                           QStringLiteral("Open"));
        QAction* removeAction = menu.addAction(
            svgicon::menuIcon(QStringLiteral(":/common/trash.svg")),
            bulk ? QStringLiteral("Remove %1 items").arg(selectedRows.size())
                 : QStringLiteral("Remove"));
        menu.addSeparator();
        QAction* locateAction =
            menu.addAction(svgicon::menuIcon(QStringLiteral(":/common/folder-search.svg")),
                           QStringLiteral("Show in Explorer"));
        QAction* chosen = menu.exec(m_grid->viewport()->mapToGlobal(pos));
        if (!chosen)
            return;
        if (chosen == openAction)
            activateRow(index);
        else if (chosen == removeAction) {
            if (bulk)
                removeSelection();
            else
                removePaths({}, {caption->path});
        }
        else if (chosen == locateAction)
            locateInExplorer(caption->path);
        return;
    }

    const DatasetEntry* entry = m_model->entryAt(index.row());
    if (!entry)
        return;

    // Move applies to every selected image; Remove to every selected row.
    QStringList moveTargets{entry->path};
    if (bulk) {
        const QStringList selected = selectedImagePaths();
        if (!selected.isEmpty())
            moveTargets = selected;
    }

    QAction* renameAction =
        menu.addAction(svgicon::menuIcon(QStringLiteral(":/common/pen-line.svg")),
                       QStringLiteral("Rename…"));
    QAction* moveAction = menu.addAction(
        svgicon::menuIcon(QStringLiteral(":/common/folder-input.svg")),
        moveTargets.size() > 1 ? QStringLiteral("Move %1 images…").arg(moveTargets.size())
                               : QStringLiteral("Move…"));
    QAction* removeAction = menu.addAction(
        svgicon::menuIcon(QStringLiteral(":/common/trash.svg")),
        bulk ? QStringLiteral("Remove %1 items").arg(selectedRows.size())
             : QStringLiteral("Remove"));
    menu.addSeparator();
    QAction* locateAction =
        menu.addAction(svgicon::menuIcon(QStringLiteral(":/common/folder-search.svg")),
                       QStringLiteral("Show in Explorer"));

    QAction* chosen = menu.exec(m_grid->viewport()->mapToGlobal(pos));
    if (!chosen)
        return;
    if (chosen == renameAction)
        renameEntry(*entry);
    else if (chosen == moveAction)
        moveEntries(moveTargets);
    else if (chosen == removeAction) {
        if (bulk)
            removeSelection();
        else
            removePaths({entry->path}, {});
    }
    else if (chosen == locateAction)
        locateInExplorer(entry->path);
}

void DatasetBrowserWindow::renameEntry(const DatasetEntry& entry)
{
    if (m_viewer && m_viewer->isVisible()
        && m_viewer->currentImagePath().compare(entry.path, Qt::CaseInsensitive) == 0
        && !m_viewer->confirmDiscard()) {
        return;
    }

    RenameDialog dialog(this);
    connect(&dialog, &RenameDialog::autoPasteChanged, this, [this](bool on) {
        m_autoPaste = on;
        emit autoPastePreferenceChanged(on);
    });
    const QStringList files = DatasetGroupOps::groupFilesForImage(entry.path);
    const QString summary = files.size() > 1
                                ? QStringLiteral("The image and its same-name .txt are renamed together.")
                                : QStringLiteral("The image is renamed.");
    dialog.setup(entry.path, summary, m_autoPaste,
                 [this, path = entry.path](const QString& base, const QString& suffix,
                                           QString* error) -> bool {
                     GroupPlan plan = DatasetGroupOps::planRename(
                         m_index.root(), {path}, base, suffix, ConflictPolicy::Abort, error);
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
                     m_viewerKeepHint = newPath;
                     refresh();
                     emit imageRenamed(path, newPath);
                     return true;
                 });
    dialog.run();
}

void DatasetBrowserWindow::renameFolderEntry(const DatasetFolder& folder)
{
    RenameDialog dialog(this);
    connect(&dialog, &RenameDialog::autoPasteChanged, this, [this](bool on) {
        m_autoPaste = on;
        emit autoPastePreferenceChanged(on);
    });
    dialog.setupFolder(folder.path, QStringLiteral("Only the folder name changes; its "
                                                   "contents stay where they are."),
                       m_autoPaste,
                       [this, path = folder.path](const QString& base, const QString&,
                                                  QString* error) -> bool {
                           if (!DatasetGroupOps::renameFolder(path, base, error))
                               return false;
                           const QFileInfo oldFolder(path);
                           const QString newFolder =
                               QDir::cleanPath(oldFolder.absolutePath() + QLatin1Char('/')
                                               + base.trimmed());
                           if (m_viewer && m_viewer->isVisible()
                               && pathIsInside(m_viewer->currentImagePath(), path)) {
                               // The picture lives in the renamed folder; its old
                               // path is gone, so do not keep showing it.
                               m_viewer->clear();
                               m_viewer->hide();
                           }
                           refresh();
                           emit folderRenamed(path, newFolder);
                           return true;
                       });
    dialog.run();
}

void DatasetBrowserWindow::moveEntries(const QStringList& imagePaths)
{
    if (imagePaths.isEmpty())
        return;
    if (m_viewer && m_viewer->isVisible()) {
        const QString shown = m_viewer->currentImagePath();
        for (const QString& path : imagePaths) {
            if (shown.compare(path, Qt::CaseInsensitive) == 0
                && !m_viewer->confirmDiscard()) {
                return;
            }
        }
    }

    const int row = firstSelectedRow();
    const int count = m_model->rowCount();
    QString nextPath;
    if (row >= 0 && row + 1 < count)
        if (const DatasetEntry* next = m_model->entryAt(row + 1))
            nextPath = next->path;

    MoveDialog dialog(this);
    dialog.setup(m_index.root(), imagePaths);
    if (dialog.run() && dialog.moved()) {
        m_viewerKeepHint = nextPath;
        refresh();
        if (row >= 0)
            selectRow(qMin(row, m_model->rowCount() - 1));
    }
}

void DatasetBrowserWindow::removePaths(const QStringList& imagePaths,
                                       const QStringList& extraPaths)
{
    if (imagePaths.isEmpty() && extraPaths.isEmpty())
        return;

    QStringList files;
    for (const QString& path : imagePaths)
        files.append(DatasetGroupOps::groupFilesForImage(path));
    files.append(extraPaths);
    files.removeDuplicates();
    if (files.isEmpty())
        return;

    // One volume may have a bin, another may not: only use the bin when every
    // path can go there, otherwise the warning has to cover the whole batch.
    bool recycleAvailable = true;
    for (const QString& path : files) {
        if (!RecycleBin::isAvailableFor(path)) {
            recycleAvailable = false;
            break;
        }
    }

    QString detail;
    for (const QString& path : extraPaths) {
        if (QFileInfo(path).isDir()) {
            detail = QStringLiteral("Folders are removed with everything inside them.");
            break;
        }
    }
    if (m_viewer && m_viewer->isVisible() && m_viewer->tagView()->isDirty()) {
        const QString shown = m_viewer->currentImagePath();
        for (const QString& path : imagePaths) {
            if (shown.compare(path, Qt::CaseInsensitive) == 0) {
                detail += QLatin1String("\nUnsaved tag changes of this image will be discarded.");
                break;
            }
        }
        for (const QString& folder : extraPaths) {
            if (pathIsInside(shown, folder)) {
                detail += QLatin1String("\nUnsaved tag changes of this image will be discarded.");
                break;
            }
        }
    }
    const RemovePromptResult prompt =
        askRemove(this, files, recycleAvailable, detail);
    if (!prompt.accepted)
        return;

    TrashResult result;
    if (recycleAvailable)
        result = RecycleBin::trash(files);
    else
        result = RecycleBin::deletePermanently(files);

    if (!result.ok && recycleAvailable) {
        // The volume says it has a bin, the shell still refused (in use, too big,
        // permission). Offer the permanent delete with the red warning instead of
        // just failing - the user already asked to remove these items.
        QStringList left;
        for (const QString& path : files)
            if (QFileInfo::exists(path))
                left.append(path);
        if (!left.isEmpty()) {
            const RemovePromptResult again = askRemove(
                this, left, false,
                QStringLiteral("The recycle bin could not take them (%1).")
                    .arg(result.error.isEmpty() ? QStringLiteral("unknown reason")
                                                : result.error));
            if (again.accepted)
                result = RecycleBin::deletePermanently(left);
        }
    }
    if (!result.ok) {
        showError(this, QStringLiteral("Remove"),
                  result.error.isEmpty() ? QStringLiteral("The files could not be removed.")
                                         : result.error);
        return;
    }

    const int row = firstSelectedRow();
    const int count = m_model->rowCount();
    if (row >= 0 && row + 1 < count) {
        if (const DatasetEntry* next = m_model->entryAt(row + 1))
            m_viewerKeepHint = next->path;
    } else if (row > 0) {
        if (const DatasetEntry* previous = m_model->entryAt(row - 1))
            m_viewerKeepHint = previous->path;
    }

    refresh();
    if (row >= 0)
        selectRow(qMin(row, m_model->rowCount() - 1));
}

void DatasetBrowserWindow::removeSelection()
{
    removePaths(selectedImagePaths(),
                selectedFolderPaths() + selectedCaptionPaths());
}

void DatasetBrowserWindow::locateInExplorer(const QString& path)
{
    commonui::revealInExplorer(path);
}

QStringList DatasetBrowserWindow::allImagePaths() const
{
    QStringList all;
    all.reserve(m_index.imageCount());
    for (const DatasetEntry& entry : m_index.images())
        all.append(entry.path);
    return all;
}

void DatasetBrowserWindow::showMultiTags(bool activate)
{
    const QStringList selection = selectedImagePaths();
    const DatasetEntry* entry = nullptr;
    if (!selection.isEmpty())
        entry = m_model->entryAt(m_model->rowForPath(selection.first()));
    if (!entry && !selection.isEmpty())
        entry = m_index.imageAt(0);
    if (!entry && m_index.imageCount() > 0)
        entry = m_index.imageAt(0);
    if (!entry)
        return;
    ensureViewer();
    if (!m_viewer)
        return;
    // The tag column of the viewer switches to the selection's (or the whole
    // dataset's) tags - no second window. Opening the viewer on one picture is
    // what makes that column exist at all.
    if (!m_viewer->isVisible() || m_viewer->currentImagePath().isEmpty()) {
        m_viewer->setRoot(m_index.root());
        m_viewer->openImage(entry->path, visiblePaths());
    }
    m_viewer->setMultiSelection(selection, allImagePaths(), true);
    if (activate)
        liteRaiseOnTop(m_viewer);
}

void DatasetBrowserWindow::syncMultiTagSelection()
{
    // "Multi-select switches the tag list": past one image the viewer's tag
    // column becomes the selection's tag list, and back again when the selection
    // shrinks. The viewer is only opened when it is not up yet - and without
    // stealing the grid's focus, the user is still clicking there.
    const QStringList selection = selectedImagePaths();
    if (selection.size() < 2) {
        // Do NOT switch back here: a refresh that clears the grid selection would
        // collapse the panel out from under the user. Clicking a single image is
        // what leaves the selection's tag list (see activateRow).
        m_multiTagAutoOpened = false;
        return;
    }
    if (!m_viewer || !m_viewer->isVisible()) {
        if (m_multiTagAutoOpened)
            return;
        m_multiTagAutoOpened = true;
        const DatasetEntry* entry = m_model->entryAt(m_model->rowForPath(selection.first()));
        ensureViewer();
        if (m_viewer && entry) {
            m_viewer->setRoot(m_index.root());
            m_viewer->openImage(entry->path, visiblePaths());
        }
    } else if (m_viewer->showingText()) {
        // The preview was on an orphan caption's text page. Selecting pictures
        // brings back the picture + tag column (the multi tag page lives there).
        const DatasetEntry* entry = m_model->entryAt(m_model->rowForPath(selection.first()));
        if (entry)
            m_viewer->openImage(entry->path, visiblePaths());
    }
    if (m_viewer)
        m_viewer->setMultiSelection(selection, allImagePaths());
}

void DatasetBrowserWindow::updateStatus()
{
    if (!m_status)
        return;
    if (m_index.root().isEmpty()) {
        m_status->setText(QStringLiteral("No folder open"));
        return;
    }
    const int visible = m_model->visibleCount();
    const int total = m_model->totalCount();
    const bool captionOnly = m_model->filter() == DatasetGridModel::CaptionOnlyFilter;
    QString text = captionOnly ? QStringLiteral("%1 caption(s)").arg(total)
                               : QStringLiteral("%1 image(s)").arg(total);
    if (visible != total)
        text += QStringLiteral(" · %1 shown").arg(visible);
    if (!m_expanded)
        text += QStringLiteral(" · %1 folder(s)").arg(m_model->folderCount());
    // Missing and empty captions are one category in the filter and in the
    // status line: neither one has any caption text to show.
    const int noCaption = m_index.noCaptionCount();
    if (noCaption > 0)
        text += QStringLiteral(" · %1 without caption").arg(noCaption);
    const int orphan = m_index.orphanCaptionCount();
    if (orphan > 0)
        text += QStringLiteral(" · %1 caption only").arg(orphan);
    if (m_issueCount > 0)
        text += QStringLiteral(" · %1 issue(s)%2")
                    .arg(m_issueCount)
                    .arg(m_issueErrors > 0 ? QStringLiteral(" (%1 errors)").arg(m_issueErrors)
                                           : QString());
    text += QStringLiteral(" · %1").arg(QDir::toNativeSeparators(m_index.root()));
    m_baseStatus = text;
    m_status->setText(text);
    m_status->setToolTip(text);
    updateSelectionStatus();
}

void DatasetBrowserWindow::updateSelectionStatus()
{
    if (!m_status || m_index.root().isEmpty())
        return;
    const QModelIndexList rows = m_grid->selectionModel()->selectedRows();
    if (rows.size() <= 1) {
        if (!m_baseStatus.isEmpty())
            m_status->setText(m_baseStatus);
    } else {
        m_status->setText(QStringLiteral("%1 selected · %2")
                              .arg(rows.size())
                              .arg(m_baseStatus));
    }
    syncMultiTagSelection();
}

void DatasetBrowserWindow::runIssueScan()
{
    const QVector<Issue> issues = DatasetScanner::issues(m_index);
    m_issueCount = issues.size();
    m_issueErrors = 0;
    for (const Issue& issue : issues)
        if (issue.severity == Severity::Error)
            ++m_issueErrors;

    qInfo().noquote() << QStringLiteral("[dataset] %1: %2 image(s), %3 missing caption, %4 issue(s)")
                             .arg(QDir::toNativeSeparators(m_index.root()))
                             .arg(m_index.imageCount())
                             .arg(m_index.missingCaptionCount())
                             .arg(issues.size());
    const int maxLogged = 200;
    int logged = 0;
    for (const Issue& issue : issues) {
        if (logged >= maxLogged) {
            qInfo().noquote() << QStringLiteral("[dataset] ... %1 more issue(s)")
                                     .arg(issues.size() - maxLogged);
            break;
        }
        qInfo().noquote() << QStringLiteral("[dataset][%1][%2] %3")
                                 .arg(DatasetScanner::kindName(issue.kind),
                                      DatasetScanner::severityName(issue.severity),
                                      issue.detail);
        ++logged;
    }
}

void DatasetBrowserWindow::dragEnterEvent(QDragEnterEvent* event)
{
    if (!event->mimeData()->hasUrls())
        return;
    for (const QUrl& url : event->mimeData()->urls()) {
        const QFileInfo info(url.toLocalFile());
        if (info.isDir() || isImageExtension(info.suffix())) {
            event->acceptProposedAction();
            return;
        }
    }
}

void DatasetBrowserWindow::dragMoveEvent(QDragMoveEvent* event)
{
    if (event->mimeData()->hasUrls())
        event->acceptProposedAction();
}

void DatasetBrowserWindow::dropEvent(QDropEvent* event)
{
    QString folder;
    QStringList images;
    for (const QUrl& url : event->mimeData()->urls()) {
        const QString local = url.toLocalFile();
        if (local.isEmpty())
            continue;
        const QFileInfo info(local);
        if (info.isDir()) {
            if (folder.isEmpty())
                folder = info.absoluteFilePath();
        } else if (isImageExtension(info.suffix())) {
            images.append(info.absoluteFilePath());
        }
    }
    if (!folder.isEmpty()) {
        event->acceptProposedAction();
        openDirectory(folder, true);     // dropping a folder opens that dataset
        return;
    }
    if (images.isEmpty())
        return;
    event->acceptProposedAction();
    ensureViewer();
    m_viewer->setRoot(m_index.root());
    m_viewer->openImage(images.first(), images);
}

void DatasetBrowserWindow::closeEvent(QCloseEvent* event)
{
    m_inCloseEvent = true;
    const bool allow = !(m_viewer && m_viewer->isVisible())
                       || m_viewer->confirmDiscard();
    if (!allow) {
        m_inCloseEvent = false;
        event->ignore();
        return;
    }
    if (m_viewer)
        m_viewer->hide();
    LiteWindow::closeEvent(event);
    m_inCloseEvent = false;
}

} // namespace datasetkit
