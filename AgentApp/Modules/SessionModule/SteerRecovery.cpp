#include "SessionModule.h"
#include "AgentStateFile.h"
#include "../Shared/ProjectFileAccess.h"

#include <QCryptographicHash>
#include <QDir>
#include <QUuid>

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

bool readRecord(const QString& path, const QString& thread, QJsonObject& record) {
    const QFileInfo file(path);
    if (ProjectFileAccess::isLink(file)) return false;
    if (!file.exists()) return true;
    QJsonObject data;
    QString error;
    if (!file.isFile() || !AgentApp::StateFile::Load(path, data, error) || data["threadId"] != thread)
        return false;
    record = data["record"].toObject();
    return !record.isEmpty();
}
}

// Load only the original input awaiting a native receipt. A corrupt file
// must never affect a different thread or be replaced by its next write.
void SessionModule::LoadRecovery(const QString& id) {
    if (id.isEmpty() || loadedRecoveries_.contains(id)) return;
    loadedRecoveries_.insert(id);
    QJsonObject row;
    if (!readRecord(recoveryPath(projects_->DataDirectory(), id), id, row)) {
        invalidRecoveries_.insert(id);
        return;
    }
    if (row.isEmpty()) return;
    const auto digest = row["scope"].toString().toLatin1();
    const bool valid = !QUuid(row["id"].toString()).isNull() && !row["clientUserMessageId"].toString().isEmpty()
        && digest.size() == 64 && QByteArray::fromHex(digest).toHex() == digest
        && !QueuedInput(row).input.isEmpty()
        && (row["state"] == "submission"
            ? !row.contains("turnId") && !row.contains("queuedSubmissionId")
            : !row["turnId"].toString().isEmpty() && (row["state"] == "direct"
                ? !row.contains("queuedSubmissionId") : !row["queuedSubmissionId"].toString().isEmpty()
                    && (row["state"] == "unknown" || row["state"] == "withdrawn")));
    if (valid) recoveries_.insert(id, row);
    else invalidRecoveries_.insert(id);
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
