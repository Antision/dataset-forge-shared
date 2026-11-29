#include "dirtreemodel.h"

#include <QApplication>
#include <QCollator>
#include <QDir>
#include <QFileInfo>
#include <QStyle>

#include <algorithm>

#ifdef Q_OS_WIN
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

namespace datasetkit {

namespace {

QString normalizedFolder(const QString& path)
{
    QString clean = QDir::cleanPath(QDir::fromNativeSeparators(path));
    if (clean.size() == 2 && clean.endsWith(QLatin1Char(':')))
        clean += QLatin1Char('/');
    return clean;
}

bool isDrivePath(const QString& path)
{
    return path.size() == 3 && path.at(1) == QLatin1Char(':')
           && path.at(2) == QLatin1Char('/');
}

QString driveLabel(const QString& rootPath)
{
#ifdef Q_OS_WIN
    const UINT type = GetDriveTypeW(reinterpret_cast<LPCWSTR>(rootPath.utf16()));
    switch (type) {
    case DRIVE_REMOVABLE: return QStringLiteral("%1  (removable)").arg(rootPath.left(2));
    case DRIVE_REMOTE:    return QStringLiteral("%1  (network)").arg(rootPath.left(2));
    case DRIVE_CDROM:     return QStringLiteral("%1  (optical)").arg(rootPath.left(2));
    default:              return rootPath.left(2);
    }
#else
    return rootPath;
#endif
}

} // namespace

DirectoryTreeModel::DirectoryTreeModel(QObject* parent)
    : QAbstractItemModel(parent)
    , m_root(std::make_unique<Node>())
{
    loadDrives();
}

DirectoryTreeModel::~DirectoryTreeModel() = default;

void DirectoryTreeModel::loadDrives()
{
    Node* root = m_root.get();
    if (root->loaded)
        return;
    root->loaded = true;

    QCollator collator;
    collator.setNumericMode(true);

    QVector<QFileInfo> drives;
    for (const QFileInfo& info : QDir::drives()) {
#ifdef Q_OS_WIN
        const UINT type = GetDriveTypeW(
            reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(info.absoluteFilePath()).utf16()));
        if (type == DRIVE_NO_ROOT_DIR || type == DRIVE_UNKNOWN)
            continue;
#endif
        drives.append(info);
    }
    std::sort(drives.begin(), drives.end(), [&collator](const QFileInfo& a, const QFileInfo& b) {
        return collator.compare(a.absoluteFilePath(), b.absoluteFilePath()) < 0;
    });

    for (const QFileInfo& info : drives) {
        auto node = std::make_unique<Node>();
        node->path = normalizedFolder(info.absoluteFilePath());
        node->name = driveLabel(node->path);
        node->isDrive = true;
        node->parent = root;
        root->children.push_back(std::move(node));
    }
}

