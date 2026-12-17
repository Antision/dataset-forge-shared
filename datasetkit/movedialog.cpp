#include "movedialog.h"

#include "autopastelineedit.h"
#include "datasetstyle.h"
#include "datasetops.h"
#include "datasetprompt.h"
#include "datasetstyle.h"
#include "dirtreemodel.h"

#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QEventLoop>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QPushButton>
#include <QSet>
#include <QSignalBlocker>
#include <QTableWidget>
#include <QToolButton>
#include <QTimer>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QTreeView>
#include <QVBoxLayout>

namespace datasetkit {

MoveDialog::MoveDialog(QWidget* parent)
    : LiteWindow(parent)
{
    setWindowTitle(QStringLiteral("Move images"));
    setGeometryKey(QStringLiteral("datasetMoveDialog"));
    buildUi();
}

void MoveDialog::buildUi()
{
    auto* content = new QWidget;
    content->setObjectName(QStringLiteral("datasetBody"));
    auto* root = new QVBoxLayout(content);
    root->setContentsMargins(14, 12, 14, 12);
    root->setSpacing(10);

    auto* columns = new QHBoxLayout;
    columns->setSpacing(12);

    // -- left: folder chooser --------------------------------------------------
    auto* left = new QVBoxLayout;
    left->setSpacing(6);
    auto* driveRow = new QHBoxLayout;
    m_driveCombo = new QComboBox;
    m_driveCombo->setMinimumWidth(150);
    driveRow->addWidget(new QLabel(QStringLiteral("Drive")));
    driveRow->addWidget(m_driveCombo, 1);
    left->addLayout(driveRow);

    m_pathEdit = new AutoPasteLineEdit;
    m_pathEdit->setPlaceholderText(QStringLiteral("Folder to move into"));
    left->addWidget(m_pathEdit);

    m_model = new DirectoryTreeModel(this);
    m_tree = new QTreeView;
    m_tree->setModel(m_model);
    m_tree->setHeaderHidden(true);
    m_tree->setSelectionMode(QAbstractItemView::SingleSelection);
    m_tree->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_tree->setUniformRowHeights(true);
    m_tree->setAnimated(false);
    /*
     * The directory tree has only one column, and horizontal scrolling is meaningless; when selecting a third-level/deeper directory, Qt
     * If the entire item with indentation is visible, the horizontal scroll bar will be pulled to the right, and the view will look like "it is wandering off by itself".
     * Directly turn off the horizontal scroll bar + let the only column expand to the width of the viewport (long names will be omitted from display).
     */
    m_tree->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_tree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    left->addWidget(m_tree, 1);

    auto* folderRow = new QHBoxLayout;
    auto* newFolder = new QPushButton(QStringLiteral("New folder"));
    newFolder->setObjectName(QStringLiteral("datasetFlatButton"));
    folderRow->addWidget(newFolder);
    folderRow->addStretch(1);
    left->addLayout(folderRow);
    columns->addLayout(left, 1);

    // -- right: groups to move -------------------------------------------------
    auto* right = new QVBoxLayout;
    right->setSpacing(6);
    m_hint = new QLabel;
    m_hint->setObjectName(QStringLiteral("datasetHint"));
    m_hint->setWordWrap(true);
    right->addWidget(m_hint);
    m_table = new QTableWidget(0, 4);
    m_table->setHorizontalHeaderLabels(
        {QStringLiteral("Image"), QStringLiteral("New name"), QStringLiteral("Files"),
         QString()});
    m_table->verticalHeader()->setVisible(false);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    // Editing starts on a single left click, at the clicked character (see the
    // viewport filter); double click / F2 must not pop a select-all editor.
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    m_table->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Fixed);
    m_table->setColumnWidth(3, 32);
    m_table->viewport()->installEventFilter(this);
    m_table->installEventFilter(this);
    right->addWidget(m_table, 1);
    m_error = new QLabel;
    m_error->setObjectName(QStringLiteral("datasetError"));
    m_error->setWordWrap(true);
    m_error->hide();
    right->addWidget(m_error);
    columns->addLayout(right, 1);

    root->addLayout(columns, 1);

