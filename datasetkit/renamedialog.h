#ifndef RENAMEDIALOG_H
#define RENAMEDIALOG_H

/**
 * @file renamedialog.h
 * @brief The rename popup of the dataset manager (DS-05).
 *
 * A LiteWidget (no title bar): base name with auto paste, a separate extension
 * field, an "auto paste" check box, OK/Cancel. Clicking outside closes it
 * **without renaming**; Enter or OK applies. A conflict or an illegal name is
 * reported inside the dialog and keeps it open (I-1).
 */

#include "litewidget.h"

#include <functional>

class AutoPasteLineEdit;
class QCheckBox;
class QLabel;
class QLineEdit;

namespace datasetkit {

class RenameDialog : public LiteWidget
{
    Q_OBJECT
public:
    /// Returns true when the rename was applied; fills `error` otherwise.
    using AcceptCallback =
        std::function<bool(const QString& baseName, const QString& suffix, QString* error)>;

    explicit RenameDialog(QWidget* parent = nullptr);

    /**
     * @brief Fills the dialog for one image.
     *
     * `summary` is the "2 files will follow" line; `onAccept` performs the
     * rename (the dialog itself never touches the disk).
     */
    void setup(const QString& imagePath, const QString& summary, bool autoPasteChecked,
               AcceptCallback onAccept);
    /// Same dialog for a folder: no extension field, base name only.
    void setupFolder(const QString& folderPath, const QString& summary,
                     bool autoPasteChecked, AcceptCallback onAccept);

    void setAutoPasteChecked(bool checked);
    bool autoPasteChecked() const;

    /// Shows the dialog and waits. True when the rename was applied.
    bool run();

    /// DS-05 selection rule: everything before the first `,` `.` `_` or space;
    /// the whole name when there is no separator or it is the first character.
    static int prefixSelectionLength(const QString& baseName);

signals:
    void autoPasteChanged(bool checked);
    /// Emitted once when the dialog goes away (applied or not).
    void finished(bool accepted);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;

private:
    void apply();
    void showInlineError(const QString& text);

    AutoPasteLineEdit* m_baseEdit = nullptr;
    QLineEdit* m_suffixEdit = nullptr;
    QCheckBox* m_autoPaste = nullptr;
    QLabel* m_errorLabel = nullptr;
    QLabel* m_titleLabel = nullptr;
    QLabel* m_summaryLabel = nullptr;
    QLabel* m_suffixLabel = nullptr;
    AcceptCallback m_onAccept;
    QString m_originalSuffix;
    bool m_filterInstalled = false;
    bool m_folderMode = false;
    bool m_accepted = false;
    bool m_finishedEmitted = false;
};

} // namespace datasetkit

#endif // RENAMEDIALOG_H
