#ifndef DATASETFIXER_H
#define DATASETFIXER_H

/**
 * @file datasetfixer.h
 * @brief The auto-fixable subset of the issue report (DS-02).
 *
 * Only fixes that cannot lose data are planned here: a rename whose target is
 * checked to be free. Anything that needs a decision (which of two images keeps
 * the name, what a new name should be) is reported and left to the user.
 *
 * Apply is all-or-nothing: the whole plan is validated before the first rename,
 * and a failure rolls every completed rename back.
 */

#include "datasetissues.h"

#include <QJsonObject>
#include <QString>
#include <QVector>

namespace datasetkit {

struct FixAction {
    IssueKind kind = IssueKind::NonStandardImageExt;
    QString source;
    QString target;
};

struct FixPlan {
    QString root;
    QVector<FixAction> actions;
    QStringList skipped;      ///< "why this issue was not planned" notes

    bool isEmpty() const { return actions.isEmpty(); }
};

class DatasetFixer
{
public:
    static FixPlan plan(const DatasetIndex& index, const QVector<Issue>& issues);

    /**
     * @brief Applies (or only validates, with `dryRun`) a plan.
     *
     * `manifest` receives the JSON body written next to the dataset. On failure
     * `error` explains which action failed; nothing is left half-applied.
     */
    static bool apply(const FixPlan& plan, bool dryRun, QJsonObject* manifest,
                      QString* error = nullptr);

    /// Renames one file and verifies the result. Used by apply() and by the
    /// rename dialog (which needs the same safety for a single group).
    static bool renameFile(const QString& source, const QString& target,
                           QString* error = nullptr);
};

} // namespace datasetkit

#endif // DATASETFIXER_H