    auto* buttons = new QHBoxLayout;
    buttons->addStretch(1);
    auto* cancel = new QPushButton(QStringLiteral("Cancel"));
    m_moveButton = new QPushButton(QStringLiteral("Move"));
    m_moveButton->setDefault(true);
    buttons->addWidget(cancel);
    buttons->addWidget(m_moveButton);
    root->addLayout(buttons);

    content->setStyleSheet(uiStyleSheet());
    setContentWidget(content);

    m_editCursorTimer = new QTimer(this);
    m_editCursorTimer->setSingleShot(true);
    m_editCursorTimer->setInterval(0);
    connect(m_editCursorTimer, &QTimer::timeout, this, [this] {
        QLineEdit* editor = m_table->findChild<QLineEdit*>();
        if (!editor)
            return;
        const QPoint local = editor->mapFrom(m_table->viewport(), m_editClickPos);
        const int pos = editor->cursorPositionAt(local);
        editor->setCursorPosition(pos);
        editor->deselect();
        editor->setFocus();
    });

    connect(cancel, &QPushButton::clicked, this, &QWidget::close);
    connect(m_moveButton, &QPushButton::clicked, this, &MoveDialog::acceptMove);
    connect(newFolder, &QPushButton::clicked, this, &MoveDialog::createFolder);
    connect(m_pathEdit, &QLineEdit::returnPressed, this, [this]() {
        navigateTo(m_pathEdit->text());
    });
    connect(m_driveCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int index) {
                const QModelIndex rootIndex = m_model->index(index, 0, QModelIndex());
                if (!rootIndex.isValid())
                    return;
                m_tree->expand(rootIndex);
                m_tree->setCurrentIndex(rootIndex);
            });
    connect(m_tree->selectionModel(), &QItemSelectionModel::currentChanged, this,
            [this](const QModelIndex& current) {
                if (m_updatingDestination || !current.isValid())
                    return;
                setDestination(m_model->pathForIndex(current));
            });

    resize(980, 620);
}

void MoveDialog::setup(const QString& root, const QStringList& imagePaths)
{
    m_root = normalizedPath(root);
    m_images.clear();
    QSet<QString> seen;
    for (const QString& path : imagePaths) {
        const QString absolute = QFileInfo(path).absoluteFilePath();
        if (seen.contains(absolute.toCaseFolded()))
            continue;
        seen.insert(absolute.toCaseFolded());
        m_images.append(absolute);
    }

    fillTable();
    refreshDriveCombo();

    QString start = QFileInfo(m_images.isEmpty() ? m_root : m_images.first()).absolutePath();
    if (start.isEmpty())
        start = m_root;
    navigateTo(start);
}

void MoveDialog::fillTable()
{
    m_table->setRowCount(0);
    m_table->setRowCount(m_images.size());
    for (int row = 0; row < m_images.size(); ++row) {
        const QFileInfo image(m_images.at(row));
        auto* imageItem = new QTableWidgetItem(image.fileName());
        imageItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        imageItem->setData(Qt::UserRole, image.absoluteFilePath());
        m_table->setItem(row, 0, imageItem);

        auto* nameItem = new QTableWidgetItem(image.completeBaseName());
        nameItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsEditable
                           | Qt::ItemIsSelectable);
        nameItem->setToolTip(QStringLiteral("Click to edit; empty keeps the current name"));
        m_table->setItem(row, 1, nameItem);

        QStringList files = DatasetGroupOps::groupFilesForImage(image.absoluteFilePath());
        QStringList names;
        for (const QString& file : files)
            names.append(QFileInfo(file).fileName());
        auto* filesItem = new QTableWidgetItem(names.join(QStringLiteral(" + ")));
        filesItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        m_table->setItem(row, 2, filesItem);

        auto* remove = new QToolButton;
        remove->setObjectName(QStringLiteral("datasetRowRemove"));
        remove->setText(QStringLiteral("×"));
        remove->setToolTip(QStringLiteral("Do not move this group"));
        remove->setCursor(Qt::PointingHandCursor);
        remove->setAutoRaise(true);
        const QString path = image.absoluteFilePath();
        connect(remove, &QToolButton::clicked, this, [this, path] {
            for (int i = 0; i < m_images.size(); ++i) {
                if (m_images.at(i).compare(path, Qt::CaseInsensitive) == 0) {
                    removeRow(i);
                    break;
                }
            }
        });
        m_table->setCellWidget(row, 3, remove);
    }
    m_hint->setText(QStringLiteral(
                        "%1 group(s). Click a name to edit it where you clicked; "
                        "× or Delete removes a group from this move.")
                        .arg(m_images.size()));
    refreshMoveButton();
}

