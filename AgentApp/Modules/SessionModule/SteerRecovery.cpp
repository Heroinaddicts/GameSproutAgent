#include "SessionModule.h"
#include "AgentStateFile.h"
#include "../Shared/ProjectFileAccess.h"
#include "../Shared/NativePermissions.h"

#include <QCryptographicHash>
#include <QDir>
#include <QUuid>
#ifdef Q_OS_UNIX
#include <sys/stat.h>
#endif

namespace {
QString scope(const AgentProject& project, const QString& thread) {
    const QJsonArray owner{project.id, project.path, project.rootDriveIdentity, thread};
    return QString::fromLatin1(QCryptographicHash::hash(QJsonDocument(owner).toJson(QJsonDocument::Compact),
                                                        QCryptographicHash::Sha256).toHex());
}
QString recoveryPath(const QString& directory, const QString& thread) {
    const auto key = QCryptographicHash::hash(thread.toUtf8(), QCryptographicHash::Sha256).toHex();
    return QDir(directory).filePath(QStringLiteral("input-recovery-%1.json").arg(QString::fromLatin1(key)));
}

bool readRecord(const QString& path, const QString& thread, QJsonObject& record, QByteArray* digest = nullptr) {
    const QFileInfo info(path);
    if (ProjectFileAccess::isLink(info)) return false;
    if (!info.exists()) return true;
    QFile file(path);
    if (!info.isFile() || !file.open(QIODevice::ReadOnly)
        || !ProjectFileAccess::openedWithin(info.absolutePath(), file)) return false;
    const auto bytes = file.readAll();
    if (file.error() != QFileDevice::NoError) return false;
    if (digest) *digest = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256);
    const auto data = QJsonDocument::fromJson(bytes).object();
    if (data["version"] != 1 || data["threadId"] != thread) return false;
    record = data["record"].toObject();
    return !record.isEmpty();
}

bool awaitingReply(const QJsonArray& requests, const QString& id) {
    for (const auto& request : requests) {
        const auto owner = request.toObject()["params"].toObject()["threadId"].toString();
        if (owner.isEmpty() || owner == id) return true;
    }
    return false;
}

// Never use QFile::rename's copy/remove fallback. Only an unchanged original
// in the private directory may be moved, with a fresh, non-overwriting name.
bool isolateFile(const QString& path, const QByteArray& digest) {
    const auto root = QFileInfo(path).absolutePath();
    const ProjectFileAccess::Directory anchor(root);
    if (digest.isEmpty() || !NativePermissions::sameDirectory(anchor.resolved, root)) return false;
    const auto dest = QDir(root).filePath("quarantine-input-" + QUuid::createUuid().toString(QUuid::WithoutBraces) + ".json");
#ifdef Q_OS_WIN
    const auto source = ProjectFileAccess::nativeFileName(path);
    const auto handle = CreateFileW(reinterpret_cast<LPCWSTR>(source.utf16()), GENERIC_READ | DELETE,
        FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    const auto close = qScopeGuard([handle]{ CloseHandle(handle); });
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle, &info) || info.nNumberOfLinks != 1
        || (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))
        || !NativePermissions::sameDirectory(ProjectFileAccess::handlePath(handle), path)) return false;
    QCryptographicHash hash(QCryptographicHash::Sha256);
    char bytes[16384];
    DWORD count;
    do {
        if (!ReadFile(handle, bytes, sizeof(bytes), &count, nullptr)) return false;
        hash.addData(QByteArrayView(bytes, count));
    } while (count);
    if (hash.result() != digest) return false;
    const auto target = ProjectFileAccess::nativeFileName(dest);
    const DWORD length = static_cast<DWORD>(target.size() * sizeof(wchar_t));
    QByteArray storage(sizeof(FILE_RENAME_INFO) + length, 0);
    auto* rename = std::construct_at(reinterpret_cast<FILE_RENAME_INFO*>(storage.data()));
    rename->FileNameLength = length;
    std::memcpy(rename->FileName, target.utf16(), length);
    return SetFileInformationByHandle(handle, FileRenameInfoEx, rename, static_cast<DWORD>(storage.size()));
