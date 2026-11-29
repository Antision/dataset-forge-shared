#include "datasetcaptionsource.h"

#include "datasettypes.h"
#include "tag.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QTextStream>

namespace datasetkit {

namespace {

constexpr int kMaxCachedLists = 16;

QString pathKey(const QString& imagePath)
{
    return QFileInfo(imagePath).absoluteFilePath().toCaseFolded();
}

} // namespace

DatasetCaptionSource::DatasetCaptionSource() = default;

DatasetCaptionSource::~DatasetCaptionSource()
{
    // The handler only forwards "this list is going away"; it is safe even while
    // the owning view is being destroyed (the view clears its pointer itself).
    clear();
}

QString DatasetCaptionSource::captionPathFor(const QString& imagePath) const
{
    return ::datasetkit::captionPathFor(imagePath);
}

teTagList* DatasetCaptionSource::open(const QString& imagePath)
{
    const QString key = pathKey(imagePath);
    const auto it = m_lists.find(key);
    if (it != m_lists.end()) {
        it.value().used = ++m_tick;
        return it.value().list.get();
    }

    Entry entry;
    entry.used = ++m_tick;
    entry.list = std::make_shared<teTagList>();
    readCaption(imagePath, entry.list.get());
    teTagList* list = entry.list.get();
    m_lists.insert(key, std::move(entry));
    trim(key);
    return list;
}

bool DatasetCaptionSource::save(const QString& imagePath, teTagList& list)
{
    const auto it = m_lists.find(pathKey(imagePath));
    if (it == m_lists.end() || it.value().list.get() != &list)
        return false;
    if (list.isSaved)
        return true;
    m_lastError.clear();
    if (!writeCaption(imagePath, list, &m_lastError))
        return false;
    list.isSaved = true;
    return true;
}

void DatasetCaptionSource::drop(const QString& imagePath)
{
    const QString key = pathKey(imagePath);
    const auto it = m_lists.find(key);
    if (it == m_lists.end())
        return;
    // Notify while the list is still alive: the view holds a raw pointer.
    notifyListGone(it.value().list.get());
    m_lists.erase(it);
}

void DatasetCaptionSource::clear()
{
    for (auto it = m_lists.begin(); it != m_lists.end(); ++it)
        notifyListGone(it.value().list.get());
    m_lists.clear();
}

void DatasetCaptionSource::trim(const QString& keepKey)
{
    while (m_lists.size() > kMaxCachedLists) {
        QString oldestKey;
        quint64 oldest = ~quint64(0);
        for (auto it = m_lists.constBegin(); it != m_lists.constEnd(); ++it) {
            if (it.key() == keepKey)
                continue;
            if (it.value().used < oldest) {
                oldest = it.value().used;
                oldestKey = it.key();
            }
        }
        if (oldestKey.isEmpty())
            break;
        const auto it = m_lists.find(oldestKey);
        notifyListGone(it.value().list.get());
        m_lists.erase(it);
    }
}

void DatasetCaptionSource::readCaption(const QString& imagePath, teTagList* list)
{
    if (!list)
        return;
    list->isTagsLoaded = true;
    list->isSaved = true;
    const QString captionPath = ::datasetkit::captionPathFor(imagePath);
    QFile file(captionPath);
    if (!file.exists())
        return;                          // a fresh dataset image has no caption yet
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return;                          // unreadable: show it as empty, never write it back

    QTextStream in(&file);
    in.setEncoding(QStringConverter::Utf8);
    const QString content = in.readAll();
    file.close();

    const auto pieces = splitTextToPieces(content);
    for (const auto& piece : pieces) {
        if (!piece.text.isEmpty())
            list->initialize_push_back(piece.text, piece.sentence);
    }
    // Loading is not editing.
    list->isSaved = true;
}

bool DatasetCaptionSource::writeCaption(const QString& imagePath, teTagList& list,
                                        QString* error)
{
    const QString text = serializePieces(list.size(), [&](int i) -> std::shared_ptr<teTag> {
        return list.shareAt(i);
    }, true);

    const QString captionPath = ::datasetkit::captionPathFor(imagePath);
    QSaveFile file(captionPath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        if (error)
            *error = QStringLiteral("Cannot write %1: %2")
                         .arg(QDir::toNativeSeparators(captionPath), file.errorString());
        return false;
    }
    const QByteArray data = text.toUtf8();
    if (file.write(data) != data.size() || !file.commit()) {
        if (error)
            *error = QStringLiteral("Cannot commit %1: %2")
                         .arg(QDir::toNativeSeparators(captionPath), file.errorString());
        return false;
    }
    return true;
}

} // namespace datasetkit
