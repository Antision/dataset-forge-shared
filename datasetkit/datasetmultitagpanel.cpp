#include "datasetmultitagpanel.h"

#include "datasetcaptionsource.h"
#include "datasetprompt.h"
#include "datasetstyle.h"
#include "svgicon.h"
#include "tag.h"
#include "taglistview.h"

#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QMenu>
#include <QShortcut>
#include <QTableView>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>

namespace datasetkit {

// ------------------------------------------------------------------ the model

DatasetMultiTagModel::DatasetMultiTagModel(QObject* parent)
    : QAbstractTableModel(parent)
{
}

void DatasetMultiTagModel::setRows(const QVector<MultiTagRow>& rows)
{
    beginResetModel();
    m_rows = rows;
    endResetModel();
}

const MultiTagRow* DatasetMultiTagModel::rowAt(int row) const
{
    if (row < 0 || row >= m_rows.size())
        return nullptr;
    return &m_rows.at(row);
}

int DatasetMultiTagModel::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : m_rows.size();
}

int DatasetMultiTagModel::columnCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : ColumnCount;
}

QVariant DatasetMultiTagModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_rows.size())
        return QVariant();
    const MultiTagRow& row = m_rows.at(index.row());
    switch (role) {
    case Qt::DisplayRole:
        if (index.column() == TextColumn)
            return row.text;
        if (index.column() == CountColumn)
            return row.links.size();
        return QVariant();
    case TagTextRole:
        return row.text;
    case CountRole:
        return row.links.size();
    case Qt::ToolTipRole:
        return QStringLiteral("%1 image(s) carry this tag.\nEdit renames it everywhere; "
                              "Delete removes it everywhere.")
            .arg(row.links.size());
    case Qt::TextAlignmentRole:
        if (index.column() == CountColumn)
            return int(Qt::AlignRight | Qt::AlignVCenter);
        return int(Qt::AlignLeft | Qt::AlignVCenter);
    default:
        return QVariant();
    }
}

QVariant DatasetMultiTagModel::headerData(int section, Qt::Orientation orientation,
                                          int role) const
{
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole)
        return QVariant();
    if (section == TextColumn)
        return QStringLiteral("Tag");
    if (section == CountColumn)
        return QStringLiteral("Images");
    return QVariant();
}

Qt::ItemFlags DatasetMultiTagModel::flags(const QModelIndex& index) const
{
    if (!index.isValid())
        return Qt::NoItemFlags;
    Qt::ItemFlags flags = Qt::ItemIsEnabled | Qt::ItemIsSelectable;
    if (index.column() == TextColumn)
        flags |= Qt::ItemIsEditable;
    return flags;
}

bool DatasetMultiTagModel::setData(const QModelIndex& index, const QVariant& value, int role)
{
    if (role != Qt::EditRole || !index.isValid() || index.column() != TextColumn)
        return false;
    const MultiTagRow* row = rowAt(index.row());
    if (!row || !m_renameHandler)
        return false;
    QString error;
    if (!m_renameHandler(row->text, value.toString(), &error))
        return false;
    return true;
}

bool DatasetMultiTagModel::removeTagRows(const QVector<int>& rows, QString* error)
{
    if (rows.isEmpty() || !m_removeHandler) {
        if (error)
            *error = QStringLiteral("Nothing to remove.");
        return false;
    }
    QStringList texts;
    for (int row : rows)
        if (const MultiTagRow* entry = rowAt(row))
            texts.append(entry->text);
    texts.removeDuplicates();
    return m_removeHandler(texts, error);
}

// ----------------------------------------------------------------- the panel

DatasetMultiTagPanel::DatasetMultiTagPanel(QWidget* parent)
    : QWidget(parent)
{
    buildUi();
}

DatasetMultiTagPanel::~DatasetMultiTagPanel() = default;