#elif defined(Q_OS_UNIX)
    QFile source(path);
    struct stat opened{}, named{};
    if (!source.open(QIODevice::ReadOnly) || !ProjectFileAccess::openedWithin(root, source)
        || QCryptographicHash::hash(source.readAll(), QCryptographicHash::Sha256) != digest
        || source.error() != QFileDevice::NoError || ::fstat(source.handle(), &opened)
        || ::lstat(QFile::encodeName(path).constData(), &named) || !S_ISREG(named.st_mode) || named.st_nlink != 1
        || named.st_dev != opened.st_dev || named.st_ino != opened.st_ino) return false;
#ifdef Q_OS_MACOS
    return anchor.current() && ::renamex_np(QFile::encodeName(path).constData(), QFile::encodeName(dest).constData(), RENAME_EXCL) == 0;
#else
    return !QFileInfo::exists(dest) && ::rename(QFile::encodeName(path).constData(), QFile::encodeName(dest).constData()) == 0;
#endif
#else
    return false;
#endif
}
}

// Load only the original input awaiting a native receipt. A corrupt file
// must never affect a different thread or be replaced by its next write.
void SessionModule::LoadRecovery(const QString& id) {
    // A negative lookup belongs to the projected row, not a process-wide
    // set of every visited project. Keep actual unresolved evidence intact.
    auto thread = threads_.find(id);
    if (thread == threads_.end() || thread->recoveryChecked) return;
    thread->recoveryChecked = true;
    if (recoveries_.contains(id) || invalidRecoveries_.contains(id)) return;
    QJsonObject row;
    QByteArray fileDigest;
    const bool readable = readRecord(recoveryPath(projects_->DataDirectory(), id), id, row, &fileDigest);
    if (!fileDigest.isEmpty()) recoveryEvidence_[id] = fileDigest;
    if (!readable) {
        invalidRecoveries_.insert(id);
        return;
    }
    if (row.isEmpty()) return;
    const auto scopeDigest = row["scope"].toString().toLatin1();
    const bool valid = !QUuid(row["id"].toString()).isNull() && !row["clientUserMessageId"].toString().isEmpty()
        && scopeDigest.size() == 64 && QByteArray::fromHex(scopeDigest).toHex() == scopeDigest
        && !QueuedInput(row).input.isEmpty()
        && (row["state"] == "submission"
            ? !row.contains("turnId") && !row.contains("queuedSubmissionId")
            : !row["turnId"].toString().isEmpty() && (row["state"] == "direct"
                ? !row.contains("queuedSubmissionId") : !row["queuedSubmissionId"].toString().isEmpty()
                    && (row["state"] == "unknown" || row["state"] == "withdrawn")));
    if (valid) recoveries_.insert(id, row);
    else invalidRecoveries_.insert(id);
}

QJsonObject SessionModule::RecoveryIssue() const {
    const auto thread = threads_.value(current_);
    const bool damaged = invalidRecoveries_.contains(current_);
    if (!thread.projectRoot || thread.child || (!damaged && (!recoveries_.contains(current_)
        || !RecoveryFor(current_).isEmpty()))) return {};
    const auto digest = recoveryEvidence_.value(current_);
    const auto token = QCryptographicHash::hash(digest + scope(project_, current_).toLatin1()
        + QByteArray::number(view_) + thread.queueFingerprint.toLatin1() + thread.lastFinished.toUtf8(),
        QCryptographicHash::Sha256).toHex();
    const bool available = !digest.isEmpty() && loaded_ && !opening_ && !paging_ && !thread.posting
        && !thread.busy() && (thread.status == "idle" || thread.status == "notLoaded" || thread.status == "systemError")
        && thread.queueReady && !thread.queueLoading && !PermissionChanging() && !steering_.contains(current_)
        && !deleting_.contains(current_) && projects_->ActiveProjectId() == project_.id && adapter_->Ready()
        && !awaitingReply(requests_, current_);
    return {{"kind", damaged ? "damaged" : "scope"}, {"token", QString::fromLatin1(token)}, {"canIsolate", available}};
}

