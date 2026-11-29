#include "datasetprompt.h"

#include "datasetstyle.h"
#include "litewindow.h"

#include <QDir>
#include <QEventLoop>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QVBoxLayout>

namespace datasetkit {

namespace {

int showPrompt(QWidget* owner, const QString& title, const QString& text,
               const QVector<QPair<QString, int>>& buttons, int defaultIndex,
               bool dangerAccept)
{
    LiteWindow window(owner);
    window.setWindowTitle(title);
    window.setGeometryKey(QStringLiteral("datasetPrompt") + title);

    auto* content = new QWidget;
    content->setObjectName(QStringLiteral("datasetPromptBody"));
    auto* root = new QVBoxLayout(content);
    root->setContentsMargins(18, 16, 18, 14);
    root->setSpacing(14);

    auto* textLabel = new QLabel(text);
    textLabel->setWordWrap(true);
    textLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    root->addWidget(textLabel);

    auto* buttonRow = new QHBoxLayout;
    buttonRow->addStretch(1);
    int result = 0;
    QEventLoop loop;
    QObject::connect(&window, &LiteWindow::closed, &loop, &QEventLoop::quit);
    for (int i = 0; i < buttons.size(); ++i) {
        auto* button = new QPushButton(buttons.at(i).first);
        // Danger styling follows the destructive action (always last here),
        // not the default button — the default must stay on Cancel.
        if (dangerAccept && i == buttons.size() - 1) {
            button->setObjectName(QStringLiteral("dangerButton"));
            button->setStyleSheet(QStringLiteral(
                "QPushButton#dangerButton{background:#4a1717;border-color:#d0342c;color:#ffdddd;}"));
        }
        buttonRow->addWidget(button);
        if (i == defaultIndex) {
            button->setDefault(true);
            button->setFocus();
        }
        const int value = buttons.at(i).second;
        QObject::connect(button, &QPushButton::clicked, &window, [&, value] {
            result = value;
            loop.quit();
        });
    }
    root->addLayout(buttonRow);

    window.setContentWidget(content);
    content->setStyleSheet(uiStyleSheet()
                           + QStringLiteral("#datasetPromptBody{background:#161616;}"));
    window.resize(480, window.sizeHint().height());
    window.show();
    liteRaiseOnTop(&window);
    loop.exec();
    window.hide();
    return result;
}

QString fileListSummary(const QStringList& files)
{
    QStringList names;
    const int shown = qMin(files.size(), 8);
    for (int i = 0; i < shown; ++i)
        names.append(QDir::toNativeSeparators(files.at(i)));
    if (files.size() > shown)
        names.append(QStringLiteral("... and %1 more").arg(files.size() - shown));
    return names.join(QLatin1Char('\n'));
}

} // namespace

SaveChoice askSaveDiscard(QWidget* owner, const QString& imageName, const QString& detail)
{
    QString text = QStringLiteral("\"%1\" has unsaved tag changes.").arg(imageName);
    if (!detail.isEmpty())
        text += QLatin1Char('\n') + detail;
    const int result = showPrompt(owner, QStringLiteral("Unsaved changes"), text,
                                  {{QStringLiteral("Cancel"), 0},
                                   {QStringLiteral("Discard"), 2},
                                   {QStringLiteral("Save"), 1}},
                                  2, false);
    switch (result) {
    case 1: return SaveChoice::Save;
    case 2: return SaveChoice::Discard;
    default: return SaveChoice::Cancel;
    }
}

RemovePromptResult askRemove(QWidget* owner, const QStringList& files,
                             bool recycleAvailable, const QString& detail)
{
    RemovePromptResult result;
    QString text;
    if (recycleAvailable) {
        text = QStringLiteral("Move %1 file(s) to the recycle bin?\n\n%2")
                   .arg(files.size())
                   .arg(fileListSummary(files));
    } else {
        text = QStringLiteral(
                   "The recycle bin is not available for this folder.\n"
                   "The following %1 file(s) will be deleted permanently:\n\n%2")
                   .arg(files.size())
                   .arg(fileListSummary(files));
    }
    if (!detail.isEmpty())
        text += QStringLiteral("\n\n") + detail;
    // The destructive button must never be the focused default: an accidental
    // Space/Enter on a permanent-delete prompt has no undo.
    const int answer = showPrompt(
        owner, recycleAvailable ? QStringLiteral("Remove") : QStringLiteral("Delete permanently"),
        text,
        {{QStringLiteral("Cancel"), 0},
         {recycleAvailable ? QStringLiteral("Remove") : QStringLiteral("Delete permanently"), 1}},
        recycleAvailable ? 1 : 0, !recycleAvailable);
    result.accepted = answer == 1;
    result.permanent = !recycleAvailable;
    return result;
}

bool askConfirm(QWidget* owner, const QString& title, const QString& text,
                const QString& acceptLabel, bool danger)
{
    const int answer = showPrompt(
        owner, title, text,
        {{QStringLiteral("Cancel"), 0}, {acceptLabel, 1}}, 0, danger);
    return answer == 1;
}

void showError(QWidget* owner, const QString& title, const QString& text)
{
    showPrompt(owner, title, text, {{QStringLiteral("OK"), 1}}, 0, false);
}

void showWarning(QWidget* owner, const QString& title, const QString& text)
{
    showPrompt(owner, title, text, {{QStringLiteral("OK"), 1}}, 0, false);
}

void showInfo(QWidget* owner, const QString& title, const QString& text)
{
    showPrompt(owner, title, text, {{QStringLiteral("OK"), 1}}, 0, false);
}

} // namespace datasetkit
