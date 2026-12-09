#include "DeliveryReportDialog.h"
#include "IChangeSetModule.h"

#include <QDialog>
#include <QDialogButtonBox>
#include <QFontDatabase>
#include <QLabel>
#include <QScreen>
#include <QTextBrowser>
#include <QTextCursor>
#include <QTextDocument>
#include <QVBoxLayout>
#include <utility>

namespace {
void setReportMarkdown(QTextDocument& document, const QString& source) {
    // Remove image objects before any layout can ask Qt to resolve their URLs.
    document.setLayoutEnabled(false);
    document.setMarkdown(source, QTextDocument::MarkdownFeatures(QTextDocument::MarkdownDialectGitHub) |
                                 QTextDocument::MarkdownNoHTML);
    const QString objectCharacter(QChar::ObjectReplacementCharacter);
    auto cursor = document.find(objectCharacter);
    while (!cursor.isNull()) {
        const auto format = cursor.charFormat();
        if (format.isImageFormat()) {
            const auto alt = format.stringProperty(QTextFormat::ImageAltText);
            cursor.insertText(alt.isEmpty() ? QStringLiteral("〔图片〕") : alt, QTextCharFormat{});
        }
        cursor = document.find(objectCharacter, cursor);
    }
    document.setLayoutEnabled(true);
}

std::pair<QDialog*,QTextBrowser*> createReader(QWidget* parent, const QString& title, const QString& label,
                                              const QString& tooltip = {}) {
    auto* dialog = new QDialog(parent);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setObjectName("deliveryReportDialog");
    dialog->setWindowTitle(title.isEmpty() ? QStringLiteral("交付报告") : title);
    dialog->setWindowFlag(Qt::WindowContextHelpButtonHint, false);
    auto* layout = new QVBoxLayout(dialog);
    layout->setContentsMargins(18, 16, 18, 12);

    auto* path = new QLabel(dialog);
    path->setTextFormat(Qt::PlainText);
    path->setWordWrap(true);
    path->setTextInteractionFlags(Qt::TextSelectableByMouse);
    path->setText(label);
    path->setToolTip(tooltip);
    layout->addWidget(path);

    auto* body = new QTextBrowser(dialog);
    body->setObjectName("deliveryReportBody");
    body->setAccessibleName(QStringLiteral("报告正文"));
    body->setOpenLinks(false);
    body->setOpenExternalLinks(false);
    body->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    body->document()->setDocumentMargin(14);
    layout->addWidget(body, 1);
    auto* buttons = new QDialogButtonBox(dialog);
    buttons->addButton(QStringLiteral("关闭"), QDialogButtonBox::RejectRole);
    QObject::connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    layout->addWidget(buttons);
    dialog->resize(QSize(840, 640).boundedTo(dialog->screen()->availableGeometry().size()));
    return {dialog,body};
}
}

void ShowDeliveryReport(QWidget* parent, const QString& title, const ChangeSetFile& file) {
    auto [dialog,body] = createReader(parent, title, file.path,
                                      QStringLiteral("%1 字节 · SHA-256 %2").arg(file.content.size()).arg(file.sha256));
    if (file.content.contains('\0') || !file.content.isValidUtf8()) {
        body->setPlainText(QStringLiteral("此附件为二进制或非 UTF-8 文件，无法显示正文。\n%1 字节")
                           .arg(file.content.size()));
    } else if (file.content.isEmpty()) {
        body->setPlainText(QStringLiteral("此文件为空。"));
    } else if (file.path.endsWith(".md", Qt::CaseInsensitive) ||
               file.path.endsWith(".markdown", Qt::CaseInsensitive)) {
        setReportMarkdown(*body->document(), QString::fromUtf8(file.content));
    } else {
        body->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
        body->setPlainText(QString::fromUtf8(file.content));
    }
    dialog->open();
}

void ShowDeliveryNote(QWidget* parent, const QString& title, const QString& note) {
    auto [dialog,body] = createReader(parent, title, QStringLiteral("交付说明"));
    setReportMarkdown(*body->document(), note);
    dialog->open();
}
