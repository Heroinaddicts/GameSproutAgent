#include "ReplyDocumentActions.h"
#include "DeliveryReportDialog.h"
#include "IChangeSetModule.h"
#include "IProjectModule.h"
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
#ifdef Q_OS_WIN
    // Keep the verified file in place until the desktop receives the URL.
    std::shared_ptr<void> fileHandle;
#endif
};

DocumentResult inspectDocument(const AgentProject& project, const QString& absolutePath, const QString& action) {
    const auto path = QDir::fromNativeSeparators(absolutePath);
    const auto root = path.left(path.indexOf('/') + 1);
    if (root.isEmpty() || !QDir::isAbsolutePath(path))
        return {QStringLiteral("请使用文件的完整路径。")};
    const auto drive = ProjectFileAccess::DriveBinding::forPath(path);
    if (!drive.available())
        return {QStringLiteral("驱动器不可用，请检查盘符或网络驱动器的连接。")};
    const auto expected = project.driveIdentityFor(path);
    if (!expected.isNull() && !drive.matches(expected))
        return {QStringLiteral("文件所在驱动器的映射已变化，请恢复原映射后再访问文件。")};
    const auto relative = path.mid(root.size());
    if (action == "folder") {
        // A folder can represent several documents. Keep it in place until the UI opens it.
        const auto separator = relative.lastIndexOf('/');
        const auto directory = separator < 0 ? root : ProjectFileAccess::resolve(root, relative.left(separator));
        if (directory.isEmpty() || !QFileInfo(directory).isDir() || ProjectFileAccess::isLink(QFileInfo(directory)))
            return {QStringLiteral("文件夹不存在、路径含链接或无法访问。请确认目录位置。")};
        auto folder = std::make_shared<ProjectFileAccess::Directory>(directory, &drive);
        if (folder->resolved.compare(directory, Qt::CaseInsensitive) != 0 || !drive.current())
            return {QStringLiteral("无法打开所在文件夹，请检查目录位置和权限。")};
        return {{}, std::move(folder)};
    }

    const auto resolved = ProjectFileAccess::resolve(root, relative);
    if (resolved.isEmpty() || !QFileInfo(resolved).isFile())
        return {QStringLiteral("文件不存在、路径含链接或无法访问。请确认文件位置。")};
    if (action == "preview" && !IsReplyTextDocument(path))
        return {QStringLiteral("暂不支持预览此格式。可以打开所在文件夹。")};

#ifdef Q_OS_WIN
    if (action == "open") {
        const auto name = ProjectFileAccess::nativeFileName(resolved);
        const auto handle = CreateFileW(reinterpret_cast<LPCWSTR>(name.utf16()), FILE_READ_ATTRIBUTES,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                        FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle == INVALID_HANDLE_VALUE)
            return {QStringLiteral("无法访问文件，请检查文件是否被占用或没有访问权限。")};
        std::shared_ptr<void> keep(handle, CloseHandle);
        if (ProjectFileAccess::handlePath(handle, &drive).compare(path, Qt::CaseInsensitive) != 0 ||
            ProjectFileAccess::isLink(QFileInfo(resolved)) || !drive.current())
            return {QStringLiteral("文件路径已变化，请重新确认位置。")};
        return {{}, {}, {}, std::move(keep)};
    }
#endif
    QFile input(resolved);
    if (!input.open(QIODevice::ReadOnly))
        return {QStringLiteral("无法读取文件，请检查访问权限。")};
#ifdef Q_OS_WIN
    const auto opened = ProjectFileAccess::handlePath(reinterpret_cast<HANDLE>(_get_osfhandle(input.handle())), &drive);
    if (opened.compare(path, Qt::CaseInsensitive) != 0 || !drive.current())
#else
    if (!ProjectFileAccess::openedWithin(path, input))
#endif
        return {QStringLiteral("文件路径已变化，请重新确认位置。")};
    if (action == "open") return {};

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
    auto* box = new QMessageBox(QMessageBox::Warning, QStringLiteral("文件访问"), {}, QMessageBox::Ok, parent);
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

void HandleReplyDocument(QWidget* parent, const AgentProject& project, const QString& absolutePath, const QString& action,
                         AgentApp::BackgroundQueue& queue, std::function<bool()> current) {
    if (!parent || !current || !current() || !IsLocalReplyDocument(absolutePath)) return;
    const auto nativePath = QDir::toNativeSeparators(absolutePath);
    if (action == "copy") {
        QGuiApplication::clipboard()->setText(nativePath);
        QToolTip::showText(QCursor::pos(), QStringLiteral("已复制完整路径"), parent);
        return;
    }
    if (action != "preview" && action != "folder" && action != "open") return;
    queue.Post([project, nativePath, action] { return inspectDocument(project, nativePath, action); },
        [panel = QPointer<QWidget>(parent), current = std::move(current), nativePath, action](const DocumentResult& result) {
            if (!panel || !current()) return;
            if (!result.error.isEmpty()) {
                showError(panel, result.error, nativePath);
            } else if (result.folder) {
                if (!QDesktopServices::openUrl(QUrl::fromLocalFile(result.folder->resolved)))
                    showError(panel, QStringLiteral("无法打开所在文件夹，请检查目录权限。"), nativePath);
            } else if (action == "open") {
                if (!QDesktopServices::openUrl(QUrl::fromLocalFile(nativePath)))
                    showError(panel, QStringLiteral("系统无法打开此文件。可以打开所在文件夹，手动选择打开方式。"), nativePath);
            } else {
                ShowDeliveryReport(panel, QStringLiteral("文档预览"), result.file);
            }
        });
}