void DatasetMultiTagPanel::buildUi()
{
    auto* content = new QWidget;
    content->setObjectName(QStringLiteral("datasetBody"));
    auto* root = new QVBoxLayout(content);
    root->setContentsMargins(10, 10, 10, 8);
    root->setSpacing(8);

    auto* top = new QHBoxLayout;
    top->setSpacing(6);
    top->addWidget(new QLabel(QStringLiteral("Scope")));
    m_scopeCombo = new QComboBox;
    m_scopeCombo->addItem(QStringLiteral("Selection"), int(SelectionScope));
    m_scopeCombo->addItem(QStringLiteral("All images"), int(AllScope));
    top->addWidget(m_scopeCombo);

    m_sortCombo = new QComboBox;
    m_sortCombo->addItem(QStringLiteral("A-Z"));
    m_sortCombo->addItem(QStringLiteral("Most used"));
    top->addWidget(m_sortCombo);

    m_reloadButton = new QToolButton;
    m_reloadButton->setObjectName(QStringLiteral("datasetIconButton"));
    m_reloadButton->setIcon(svgicon::icon(QStringLiteral(":/common/refresh-cw.svg"),
                                          QColor(0xd8, 0xd8, 0xd8), QSize(16, 16)));
    m_reloadButton->setToolTip(QStringLiteral("Re-read the captions"));
    m_reloadButton->setAutoRaise(true);
    m_reloadButton->setCursor(Qt::PointingHandCursor);
    top->addWidget(m_reloadButton);
    top->addStretch(1);
    root->addLayout(top);

    m_model = new DatasetMultiTagModel(this);
    m_model->setRenameHandler(
        [this](const QString& oldText, const QString& newText, QString* error) {
            const bool ok = renameTag(oldText, newText, error);
            // A failed rename keeps the inline editor open; the reason has to be
            // visible without a modal box (a modal here would also block tests).
            if (!ok && error && !error->isEmpty() && m_status)
                m_status->setText(*error);
            return ok;
        });
    m_model->setRemoveHandler([this](const QStringList& texts, QString* error) {
        return removeTags(texts, error);
    });

    m_table = new QTableView;
    m_table->setModel(m_model);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_table->setEditTriggers(QAbstractItemView::DoubleClicked
                             | QAbstractItemView::EditKeyPressed);
    m_table->verticalHeader()->setVisible(false);
    m_table->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    m_table->horizontalHeader()->setSectionResizeMode(DatasetMultiTagModel::TextColumn,
                                                       QHeaderView::Stretch);
    m_table->horizontalHeader()->setSectionResizeMode(DatasetMultiTagModel::CountColumn,
                                                       QHeaderView::Fixed);
    m_table->setColumnWidth(DatasetMultiTagModel::CountColumn, 74);
    m_table->setContextMenuPolicy(Qt::CustomContextMenu);
    root->addWidget(m_table, 1);

    m_status = new QLabel;
    m_status->setObjectName(QStringLiteral("datasetStatus"));
    root->addWidget(m_status);

    // The panel is embedded (the viewer's tag column), so it owns its layout
    // instead of being handed to a window frame.
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);
    outer->addWidget(content);
    content->setStyleSheet(uiStyleSheet());

    connect(m_scopeCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int) { applyScopeFromUi(); });
    connect(m_sortCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int index) {
                m_sortByOccurrence = index == 1;
                rebuild();
            });
    connect(m_reloadButton, &QToolButton::clicked, this, &DatasetMultiTagPanel::reload);

    auto* removeShortcut = new QShortcut(QKeySequence::Delete, m_table);
    removeShortcut->setContext(Qt::WidgetWithChildrenShortcut);
    connect(removeShortcut, &QShortcut::activated, this, &DatasetMultiTagPanel::removeSelected);

    auto* renameShortcut = new QShortcut(QKeySequence(Qt::Key_F2), m_table);
    renameShortcut->setContext(Qt::WidgetWithChildrenShortcut);
    connect(renameShortcut, &QShortcut::activated, this, &DatasetMultiTagPanel::renameSelected);

    connect(m_table, &QTableView::customContextMenuRequested, this, [this](const QPoint& pos) {
        const QModelIndex index = m_table->indexAt(pos);
        if (!index.isValid())
            return;
        QMenu menu(this);
        menu.setStyleSheet(commonui::menuSheet());
        QAction* renameAction =
            menu.addAction(svgicon::menuIcon(QStringLiteral(":/common/pen-line.svg")),
                           QStringLiteral("Rename…"));
        QAction* removeAction =
            menu.addAction(svgicon::menuIcon(QStringLiteral(":/common/trash.svg")),
                           QStringLiteral("Remove from all images"));
        QAction* chosen = menu.exec(m_table->viewport()->mapToGlobal(pos));
        if (chosen == renameAction) {
            m_table->setCurrentIndex(index);
            renameSelected();
        } else if (chosen == removeAction) {
            removeSelected();
        }
    });

    connect(m_table, &QTableView::doubleClicked, this, [this](const QModelIndex& index) {
        if (index.column() != DatasetMultiTagModel::TextColumn)
            return;
        m_table->setCurrentIndex(index);
        m_table->edit(index);
    });
}

bool DatasetMultiTagPanel::load(const QStringList& selection, const QStringList& all,
                                Scope scope)
{
    m_selection = selection;
    m_all = all;
    loadScope(scope, selection, all);
    return !m_lists.isEmpty();
}