void SessionModule::IsolateRecovery(QJsonObject params, Reply done) {
    const auto issue = RecoveryIssue();
    if (params.size() != 4 || !issue["canIsolate"].toBool() || params["threadId"] != current_
        || params["token"] != issue["token"] || params["historyChecked"] != QJsonValue(true)
        || params["queueChecked"] != QJsonValue(true) || !CheckRoot())
        return done({}, QStringLiteral("请在原会话核对历史与待发队列后再确认隔离。"));
    CheckQueueChange("isolateRecovery", std::move(params), std::move(done));
}

void SessionModule::Quarantine(const std::shared_ptr<QueueChange>& change) {
    const auto id = change->thread;
    change->checking = false;
    Request("thread/read", {{"threadId", id}, {"includeTurns", false}},
        [this, change, id, queue = threads_.value(id).queueRequest](QJsonObject result, QString error) {
            if (queueChanges_.value(id) != change) return;
            const auto native = result["thread"].toObject();
            const auto status = native["status"].toObject()["type"].toString();
            const auto thread = threads_.value(id);
            if (!error.isEmpty() || current_ != id || view_ != change->view || !VerifyProject(error)
                || native["id"] != id || !ProjectRootThread(native) || native["modelProvider"] != thread.provider
                || (status != "idle" && status != "notLoaded" && status != "systemError")
                || !loaded_ || opening_ || paging_ || thread.busy() || !thread.posting || PermissionChanging()
                || !thread.queueReady || thread.queueRequest != queue || awaitingReply(requests_, id)
                || RecoveryIssue().value("token") != change->params.value("token"))
                return FinishQueueChange(change, QStringLiteral("会话已变化，请重新核对历史与待发队列。"));
            if (!isolateFile(recoveryPath(projects_->DataDirectory(), id), recoveryEvidence_.value(id)))
                return FinishQueueChange(change, QStringLiteral("恢复原件已变化或无法安全移动，已保留原件，请重新打开应用核对。"));
            recoveryEvidence_.remove(id);
            invalidRecoveries_.remove(id);
            recoveries_.remove(id);
            acceptedSteers_.remove(id);
            if (recoveryWarningThread_ == id) recoveryWarning_.clear();
            error_.clear();
            FinishQueueChange(change, {});
        });
}

bool SessionModule::StoreRecovery(const QString& thread, const QJsonObject& record) {
    recoveryWarningThread_ = thread;
    const auto path = recoveryPath(projects_->DataDirectory(), thread);
    QJsonObject original;
    if (invalidRecoveries_.contains(thread) || !readRecord(path, thread, original)
        || original != recoveries_.value(thread).toObject()) {
        invalidRecoveries_.insert(thread);
        recoveryWarning_ = QStringLiteral("本会话的恢复记录已变化或损坏，已保留原件，请重新核对。");
        return false;
    }
    QString error;
    const bool saved = record.isEmpty() ? original.isEmpty() || QFile::remove(path)
        : AgentApp::StateFile::Save(path, {{"threadId", thread}, {"record", record}}, error);
    if (!saved) {
        recoveryWarning_ = QStringLiteral("无法保存输入恢复记录，请检查数据目录。");
        return false;
    }
    if (record.isEmpty()) {
        recoveryEvidence_.remove(thread);
        recoveries_.remove(thread);
        acceptedSteers_.remove(thread);
    } else recoveries_.insert(thread, record);
    recoveryWarning_.clear();
    return true;
}

bool SessionModule::PrepareRecovery(const Steering& op) {
    LoadRecovery(op.thread);
    if (recoveries_.contains(op.thread)) {
        recoveryWarning_ = QStringLiteral("请先核对上一条输入的结果。");
        return false;
    }
    QJsonObject record{{"id", QUuid::createUuid().toString(QUuid::WithoutBraces)},
        {"scope", scope(op.project, op.thread)},
        {"clientUserMessageId", op.entry.message}, {"input", op.entry.input},
        {"state", op.submission() ? "submission" : op.direct() ? "direct" : "unknown"}};
    if (!op.submission()) record["turnId"] = op.turn;
    if (!op.entry.id.isEmpty()) record["queuedSubmissionId"] = op.entry.id;
    return StoreRecovery(op.thread, record);
}

