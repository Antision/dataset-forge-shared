#ifndef DATASETPROMPT_H
#define DATASETPROMPT_H

/**
 * @file datasetprompt.h
 * @brief Dark prompts used by the shared dataset windows (DS-08 / DS-12).
 *
 * QMessageBox paints white on white on this UI on some machines (see tqe's
 * litemessage.h). These helpers use the same LiteWindow chrome as the rest of
 * the suite and are shared by both programs, so the dataset windows do not have
 * to depend on a program-private prompt.
 */

#include <QString>
#include <QStringList>

class QWidget;

namespace datasetkit {

enum class SaveChoice {
    Save,
    Discard,
    Cancel
};

/// Save / Discard / Cancel for an image with unsaved tag edits (DS-12).
SaveChoice askSaveDiscard(QWidget* owner, const QString& imageName,
                          const QString& detail = QString());

struct RemovePromptResult {
    bool accepted = false;
    bool permanent = false;
};

/**
 * @brief Removal confirmation for a group of files (DS-08).
 *
 * `recycleAvailable == false` switches the text to the red "will be deleted
 * permanently" warning and the accept button to `Delete permanently`.
 */
RemovePromptResult askRemove(QWidget* owner, const QStringList& files,
                             bool recycleAvailable, const QString& detail = QString());

/**
 * @brief Generic two-button confirmation (Cancel first, accept last).
 *
 * `danger` paints the accept button red and keeps the default on Cancel - the
 * multi tag list uses it before rewriting every caption in scope.
 */
bool askConfirm(QWidget* owner, const QString& title, const QString& text,
                const QString& acceptLabel, bool danger = false);

/// Red warning with one OK button (failed move, unreadable dataset, ...).
void showError(QWidget* owner, const QString& title, const QString& text);
void showWarning(QWidget* owner, const QString& title, const QString& text);
void showInfo(QWidget* owner, const QString& title, const QString& text);

} // namespace datasetkit

#endif // DATASETPROMPT_H
