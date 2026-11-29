#ifndef DATASETMANIFEST_H
#define DATASETMANIFEST_H

/**
 * @file datasetmanifest.h
 * @brief The audit trail of every dataset file operation (DS-02 / DS-07).
 *
 * Each applied plan writes one JSON file under `<root>/.dataset_forge/`:
 * what was requested, what was done, what was skipped and where the files went.
 * The folder starts with a dot, and the scanner skips dot folders, so the
 * manifest can never show up as a dataset entry itself.
 */

#include <QJsonObject>
#include <QString>

namespace datasetkit {

/// `<root>/.dataset_forge`, created when missing.
QString manifestDirectory(const QString& root);

/**
 * @brief Writes `body` as `<root>/.dataset_forge/<operation>-<timestamp>.json`.
 *
 * `body` is wrapped with `operation`, `root`, `started`/`finished` and a schema
 * version, so a manifest can be read without knowing which code wrote it.
 * Returns false (and the error) when the file could not be committed.
 */
bool writeManifest(const QString& root, const QString& operation,
                   const QJsonObject& body, QString* path = nullptr,
                   QString* error = nullptr);

/// ISO timestamp used in manifest names (`20261127-200501`).
QString manifestTimestamp();

} // namespace datasetkit

#endif // DATASETMANIFEST_H