void MoveDialog::removeRow(int row)
{
    if (row < 0 || row >= m_images.size())
        return;
    m_images.removeAt(row);
    m_table->removeRow(row);
    m_hint->setText(QStringLiteral(
                        "%1 group(s). Click a name to edit it where you clicked; "
                        "× or Delete removes a group from this move.")
                        .arg(m_images.size()));
    refreshMoveButton();
}

void MoveDialog::refreshMoveButton()
{
    if (!m_moveButton)
        return;
    m_moveButton->setEnabled(!m_images.isEmpty());
    m_moveButton->setText(m_images.size() > 1
                              ? QStringLiteral("Move %1 groups").arg(m_images.size())
                              : QStringLiteral("Move"));
}

int MoveDialog::rowCountForTest() const
{
    return m_table ? m_table->rowCount() : 0;
}

bool MoveDialog::removeRowForTest(int row)
{
    if (row < 0 || row >= m_images.size())
        return false;
    removeRow(row);
    return true;
}

void MoveDialog::beginEditingAt(const QModelIndex& index, const QPoint& viewportPos)
{
    if (!index.isValid())
        return;
    m_editClickPos = viewportPos;
    m_table->setCurrentIndex(index);
    m_table->edit(index);
    if (QLineEdit* editor = m_table->findChild<QLineEdit*>()) {
        const QPoint local = editor->mapFrom(m_table->viewport(), viewportPos);
        const int pos = editor->cursorPositionAt(local);
        editor->setCursorPosition(pos);
        editor->deselect();
        editor->setFocus();
    } else {
        m_editCursorTimer->start();
    }
}

bool MoveDialog::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == m_table->viewport() && event->type() == QEvent::MouseButtonPress) {
        auto* mouse = static_cast<QMouseEvent*>(event);
        if (mouse->button() == Qt::LeftButton) {
            const QModelIndex index = m_table->indexAt(mouse->pos());
            if (index.isValid() && index.column() == 1) {
                beginEditingAt(index, mouse->pos());
                return true;             // the editor owns this click
            }
        }
    } else if (watched == m_table && event->type() == QEvent::KeyPress) {
        auto* key = static_cast<QKeyEvent*>(event);
        if (key->key() == Qt::Key_Delete && m_table->currentRow() >= 0) {
            removeRow(m_table->currentRow());
            return true;
        }
    }
    return LiteWindow::eventFilter(watched, event);
}

void MoveDialog::refreshDriveCombo()
{
    QSignalBlocker blocker(m_driveCombo);
    m_driveCombo->clear();
    for (int row = 0; row < m_model->rowCount(QModelIndex()); ++row) {
        const QModelIndex index = m_model->index(row, 0, QModelIndex());
        m_driveCombo->addItem(index.data(Qt::DisplayRole).toString(),
                              m_model->pathForIndex(index));
    }
}

QString MoveDialog::destination() const
{
    return QDir::cleanPath(QDir::fromNativeSeparators(m_pathEdit->text().trimmed()));
}

void MoveDialog::setDestination(const QString& path)
{
    m_pathEdit->setText(QDir::toNativeSeparators(QDir::cleanPath(path)));
}