QStringList DirectoryTreeModel::scanFolders(const QString& path) const
{
    QStringList names;
#ifdef Q_OS_WIN
    QString native = QDir::toNativeSeparators(path);
    if (native.endsWith(QLatin1Char('\\')))
        native.chop(1);                  // a drive root already ends with a separator
    const QString pattern = native + QStringLiteral("\\*");
    WIN32_FIND_DATAW data;
    HANDLE handle = FindFirstFileExW(
        reinterpret_cast<LPCWSTR>(pattern.utf16()), FindExInfoBasic, &data,
        FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (handle != INVALID_HANDLE_VALUE) {
        do {
            const QString name = QString::fromWCharArray(data.cFileName);
            if (name == QLatin1String(".") || name == QLatin1String(".."))
                continue;
            if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
                continue;
            if (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
                continue;
            // Hidden directories are listed on purpose: %TEMP% lives under the
            // hidden AppData, and a dataset can sit below any hidden parent.
            // Only noise that can never be a destination is dropped.
            if (name.startsWith(QLatin1Char('.'))
                || name.startsWith(QLatin1Char('$'))
                || name.compare(QStringLiteral("System Volume Information"),
                                Qt::CaseInsensitive) == 0)
                continue;
            names.append(name);
        } while (FindNextFileW(handle, &data));
        FindClose(handle);
    }
#else
    const QFileInfoList infos = QDir(path).entryInfoList(
        QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const QFileInfo& info : infos) {
        if (info.isHidden() || info.isSymLink())
            continue;
        names.append(info.fileName());
    }
#endif

    QCollator collator;
    collator.setNumericMode(true);
    collator.setCaseSensitivity(Qt::CaseInsensitive);
    std::sort(names.begin(), names.end(), [&collator](const QString& a, const QString& b) {
        return collator.compare(a, b) < 0;
    });
    return names;
}

DirectoryTreeModel::Node* DirectoryTreeModel::nodeFor(const QModelIndex& index) const
{
    if (!index.isValid())
        return m_root.get();
    return static_cast<Node*>(index.internalPointer());
}

QModelIndex DirectoryTreeModel::indexForNode(Node* node) const
{
    if (!node || node == m_root.get())
        return QModelIndex();
    Node* parent = node->parent;
    if (!parent)
        return QModelIndex();
    for (int row = 0; row < int(parent->children.size()); ++row) {
        if (parent->children[size_t(row)].get() == node)
            return createIndex(row, 0, node);
    }
    return QModelIndex();
}

QModelIndex DirectoryTreeModel::index(int row, int column, const QModelIndex& parent) const
{
    if (column != 0 || row < 0)
        return QModelIndex();
    Node* parentNode = nodeFor(parent);
    if (!parentNode || row >= int(parentNode->children.size()))
        return QModelIndex();
    return createIndex(row, column, parentNode->children[size_t(row)].get());
}

QModelIndex DirectoryTreeModel::parent(const QModelIndex& child) const
{
    if (!child.isValid())
        return QModelIndex();
    Node* node = nodeFor(child);
    if (!node || !node->parent)
        return QModelIndex();
    return indexForNode(node->parent);
}

int DirectoryTreeModel::rowCount(const QModelIndex& parent) const
{
    if (parent.column() > 0)
        return 0;
    Node* node = nodeFor(parent);
    return node && node->loaded ? int(node->children.size()) : 0;
}

int DirectoryTreeModel::columnCount(const QModelIndex& parent) const
{
    Q_UNUSED(parent);
    return 1;
}

QVariant DirectoryTreeModel::data(const QModelIndex& index, int role) const
{
    Node* node = nodeFor(index);
    if (!node || node == m_root.get())
        return QVariant();
    switch (role) {
    case Qt::DisplayRole:
        return node->name;
    case Qt::DecorationRole: {
        static const QIcon driveIcon =
            QApplication::style()->standardIcon(QStyle::SP_DriveHDIcon);
        static const QIcon folderIcon =
            QApplication::style()->standardIcon(QStyle::SP_DirIcon);
        return node->isDrive ? driveIcon : folderIcon;
    }
    case Qt::ToolTipRole:
        return QDir::toNativeSeparators(node->path);
    default:
        return QVariant();
    }
}

bool DirectoryTreeModel::hasChildren(const QModelIndex& parent) const
{
    Node* node = nodeFor(parent);
    if (!node)
        return false;
    if (!node->loaded)
        return true;                     // optimistic: show the expander
    return !node->children.empty();
}

bool DirectoryTreeModel::canFetchMore(const QModelIndex& parent) const
{
    Node* node = nodeFor(parent);
    return node && !node->loaded;
}

void DirectoryTreeModel::fetchMore(const QModelIndex& parent)
{
    Node* node = nodeFor(parent);
    if (!node || node->loaded)
        return;
    const QStringList names = scanFolders(node->path);
    if (!names.isEmpty())
        beginInsertRows(parent, 0, int(names.size()) - 1);
    node->loaded = true;
    for (const QString& name : names) {
        auto child = std::make_unique<Node>();
        child->path = QDir(node->path).absoluteFilePath(name);
        child->name = name;
        child->parent = node;
        node->children.push_back(std::move(child));
    }
    if (!names.isEmpty())
        endInsertRows();
}

QString DirectoryTreeModel::pathForIndex(const QModelIndex& index) const
{
    Node* node = nodeFor(index);
    if (!node || node == m_root.get())
        return QString();
    return node->path;
}

void DirectoryTreeModel::refresh(const QModelIndex& index)
{
    Node* node = nodeFor(index);
    if (!node)
        return;
    beginResetModel();
    node->children.clear();
    node->loaded = false;
    endResetModel();
}

QModelIndex DirectoryTreeModel::indexForPath(const QString& path)
{
    const QString clean = normalizedFolder(path);
    if (clean.isEmpty())
        return QModelIndex();

    QStringList parts = clean.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    if (parts.isEmpty())
        return QModelIndex();

    // Drive row.
    QModelIndex current;
    int driveRow = -1;
    for (int row = 0; row < int(m_root->children.size()); ++row) {
        const QString drivePath = m_root->children[size_t(row)]->path;
        if (drivePath.left(2).compare(parts.first(), Qt::CaseInsensitive) == 0) {
            driveRow = row;
            break;
        }
    }
    if (driveRow < 0)
        return QModelIndex();
    current = index(driveRow, 0, QModelIndex());

    for (int i = 1; i < parts.size(); ++i) {
        if (!current.isValid())
            return QModelIndex();
        if (canFetchMore(current))
            fetchMore(current);
        const QModelIndex parentIndex = current;
        bool found = false;
        for (int row = 0; row < rowCount(parentIndex); ++row) {
            const QModelIndex candidate = index(row, 0, parentIndex);
            if (candidate.data(Qt::DisplayRole).toString().compare(parts.at(i),
                                                                  Qt::CaseInsensitive) == 0) {
                current = candidate;
                found = true;
                break;
            }
        }
        if (!found)
            return QModelIndex();
    }
    return current;
}

} // namespace datasetkit
