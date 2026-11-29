#include "renamedialog.h"

#include "autopastelineedit.h"
#include "datasetstyle.h"

#include <QApplication>
#include <QCheckBox>
#include <QEventLoop>
#include <QFileInfo>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QMouseEvent>
#include <QSignalBlocker>
#include <QLineEdit>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>

namespace datasetkit {

RenameDialog::RenameDialog(QWidget* parent)
    : LiteWidget(parent)
{
    setWindowTitle(QStringLiteral("Rename"));

    auto* content = new QWidget;
    content->setObjectName(QStringLiteral("datasetBody"));
    auto* root = new QVBoxLayout(content);
    root->setContentsMargins(16, 14, 16, 12);
    root->setSpacing(10);

    m_titleLabel = new QLabel(QStringLiteral("Rename image"));
    QFont titleFont = m_titleLabel->font();
    titleFont.setBold(true);
    titleFont.setPointSizeF(titleFont.pointSizeF() + 1.0);
    m_titleLabel->setFont(titleFont);
    root->addWidget(m_titleLabel);

    m_summaryLabel = new QLabel;
    m_summaryLabel->setObjectName(QStringLiteral("datasetHint"));
    m_summaryLabel->setWordWrap(true);
    root->addWidget(m_summaryLabel);

    auto* grid = new QGridLayout;
    grid->setHorizontalSpacing(10);
    grid->setVerticalSpacing(8);
    grid->addWidget(new QLabel(QStringLiteral("Name")), 0, 0);

    m_baseEdit = new AutoPasteLineEdit;
    m_baseEdit->setInputMode(AutoPasteLineEdit::InputMode::Text);
    m_baseEdit->setPathAcceptor([](const QString& text) {
        return !text.isEmpty() && !text.contains(QLatin1Char('\n'));
    });
    m_baseEdit->setMinimumWidth(260);
    grid->addWidget(m_baseEdit, 0, 1);

    m_suffixLabel = new QLabel(QStringLiteral("Extension"));
    grid->addWidget(m_suffixLabel, 1, 0);
    m_suffixEdit = new QLineEdit;
    m_suffixEdit->setMaxLength(8);
    m_suffixEdit->setPlaceholderText(QStringLiteral("keep"));
    m_suffixEdit->setToolTip(QStringLiteral("1-8 letters or digits; empty keeps the current one"));
    grid->addWidget(m_suffixEdit, 1, 1);
    root->addLayout(grid);

    m_autoPaste = new QCheckBox(QStringLiteral("auto paste"));
    root->addWidget(m_autoPaste);
    connect(m_autoPaste, &QCheckBox::toggled, this, &RenameDialog::autoPasteChanged);

    m_errorLabel = new QLabel;
    m_errorLabel->setObjectName(QStringLiteral("datasetError"));
    m_errorLabel->setWordWrap(true);
    m_errorLabel->hide();
    root->addWidget(m_errorLabel);

    auto* buttons = new QHBoxLayout;
    buttons->addStretch(1);
    auto* cancel = new QPushButton(QStringLiteral("Cancel"));
    auto* ok = new QPushButton(QStringLiteral("OK"));
    ok->setDefault(true);
    buttons->addWidget(cancel);
    buttons->addWidget(ok);
    root->addLayout(buttons);

    connect(cancel, &QPushButton::clicked, this, &QWidget::hide);
    connect(ok, &QPushButton::clicked, this, &RenameDialog::apply);
    connect(m_baseEdit, &QLineEdit::returnPressed, this, &RenameDialog::apply);
    connect(m_suffixEdit, &QLineEdit::returnPressed, this, &RenameDialog::apply);

    content->setStyleSheet(uiStyleSheet());
    setContentWidget(content);
    resize(460, 250);
}

void RenameDialog::setup(const QString& imagePath, const QString& summary,
                         bool autoPasteChecked, AcceptCallback onAccept)
{
    m_onAccept = std::move(onAccept);
    m_folderMode = false;
    m_titleLabel->setText(QStringLiteral("Rename image"));
    m_suffixLabel->show();
    m_suffixEdit->show();
    const QFileInfo info(imagePath);
    m_originalSuffix = info.suffix();
    m_baseEdit->setText(info.completeBaseName());
    m_suffixEdit->clear();
    m_suffixEdit->setPlaceholderText(m_originalSuffix.isEmpty()
                                         ? QStringLiteral("(none)")
                                         : m_originalSuffix);
    m_summaryLabel->setText(info.fileName()
                            + (summary.isEmpty() ? QString()
                                                 : QStringLiteral("\n") + summary));
    m_errorLabel->hide();
    m_accepted = false;
    m_finishedEmitted = false;
    setAutoPasteChecked(autoPasteChecked);
    resize(460, sizeHint().height());

    // Programmatic focus: no auto paste (DS-06). Select the prefix once the
    // dialog is visible, so the selection is not reset by the show itself.
    m_baseEdit->setFocus(Qt::OtherFocusReason);
    const int prefixLength = prefixSelectionLength(m_baseEdit->text());
    QTimer::singleShot(0, this, [this, prefixLength]() {
        m_baseEdit->setFocus(Qt::OtherFocusReason);
        m_baseEdit->setSelection(0, prefixLength);
    });
}

void RenameDialog::setupFolder(const QString& folderPath, const QString& summary,
                               bool autoPasteChecked, AcceptCallback onAccept)
{
    m_onAccept = std::move(onAccept);
    m_folderMode = true;
    m_titleLabel->setText(QStringLiteral("Rename folder"));
    m_suffixLabel->hide();
    m_suffixEdit->hide();
    m_originalSuffix.clear();
    const QFileInfo info(folderPath);
    m_baseEdit->setText(info.fileName());
    m_suffixEdit->clear();
    m_summaryLabel->setText(info.fileName()
                            + (summary.isEmpty() ? QString()
                                                 : QStringLiteral("\n") + summary));
    m_errorLabel->hide();
    m_accepted = false;
    m_finishedEmitted = false;
    setAutoPasteChecked(autoPasteChecked);
    resize(460, sizeHint().height());

    m_baseEdit->setFocus(Qt::OtherFocusReason);
    const int prefixLength = prefixSelectionLength(m_baseEdit->text());
    QTimer::singleShot(0, this, [this, prefixLength]() {
        m_baseEdit->setFocus(Qt::OtherFocusReason);
        m_baseEdit->setSelection(0, prefixLength);
    });
}

void RenameDialog::setAutoPasteChecked(bool checked)
{
    QSignalBlocker blocker(m_autoPaste);
    m_autoPaste->setChecked(checked);
}

bool RenameDialog::autoPasteChecked() const
{
    return m_autoPaste->isChecked();
}

int RenameDialog::prefixSelectionLength(const QString& baseName)
{
    static const QString separators = QStringLiteral(",._ ");
    int first = -1;
    for (int i = 0; i < baseName.size(); ++i) {
        if (separators.contains(baseName.at(i))) {
            first = i;
            break;
        }
    }
    if (first <= 0)
        return baseName.size();           // no separator, or it is the first char
    return first;
}

void RenameDialog::showInlineError(const QString& text)
{
    m_errorLabel->setText(text);
    m_errorLabel->show();
}

void RenameDialog::apply()
{
    m_errorLabel->hide();
    const QString base = m_baseEdit->text();
    const QString suffix = m_folderMode ? QString() : m_suffixEdit->text().trimmed();

    if (base.isEmpty()) {
        showInlineError(QStringLiteral("The name cannot be empty."));
        m_baseEdit->setFocus(Qt::OtherFocusReason);
        return;
    }
    if (!m_folderMode && !suffix.isEmpty()) {
        bool valid = suffix.size() <= 8;
        for (const QChar ch : suffix) {
            if (!ch.isLetterOrNumber() || ch.unicode() > 0x7f) {
                valid = false;
                break;
            }
        }
        if (!valid) {
            showInlineError(QStringLiteral("The extension must be 1-8 letters or digits."));
            m_suffixEdit->setFocus(Qt::OtherFocusReason);
            return;
        }
    }

    if (!m_onAccept) {
        m_accepted = true;
        hide();
        return;
    }
    QString error;
    if (!m_onAccept(base, suffix, &error)) {
        showInlineError(error.isEmpty() ? QStringLiteral("The rename failed.") : error);
        return;
    }
    m_accepted = true;
    hide();
}

bool RenameDialog::run()
{
    m_accepted = false;
    m_finishedEmitted = false;
    show();
    raise();
    activateWindow();
    QEventLoop loop;
    connect(this, &RenameDialog::finished, &loop, [&loop](bool) { loop.quit(); });
    loop.exec();
    return m_accepted;
}

bool RenameDialog::eventFilter(QObject* watched, QEvent* event)
{
    if (m_filterInstalled && event->type() == QEvent::MouseButtonPress) {
        auto* mouse = static_cast<QMouseEvent*>(event);
        if (!frameGeometry().contains(mouse->globalPosition().toPoint())) {
            // Click outside: close without renaming (DS-05).
            hide();
            return false;
        }
    }
    return LiteWidget::eventFilter(watched, event);
}

void RenameDialog::keyPressEvent(QKeyEvent* event)
{
    if (event->key() == Qt::Key_Escape) {
        hide();
        return;
    }
    LiteWidget::keyPressEvent(event);
}

void RenameDialog::showEvent(QShowEvent* event)
{
    LiteWidget::showEvent(event);
    if (!m_filterInstalled) {
        qApp->installEventFilter(this);
        m_filterInstalled = true;
    }
}

void RenameDialog::hideEvent(QHideEvent* event)
{
    if (m_filterInstalled) {
        qApp->removeEventFilter(this);
        m_filterInstalled = false;
    }
    m_errorLabel->hide();
    LiteWidget::hideEvent(event);
    if (!m_finishedEmitted) {
        m_finishedEmitted = true;
        emit finished(m_accepted);
    }
}

} // namespace datasetkit
