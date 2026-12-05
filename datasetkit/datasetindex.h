#ifndef DATASETINDEX_H
#define DATASETINDEX_H

/**
 * @file datasetindex.h
 * @brief Recursive dataset scan (DS-02): images, captions and what is missing.
 *
 * The scan itself does **no file modification** and never touches `.npz`. It is
 * the input of every later step (issue report, fix plan, rename/move dialog), so
 * a plan can always be reviewed before anything on disk changes.
 */

#include "datasettypes.h"

#include <QHash>
#include <QVector>

namespace datasetkit {

class DatasetIndex
{
public:
    DatasetIndex() = default;

    /**
     * @brief Scans `root`, recursively unless `recursive` is false.
     *
     * Skipped: hidden entries, `.git`, `__pycache__`, the manager's own
     * `.dataset_forge` folder and reparse points (junctions can loop).
     * In the non-recursive mode the direct subfolders are collected in
     * folders() and shown as cards, so the browser can walk the tree without
     * loading every picture underneath.
     * Returns false and sets `error` when the directory cannot be read.
     */
    bool scan(const QString& root, bool recursive, QString* error = nullptr);
    bool scan(const QString& root, QString* error = nullptr)
    {
        return scan(root, true, error);
    }
    void clear();

    bool isEmpty() const { return m_images.isEmpty(); }
    const QString& root() const { return m_root; }
    /// Everything found (images, captions and other files), scan order.
    const QVector<DatasetEntry>& entries() const { return m_entries; }
    /// Images only; the browser model indexes this vector.
    const QVector<DatasetEntry>& images() const { return m_images; }
    const QVector<DatasetEntry>& captions() const { return m_captions; }
    /// Direct subfolders (only filled by a non-recursive scan).
    const QVector<DatasetFolder>& folders() const { return m_folders; }
    bool recursive() const { return m_recursive; }

    int imageCount() const { return m_images.size(); }
    int missingCaptionCount() const;
    int emptyCaptionCount() const;
    /// Images whose caption is either absent or has no visible text.
    int noCaptionCount() const { return missingCaptionCount() + emptyCaptionCount(); }
    /// Captions with no image of the same stem in the same folder.
    int orphanCaptionCount() const;
    /// True when this caption has no matching image ("Caption only" filter).
    bool captionIsOrphan(const DatasetEntry& caption) const;

    /// Image at an index of images(), or nullptr.
    const DatasetEntry* imageAt(int index) const;
    /// Caption at an index of captions(), or nullptr.
    const DatasetEntry* captionAt(int index) const;
    /// Index of an image path inside images(), or -1.
    int imageIndexForPath(const QString& path) const;

    /// The caption entry for an image, or nullptr.
    const DatasetEntry* captionFor(const DatasetEntry& image) const;

    /// All caption files that pair with `imagePath` (usually one).
    QStringList captionPathsForImage(const QString& imagePath) const;
    /// The image whose caption is `captionPath`, or nullptr.
    const DatasetEntry* imageForCaption(const QString& captionPath) const;

    /// True when an image with this stem exists in that folder (used for the
    /// cross-folder duplicate check).
    bool hasImageStem(const QString& folderKey, const QString& stemKey) const;

    /// Reads a caption the same way the manager does: a file with only
    /// whitespace counts as empty.
    static bool captionTextIsEmpty(const QString& captionPath);

private:
    void scanDirectory(const QString& dir, const QString& relFolder,
                       QHash<QString, int>* dirSeen, QString* error, int depth);
    void pairCaptions();

    QString m_root;
    QVector<DatasetEntry> m_entries;
    QVector<DatasetEntry> m_images;
    QVector<DatasetEntry> m_captions;
    QVector<DatasetFolder> m_folders;
    bool m_recursive = true;

    /// folderKey + '\x1f' + stemKey -> index in m_captions
    QHash<QString, int> m_captionByStem;
    /// same key -> index in m_images
    QHash<QString, int> m_imageByStem;
    /// case folded absolute path -> index in m_images
    QHash<QString, int> m_imageByPath;
};

} // namespace datasetkit

#endif // DATASETINDEX_H