void MoveDialog::navigateTo(const QString& path)
{
    const QString clean = QDir::cleanPath(QDir::fromNativeSeparators(path.trimmed()));
    const QFileInfo info(clean);
    if (!info.exists() || !info.isDir()) {
        m_error->setText(QStringLiteral("Not a folder: %1")
                             .arg(QDir::toNativeSeparators(clean)));
        m_error->show();
        return;
    }
    m_error->hide();
    const QModelIndex index = m_model->indexForPath(clean);
    if (!index.isValid()) {
        m_error->setText(QStringLiteral("Cannot show this folder in the tree: %1")
                             .arg(QDir::toNativeSeparators(clean)));
        m_error->show();
        setDestination(clean);
        return;
    }

    // Expand every ancestor so the selection is actually visible.
    m_updatingDestination = true;
    QModelIndex parent = index.parent();
    while (parent.isValid()) {
        m_tree->expand(parent);
        parent = parent.parent();
    }
    m_tree->setCurrentIndex(index);
    m_tree->scrollTo(index, QAbstractItemView::EnsureVisible);
    m_updatingDestination = false;
    m_pathEdit->setText(QDir::toNativeSeparators(clean));

    const QString drive = clean.left(2).toUpper();
    const int driveIndex = m_driveCombo->findText(drive, Qt::MatchStartsWith);
    if (driveIndex >= 0) {
        QSignalBlocker blocker(m_driveCombo);
        m_driveCombo->setCurrentIndex(driveIndex);
    }
}

void MoveDialog::createFolder()
{
    const QString base = destination();
    const QFileInfo baseInfo(base);
    if (!baseInfo.exists() || !baseInfo.isDir()) {
        m_error->setText(QStringLiteral("Select a folder first."));
        m_error->show();
        return;
    }

    QString name = QStringLiteral("New folder");
    for (int attempt = 2; QFileInfo::exists(QDir(base).absoluteFilePath(name)); ++attempt)
        name = QStringLiteral("New folder %1").arg(attempt);

    const QString path = QDir(base).absoluteFilePath(name);
    if (!QDir().mkdir(path)) {
        m_error->setText(QStringLiteral("Could not create %1")
                             .arg(QDir::toNativeSeparators(path)));
        m_error->show();
        return;
    }
    m_model->refresh(m_model->indexForPath(base));
    navigateTo(path);
}

void MoveDialog::acceptMove()
{
    m_error->hide();
    const QString target = destination();
    const QFileInfo targetInfo(target);
    if (!targetInfo.exists() || !targetInfo.isDir()) {
        m_error->setText(QStringLiteral("Choose an existing folder to move into."));
        m_error->show();
        return;
    }

    QVector<MoveRequest> requests;
    requests.reserve(m_images.size());
    for (int row = 0; row < m_images.size(); ++row) {
        MoveRequest request;
        request.imagePath = m_images.at(row);
        request.newBase = currentBaseName(row);
        request.targetDir = target;
        requests.append(request);
    }

    QString planError;
    const GroupPlan plan =
        DatasetGroupOps::planMove(m_root, requests, ConflictPolicy::AppendSuffix, &planError);
    if (plan.groups.isEmpty()) {
        if (!planError.isEmpty()) {
            m_error->setText(planError);
            m_error->show();
        } else {
            showInfo(this, QStringLiteral("Move"),
                     plan.skipped.isEmpty()
                         ? QStringLiteral("Nothing to move.")
                         : QStringLiteral("Nothing to move:\n") + plan.skipped.join(QLatin1Char('\n')));
        }
        return;
    }

    QJsonObject manifest;
    QString applyError;
    QApplication::setOverrideCursor(Qt::WaitCursor);
    const bool ok = DatasetGroupOps::apply(plan, &manifest, &applyError);
    QApplication::restoreOverrideCursor();
    m_moved = manifest.value(QStringLiteral("movedFiles")).toInt() > 0;
    if (!ok) {
        showError(this, QStringLiteral("Move failed"), applyError);
        close();
        return;
    }
    close();
}

QString MoveDialog::currentBaseName(int row) const
{
    QTableWidgetItem* item = m_table->item(row, 1);
    if (!item)
        return QString();
    const QString text = item->text().trimmed();
    if (text.isEmpty())
        return QFileInfo(m_images.at(row)).completeBaseName();
    return text;
}

bool MoveDialog::run()
{
    m_moved = false;
    setWindowModality(Qt::ApplicationModal);
    show();
    raise();
    activateWindow();
    QEventLoop loop;
    connect(this, &LiteWindow::closed, &loop, &QEventLoop::quit);
    loop.exec();
    return m_moved;
}

bool MoveDialog::selectFolderForTest(const QString& path)
{
    navigateTo(path);
    return destination().compare(QDir::cleanPath(QDir::fromNativeSeparators(path)),
                                 Qt::CaseInsensitive) == 0;
}

} // namespace datasetkit