QJsonObject SessionModule::RecoveryFor(const QString& thread) const {
    if (invalidRecoveries_.contains(thread)) return {};
    const auto row = recoveries_.value(thread).toObject();
    if (row.isEmpty() || !threads_.value(thread).projectRoot || row["scope"] != scope(project_, thread)) return {};
    return row;
}

bool SessionModule::SteerConfirming() const {
    const auto row = RecoveryFor(current_);
    if (row.isEmpty()) return false;
    const auto thread = threads_.value(current_);
    // On cold open, let the native item and queue pages resolve the receipt
    // before offering the same text for manual recovery.
    if (opening_ || (!loaded_ && paging_) || (thread.queueLoading
        && (row["state"] == "unknown" || row["state"] == "submission"))) return true;
    return acceptedSteers_.contains(current_) && thread.status == "active"
        && (thread.activeTurn.isEmpty() || row["turnId"] == thread.activeTurn);
}

QJsonObject SessionModule::SteerRecovery() const {
    if (steering_.contains(current_) || SteerConfirming()) return {};
    const auto row = RecoveryFor(current_);
    if (row.isEmpty()) return {};
    const QueuedInput entry(row);
    QString reason;
    if (row["state"] == "submission")
        reason = QStringLiteral("消息是否送达尚未确认。请核对原生队列和会话，工作台不会自动重发。");
    else if (row["state"] == "direct")
        reason = QStringLiteral("立即引导结果未确认。请核对原回合，工作台不会自动重发。");
    else if (row["state"] == "withdrawn")
        reason = QStringLiteral("消息已撤回，引导结果未确认。请核对原回合，工作台不会自动重发。");
    else reason = QStringLiteral("撤回结果未确认。请先核对原生队列和会话记录，工作台不会自动重发。");
    if (const auto refusal = row["refusal"].toString(); !refusal.isEmpty())
        reason = (row["state"] == "direct" ? QStringLiteral("立即引导未成功。")
                                           : QStringLiteral("消息已撤回，引导未成功。")) + refusal;
    return {{"id", row["id"]}, {"state", row["state"]}, {"reason", reason},
            {"text", entry.text}, {"skills", entry.skills}};
}

bool SessionModule::DismissSteerRecovery(const QString& id) {
    if (id.isEmpty() || SteerRecovery().value("id") != id || project_.id != projects_->ActiveProjectId()) return false;
    const bool saved = StoreRecovery(current_, {});
    Notify();
    return saved;
}

void SessionModule::CheckSteerQueue(const QString& thread, const QList<QueuedInput>& entries) {
    const auto row = RecoveryFor(thread);
    if (row["state"] != "submission" && (steering_.contains(thread) || row["state"] != "unknown")) return;
    const QueuedInput stored(row);
    for (const auto& entry : entries) {
        if ((row["state"] == "submission" || entry.id == row["queuedSubmissionId"]) && entry.matches(stored)) {
            if (auto op = steering_.value(thread); op && op->entry.matches(entry)) op->recorded = true;
            StoreRecovery(thread, {});
            return;
        }
    }
}

void SessionModule::CheckSteerReceipt(const QString& thread, const QString& turn, const QJsonObject& item) {
    if (!recoveries_.contains(thread) || item["type"] != "userMessage" || item["id"].toString().isEmpty()) return;
    const auto row = RecoveryFor(thread);
    // While withdrawal is unknown, the kernel may already have dequeued
    // this exact input into a subsequent native turn.
    if (row.isEmpty() || turn.isEmpty()
        || ((row["state"] == "direct" || row["state"] == "withdrawn") && row["turnId"] != turn)
        || row["clientUserMessageId"] != item["clientId"]) return;
    // Codex may materialize an empty text_elements array in its item view.
    // QueuedInput accepts only a losslessly representable text + skills item.
    const QueuedInput original(row);
    const QueuedInput actual(QJsonObject{{"clientUserMessageId", item["clientId"]}, {"input", item["content"]}});
    if (original.matches(actual)) {
        if (auto op = steering_.value(thread); op && (op->submission() || op->turn == turn) && op->entry.matches(actual))
            op->recorded = true;
        StoreRecovery(thread, {});
    }
}