void DatasetMultiTagPanel::loadScope(Scope scope, const QStringList& selection,
                                      const QStringList& all)
{
    m_selection = selection;
    m_all = all;
    m_scope = scope;
    const QStringList paths = scopePaths();
    {
        const QSignalBlocker blocker(m_scopeCombo);
        m_scopeCombo->setItemText(SelectionScope,
                                  QStringLiteral("Selection (%1)").arg(m_selection.size()));
        m_scopeCombo->setItemText(AllScope,
                                  QStringLiteral("All images (%1)").arg(m_all.size()));
        m_scopeCombo->setCurrentIndex(scope == SelectionScope ? SelectionScope : AllScope);
    }
    loadPaths(paths);
    rebuild();
}

void DatasetMultiTagPanel::loadPaths(const QStringList& imagePaths)
{
    m_loading = true;
    QApplication::setOverrideCursor(Qt::WaitCursor);
    m_lists.clear();
    QStringList seen;
    for (const QString& path : imagePaths) {
        const QString absolute = QFileInfo(path).absoluteFilePath();
        if (seen.contains(absolute.toCaseFolded()))
            continue;
        seen.append(absolute.toCaseFolded());
        auto list = std::make_shared<teTagList>();
        DatasetCaptionSource::readCaption(absolute, list.get());
        list->isSaved = true;
        m_lists.append({absolute, std::move(list)});
    }
    QApplication::restoreOverrideCursor();
    m_loading = false;
}

void DatasetMultiTagPanel::rebuild()
{
    QHash<QString, int> rowByText;
    QVector<MultiTagRow> rows;
    for (const auto& entry : m_lists) {
        teTagList* list = entry.second.get();
        const QVector<std::shared_ptr<teTag>> tags = list->getTags();
        for (const std::shared_ptr<teTag>& tag : tags) {
            if (!tag || tag->retired)
                continue;
            const QString text = static_cast<QString>(*tag);
            if (text.isEmpty())
                continue;
            int row = rowByText.value(text, -1);
            if (row < 0) {
                row = rows.size();
                rowByText.insert(text, row);
                rows.append(MultiTagRow{text, {}});
            }
            rows[row].links.append({list, tag});
        }
    }
    if (m_sortByOccurrence) {
        std::stable_sort(rows.begin(), rows.end(), [](const MultiTagRow& a,
                                                      const MultiTagRow& b) {
            if (a.links.size() != b.links.size())
                return a.links.size() > b.links.size();
            return QString::compare(a.text, b.text, Qt::CaseInsensitive) < 0;
        });
    } else {
        std::stable_sort(rows.begin(), rows.end(), [](const MultiTagRow& a,
                                                      const MultiTagRow& b) {
            return QString::compare(a.text, b.text, Qt::CaseInsensitive) < 0;
        });
    }
    m_model->setRows(rows);
    updateStatus();
}

QStringList DatasetMultiTagPanel::scopePaths() const
{
    if (m_scope == SelectionScope && !m_selection.isEmpty())
        return m_selection;
    return m_all;
}

void DatasetMultiTagPanel::applyScopeFromUi()
{
    if (m_loading)
        return;
    const int data = m_scopeCombo->currentData().toInt();
    loadScope(data == AllScope ? AllScope : SelectionScope, m_selection, m_all);
}

void DatasetMultiTagPanel::reload()
{
    if (m_lists.isEmpty() && scopePaths().isEmpty())
        return;
    loadPaths(scopePaths());
    rebuild();
}

void DatasetMultiTagPanel::updateScopes(const QStringList& selection,
                                         const QStringList& all)
{
    m_selection = selection;
    m_all = all;
    {
        const QSignalBlocker blocker(m_scopeCombo);
        m_scopeCombo->setItemText(SelectionScope,
                                  QStringLiteral("Selection (%1)").arg(m_selection.size()));
        m_scopeCombo->setItemText(AllScope,
                                  QStringLiteral("All images (%1)").arg(m_all.size()));
    }
    if (isVisible())
        reload();
}

void DatasetMultiTagPanel::setSelection(const QStringList& selection)
{
    const bool reloadSelection = m_scope == SelectionScope;
    m_selection = selection;
    const QSignalBlocker blocker(m_scopeCombo);
    m_scopeCombo->setItemText(SelectionScope,
                              QStringLiteral("Selection (%1)").arg(m_selection.size()));
    if (reloadSelection)
        loadScope(SelectionScope, m_selection, m_all);
}

bool DatasetMultiTagPanel::saveLists(const QSet<QString>& imagePaths, QString* error)
{
    for (const auto& entry : m_lists) {
        if (!imagePaths.contains(entry.first.toCaseFolded()))
            continue;
        QString writeError;
        if (!DatasetCaptionSource::writeCaption(entry.first, *entry.second, &writeError)) {
            if (error)
                *error = QStringLiteral("Could not write %1.\n%2")
                             .arg(QFileInfo(entry.first).fileName(), writeError);
            return false;
        }
        entry.second->isSaved = true;
    }
    return true;
}

