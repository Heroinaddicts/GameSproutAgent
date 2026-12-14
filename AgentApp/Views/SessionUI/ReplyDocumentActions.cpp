#include "ReplyDocumentActions.h"
#include "DeliveryReportDialog.h"
#include "IChangeSetModule.h"
#include "ReplyDocuments.h"
#include "../../Modules/Shared/BackgroundQueue.h"
#include "../../Modules/Shared/ProjectFileAccess.h"

#include <QClipboard>
#include <QCryptographicHash>
#include <QCursor>
#include <QDesktopServices>
#include <QGuiApplication>
#include <QMessageBox>
#include <QPointer>
#include <QToolTip>
#include <QUrl>
#include <memory>
#include <utility>

namespace {
struct DocumentResult {
    QString error;
    std::shared_ptr<ProjectFileAccess::Directory> folder;
    ChangeSetFile file;
};

DocumentResult inspectDocument(const QString& absolutePath, bool preview) {
    const auto path = QDir::fromNativeSeparators(absolutePath);
    const auto root = path.left(path.indexOf('/') + 1);
    if (root.isEmpty() || !QDir::isAbsolutePath(path))
        return {QStringLiteral("仅支持本机文档的完整路径。")};
#ifdef Q_OS_WIN
    const auto drive = QDir::toNativeSeparators(root);
    const auto type = GetDriveTypeW(reinterpret_cast<LPCWSTR>(drive.utf16()));
    if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_CDROM && type != DRIVE_RAMDISK)
        return {QStringLiteral("此磁盘不可用或不是本地磁盘。")};
#endif
    const auto relative = path.mid(root.size());
    if (!preview) {
        // A folder can represent several documents. Keep it in place until the UI opens it.
        const auto separator = relative.lastIndexOf('/');
        const auto directory = separator < 0 ? root : ProjectFileAccess::resolve(root, relative.left(separator));
        if (directory.isEmpty() || !QFileInfo(directory).isDir() || ProjectFileAccess::isLink(QFileInfo(directory)))
            return {QStringLiteral("文件夹不存在、路径含链接或无法访问。请确认目录位置。")};
        auto folder = std::make_shared<ProjectFileAccess::Directory>(directory);
        if (folder->resolved.compare(directory, Qt::CaseInsensitive) != 0)
            return {QStringLiteral("无法打开所在文件夹，请检查目录位置和权限。")};
        return {{}, std::move(folder)};
    }

    const auto resolved = ProjectFileAccess::resolve(root, relative);
    if (resolved.isEmpty() || !QFileInfo(resolved).isFile())
        return {QStringLiteral("文件不存在、路径含链接或无法访问。请确认文件位置。")};
    if (!IsReplyTextDocument(path))
        return {QStringLiteral("暂不支持预览此格式。可以打开所在文件夹。")};

    QFile input(resolved);
    if (!input.open(QIODevice::ReadOnly))
        return {QStringLiteral("无法读取文件，请检查访问权限。")};
#ifdef Q_OS_WIN
    const auto opened = ProjectFileAccess::handlePath(reinterpret_cast<HANDLE>(_get_osfhandle(input.handle())));
    if (opened.compare(path, Qt::CaseInsensitive) != 0)
#else
    if (!ProjectFileAccess::openedWithin(path, input))
#endif
        return {QStringLiteral("文件路径已变化，请重新确认位置。")};

    constexpr qint64 limit = 512 * 1024;
    auto bytes = input.read(limit + 1);
    if (input.error() != QFileDevice::NoError)
        return {QStringLiteral("读取文档失败，请稍后重试。")};
    if (bytes.size() > limit || !input.atEnd())
        return {QStringLiteral("文件超过 512 KiB，无法预览。可以打开所在文件夹。")};
    const auto hash = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
    return {{}, {}, {absolutePath, QString::fromLatin1(hash), std::move(bytes)}};
}

void showError(QWidget* parent, const QString& message, const QString& path) {
    auto* box = new QMessageBox(QMessageBox::Warning, QStringLiteral("本地文档"), {}, QMessageBox::Ok, parent);
    box->setOption(QMessageBox::Option::DontUseNativeDialog);
    box->setObjectName("replyDocumentWarning");
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setTextFormat(Qt::PlainText);
    box->setText(message);
    box->setInformativeText(path);
    box->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    box->open();
}
}

void HandleReplyDocument(QWidget* parent, const QString& absolutePath, const QString& action,
                         AgentApp::BackgroundQueue& queue, std::function<bool()> current) {
    if (!parent || !current || !current() || !IsLocalReplyDocument(absolutePath)) return;
    const auto nativePath = QDir::toNativeSeparators(absolutePath);
    if (action == "copy") {
        QGuiApplication::clipboard()->setText(nativePath);
        QToolTip::showText(QCursor::pos(), QStringLiteral("已复制完整路径"), parent);
        return;
    }
    if (action != "preview" && action != "folder") return;
    queue.Post([nativePath, preview = action == "preview"] { return inspectDocument(nativePath, preview); },
        [panel = QPointer<QWidget>(parent), current = std::move(current), nativePath](const DocumentResult& result) {
            if (!panel || !current()) return;
            if (!result.error.isEmpty()) {
                showError(panel, result.error, nativePath);
            } else if (result.folder) {
                if (!QDesktopServices::openUrl(QUrl::fromLocalFile(result.folder->resolved)))
                    showError(panel, QStringLiteral("无法打开所在文件夹，请检查目录权限。"), nativePath);
            } else {
                ShowDeliveryReport(panel, QStringLiteral("文档预览"), result.file);
            }
        });
}
