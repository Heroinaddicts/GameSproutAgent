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
}

// A single unresolved submission or steer per thread. The only consumers are the
// user's recovery dialog and native receipts. No record can initiate an RPC.
void SessionModule::LoadRecoveries() {
    recoveryPath_ = QDir(projects_->DataDirectory()).filePath("steer-recovery.json");
    QJsonObject data;
    QString error;
    recoveriesReadable_ = !ProjectFileAccess::isLink(QFileInfo(recoveryPath_))
        && AgentApp::StateFile::Load(recoveryPath_, data, error)
        && (data.isEmpty() || data["items"].isObject());
    invalidRecoveries_.clear();
    const auto items = data.value("items").toObject();
    for (auto it = items.begin(); recoveriesReadable_ && it != items.end(); ++it) {
        const auto row = it.value().toObject();
        if (it.key().isEmpty()) { recoveriesReadable_ = false; break; }
        const auto digest = row["scope"].toString().toLatin1();
        const bool valid = !QUuid(row["id"].toString()).isNull() && !row["clientUserMessageId"].toString().isEmpty()
            && digest.size() == 64 && QByteArray::fromHex(digest).toHex() == digest
            && !QueuedInput(row).input.isEmpty()
            && (row["state"] == "submission"
                ? !row.contains("turnId") && !row.contains("queuedSubmissionId")
                : !row["turnId"].toString().isEmpty() && (row["state"] == "direct"
                    ? !row.contains("queuedSubmissionId") : !row["queuedSubmissionId"].toString().isEmpty()
                        && (row["state"] == "unknown" || row["state"] == "withdrawn")));
        if (!valid) invalidRecoveries_.insert(it.key());
    }
    // Keep invalid values verbatim in the object when saving unrelated
    // threads. Never project, confirm, dismiss or replace these records.
    if (recoveriesReadable_) recoveries_ = items;
    else recoveryWarning_ = QStringLiteral("输入恢复文件无法核对，已保留原件，所有会话暂停发送和引导。");
}

bool SessionModule::StoreRecovery(const QString& thread, const QJsonObject& record) {
    if (!recoveriesReadable_ || invalidRecoveries_.contains(thread)) return false;
    auto next = recoveries_;
    if (record.isEmpty()) next.remove(thread);
    else next.insert(thread, record);
    QString error;
    if (ProjectFileAccess::isLink(QFileInfo(recoveryPath_))
        || !AgentApp::StateFile::Save(recoveryPath_, {{"items", next}}, error)) {
        recoveryWarning_ = QStringLiteral("无法保存输入恢复记录，请检查数据目录。");
        return false;
    }
    recoveries_ = std::move(next);
    if (record.isEmpty()) acceptedSteers_.remove(thread);
    recoveryWarning_.clear();
    return true;
}

bool SessionModule::PrepareRecovery(const Steering& op) {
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
    if (!acceptedSteers_.contains(current_)) return false;
    const auto row = RecoveryFor(current_);
    if (row.isEmpty()) return false;
    const auto thread = threads_.value(current_);
    return opening_ || (thread.status == "active"
        && (thread.activeTurn.isEmpty() || row["turnId"] == thread.activeTurn));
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
    if (row.isEmpty() || turn.isEmpty() || (row["state"] != "submission" && row["turnId"] != turn)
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