bool DatasetMultiTagPanel::renameTag(const QString& oldText, const QString& newText,
                                      QString* error)
{
    const QString text = newText.trimmed();
    if (text.isEmpty() || text == oldText) {
        if (error)
            *error = QStringLiteral("The tag text did not change.");
        return false;
    }

    QSet<QString> touched;
    for (const auto& entry : m_lists) {
        teTagList* list = entry.second.get();
        const QVector<std::shared_ptr<teTag>> tags = list->getTags();
        for (const std::shared_ptr<teTag>& tag : tags) {
            if (!tag || tag->retired)
                continue;
            if (static_cast<QString>(*tag) != oldText)
                continue;
            list->edit(tag, text, true);
            touched.insert(entry.first.toCaseFolded());
        }
    }
    if (touched.isEmpty()) {
        if (error)
            *error = QStringLiteral("That tag is no longer in these images.");
        return false;
    }
    if (!saveLists(touched, error))
        return false;

    // This runs inside QAbstractItemModel::setData (the inline editor is still
    // open). Resetting the model there is what crashed other tables; let the
    // editor close first and rebuild on the next event-loop turn.
    QTimer::singleShot(0, this, [this] { rebuild(); });
    QStringList changed;
    for (const auto& entry : m_lists)
        if (touched.contains(entry.first.toCaseFolded()))
            changed.append(entry.first);
    emit captionsChanged(changed);
    return true;
}

bool DatasetMultiTagPanel::removeTags(const QStringList& texts, QString* error)
{
    if (texts.isEmpty())
        return false;
    const QSet<QString> wanted(texts.begin(), texts.end());
    QSet<QString> touched;
    for (const auto& entry : m_lists) {
        teTagList* list = entry.second.get();
        const QVector<std::shared_ptr<teTag>> tags = list->getTags();
        for (const std::shared_ptr<teTag>& tag : tags) {
            if (!tag || tag->retired)
                continue;
            if (!wanted.contains(static_cast<QString>(*tag)))
                continue;
            list->retire(tag);
            touched.insert(entry.first.toCaseFolded());
        }
    }
    if (touched.isEmpty())
        return false;
    if (!saveLists(touched, error))
        return false;

    // This runs inside QAbstractItemModel::setData (the inline editor is still
    // open). Resetting the model there is what crashed other tables; let the
    // editor close first and rebuild on the next event-loop turn.
    QTimer::singleShot(0, this, [this] { rebuild(); });
    QStringList changed;
    for (const auto& entry : m_lists)
        if (touched.contains(entry.first.toCaseFolded()))
            changed.append(entry.first);
    emit captionsChanged(changed);
    return true;
}

void DatasetMultiTagPanel::renameSelected()
{
    const QModelIndex index = m_table->currentIndex();
    if (!index.isValid())
        return;
    const QModelIndex textIndex =
        index.sibling(index.row(), DatasetMultiTagModel::TextColumn);
    m_table->setCurrentIndex(textIndex);
    m_table->edit(textIndex);
}

void DatasetMultiTagPanel::removeSelected()
{
    const QModelIndexList indexes = m_table->selectionModel()->selectedRows(DatasetMultiTagModel::TextColumn);
    if (indexes.isEmpty())
        return;
    QVector<int> rows;
    rows.reserve(indexes.size());
    for (const QModelIndex& index : indexes)
        rows.append(index.row());
    std::sort(rows.begin(), rows.end());

    QStringList texts;
    for (int row : rows)
        if (const MultiTagRow* entry = m_model->rowAt(row))
            texts.append(entry->text);
    if (texts.isEmpty())
        return;

    const bool confirmed = askConfirm(
        this, QStringLiteral("Remove tag"),
        QStringLiteral("Remove %1 tag(s) from every image in scope (%2 image(s))?\n\n"
                       "%3\n\nThis rewrites the caption files in place; the recycle "
                       "bin is not involved.")
            .arg(texts.size())
            .arg(m_lists.size())
            .arg(texts.join(QStringLiteral(", "))),
        QStringLiteral("Remove"), true);
    if (!confirmed)
        return;

    QString error;
    if (!m_model->removeTagRows(rows, &error)) {
        if (!error.isEmpty())
            showError(this, QStringLiteral("Remove tag"), error);
    }
}

void DatasetMultiTagPanel::updateStatus()
{
    if (!m_status)
        return;
    m_status->setText(QStringLiteral("%1 tag(s) · %2 image(s) in scope · %3")
                          .arg(m_model->rowCount())
                          .arg(m_lists.size())
                          .arg(m_scope == SelectionScope ? QStringLiteral("selection")
                                                         : QStringLiteral("whole dataset")));
}

} // namespace datasetkit
