#ifndef DATASETCAPTIONSOURCE_H
#define DATASETCAPTIONSOURCE_H

/**
 * @file datasetcaptionsource.h
 * @brief CaptionSource for images on disk: reads/writes `<image stem>.txt`.
 *
 * The tag view needs a `teTagList*` that stays alive while it is shown (undo
 * history belongs to that list). This source keeps one list per visited image in
 * a small LRU, loads it from the caption file on first use and writes it back
 * atomically (UTF-8, no BOM) on save.
 */

#include "tagviewcontracts.h"

#include <QHash>
#include <QString>

#include <memory>

class teTagList;

namespace datasetkit {

class DatasetCaptionSource : public CaptionSource
{
public:
    DatasetCaptionSource();
    ~DatasetCaptionSource() override;

    teTagList* open(const QString& imagePath) override;
    bool save(const QString& imagePath, teTagList& list) override;
    QString captionPathFor(const QString& imagePath) const override;

    /// Why the last save() failed (empty when it worked).
    QString lastError() const { return m_lastError; }

    /// Forgets one image (discard edits / file was renamed or removed).
    void drop(const QString& imagePath);
    void clear();

    /// Reads `<stem>.txt` into `list`, replacing what it had.
    static void readCaption(const QString& imagePath, teTagList* list);
    /// Writes `list` as the caption of `imagePath`; true when it reached disk.
    static bool writeCaption(const QString& imagePath, teTagList& list,
                             QString* error = nullptr);

private:
    struct Entry {
        std::shared_ptr<teTagList> list;
        quint64 used = 0;
    };

    void trim(const QString& keepKey);

    QHash<QString, Entry> m_lists;
    quint64 m_tick = 0;
    QString m_lastError;
};

} // namespace datasetkit

#endif // DATASETCAPTIONSOURCE_H
