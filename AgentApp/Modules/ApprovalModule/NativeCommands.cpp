#include "ApprovalModule.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QDebug>
#include <QUuid>
#include <algorithm>

namespace {
QString itemKey(const NativeCommandItem& item) {
    // Network checkpoints belong to their command. Scoped grants and patches have
    // their own lifecycles even when the backend reuses the triggering call ID.
    QString category = "codex-command";
    if (item.kind == "autoReview") category = "codex-auto-review";
    else if (item.kind == "permission" || item.kind == "fileChange") category = "codex-" + item.kind;
    const QJsonArray fields{category,item.sessionId,item.threadId,item.turnId,item.itemId};
    return QString::fromLatin1(QCryptographicHash::hash(QJsonDocument(fields).toJson(QJsonDocument::Compact),
                                                       QCryptographicHash::Sha256).toHex());
}

bool onlyRefused(const ProjectCommandRecord& r, const QString& decision) {
    if (r.approvalHistory.isEmpty()) return false;
    for (const auto& checkpoint : r.approvalHistory) {
        if (checkpoint.toObject().value("decision") != decision) return false;
    }
    return true;
}
}

QString ApprovalModule::EnsureNative(const NativeCommandItem& item) {
    if (item.sessionId.isEmpty() || item.threadId.isEmpty() || item.turnId.isEmpty() || item.itemId.isEmpty()) return {};
    const auto key = itemKey(item);
    if (!entries_.contains(key)) {
        ProjectCommandRecord record;
        record.native = true;
        record.kind = item.kind;
        record.sessionId = item.sessionId;
        record.threadId = item.threadId;
        record.turnId = item.turnId;
        record.callId = item.itemId;
        record.requestId = key;
        record.command = {item.command};
        record.cwd = item.cwd;
        record.status = "queued";
        record.startedMs = QDateTime::currentMSecsSinceEpoch();
        entries_.insert(key, {record});
    }
    return key;
}

QList<ProjectCommandRecord> ApprovalModule::Pending(const QString& sessionId) const {
    QList<ProjectCommandRecord> rows;
    for (const auto& id : manualPending_) {
        const auto it=entries_.constFind(id);
        if (it!=entries_.cend() && it->record.sessionId==sessionId && it->record.status=="pending") rows << it->record;
    }
    for (auto it = nativePrompts_.cbegin(); it != nativePrompts_.cend(); ++it) {
        const auto entry = entries_.constFind(it->recordId);
        if (entry == entries_.cend() || entry->record.sessionId != sessionId) continue;
        auto row = entry->record;
        row.requestId = it.key();
        row.command = {it->command};
        row.cwd = it->cwd;
        row.reason = it->reason;
        row.kind = it->kind;
        row.status = "pending";
        rows << row;
    }
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
        return a.startedMs < b.startedMs || (a.startedMs == b.startedMs && a.requestId < b.requestId);
    });
    return rows;
}

QString ApprovalModule::RequestNativeApproval(const NativeCommandItem& item, const QString& approvalId,
                                              const QString& reason, NativeDecision reply) {
    if (!reply) return {};
    if (item.kind == "autoReview" || approvalId.isEmpty() || (item.command.isEmpty() && reason.isEmpty())) {
        reply("cancel");
        return {};
    }
    const auto id = EnsureNative(item);
    if (id.isEmpty()) { reply("cancel"); return {}; }
    auto& record = entries_[id].record;
    if (record.nativeFinal || record.status == "stopping") { reply("cancel"); return {}; }
    for (auto it = nativePrompts_.begin(); it != nativePrompts_.end(); ++it) {
        if (it->recordId != id || it->approvalId != approvalId) continue;
        if (it->command != item.command || it->reason != reason || it->cwd != item.cwd || it->kind != item.kind) { reply("cancel"); return {}; }
        it->replies.append(std::move(reply));
        return it.key();
    }
    for (const auto& value : record.approvalHistory) {
        const auto previous = value.toObject();
        if (previous["approvalId"] != approvalId) continue;
        const auto decision = previous["decision"].toString();
        if (decision == "accept" || decision == "decline" || decision == "cancel") {
            // Never reuse historical consent or reopen a request the user has already answered.
            reply(decision == "decline" ? QStringLiteral("decline") : QStringLiteral("cancel"));
            return {};
        }
    }
    // Only a live checkpoint can be decided. An old button press must never approve a reissued request.
    const auto promptId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    NativePrompt prompt{id, approvalId, item.command, item.cwd, reason, item.kind, {std::move(reply)}};
    record.approvalHistory.insert(promptId, QJsonObject{{"approvalId", approvalId}, {"command", item.command},
        {"cwd", item.cwd}, {"kind",item.kind}, {"reason", reason}, {"decision","pending"}, {"requestedMs", QDateTime::currentMSecsSinceEpoch()}});
    record.reason = reason;
    QString error;
    if (!Save(record, error)) {
        qWarning().noquote() << error;
        record.approvalHistory.remove(promptId);
        prompt.replies.first()("cancel");
        return {};
    }
    nativePrompts_.insert(promptId, std::move(prompt));
    Notify(item.sessionId);
    return promptId;
}

bool ApprovalModule::FinishPrompt(const QString& promptId, const QString& decision, bool answer, QString& error) {
    auto it = nativePrompts_.find(promptId);
    if (it == nativePrompts_.end()) return false;
    const auto prompt = std::move(*it);
    nativePrompts_.erase(it);
    auto& record = entries_[prompt.recordId].record;
    auto history = record.approvalHistory.value(promptId).toObject();
    history["decision"] = decision;
    history["decidedMs"] = QDateTime::currentMSecsSinceEpoch();
    record.approvalHistory[promptId] = history;
    // Approval is a decision, not evidence of process execution. The item event owns that transition.
    if (!record.nativeFinal && (record.status == "queued" || record.status == "approved")) {
        if (decision == "accept") record.status = "approved";
        else if (onlyRefused(record, "decline")) record.status = "denied";
        else if (onlyRefused(record, "cancel")) record.status = "cancelled";
    }
    if (prompt.kind == "permission" && answer) {
        if (decision == "accept") record.status = "granted";
        record.nativeFinal = true;
    }
    const bool saved = Save(record, error);
    if (!saved) {
        qWarning().noquote() << error;
        history["decision"] = "cancel";
        record.approvalHistory[promptId] = history;
        if (record.status == "approved" || record.status == "granted") {
            record.status = "unknown";
            record.nativeFinal = false;
        }
    }
    const auto owner = record.sessionId;
    rows_.remove(owner); // A decision callback may synchronously inspect or update its command.
    if (answer) for (const auto& reply : prompt.replies) reply(saved ? decision : QStringLiteral("cancel"));
    Notify(owner);
    return saved;
}

void ApprovalModule::ResolveNativeApproval(const QString& promptId) {
    QString error;
    FinishPrompt(promptId, "resolved", false, error);
}

void ApprovalModule::ClearNativePrompts(const QString& recordId, const QString& decision, bool reply) {
    for (const auto& promptId : nativePrompts_.keys()) {
        const auto it = nativePrompts_.constFind(promptId);
        if (it == nativePrompts_.cend() || it->recordId != recordId) continue;
        QString error;
        FinishPrompt(promptId, decision, reply, error);
    }
}

void ApprovalModule::ObserveNative(const NativeCommandItem& item, const QString& status, const QString& output,
                                   std::optional<int> code) {
    if (item.kind == "autoReview") return;
    if (status != "running" && status != "completed" && status != "failed" &&
        status != "denied" && status != "cancelled" && status != "unknown") return;
    const auto id = EnsureNative(item);
    if (id.isEmpty()) return;
    auto& r = entries_[id].record;
    if (r.nativeFinal) return;
    const auto oldStatus = r.status;
    if (!item.command.isEmpty()) r.command = {item.command};
    if (!item.cwd.isEmpty()) r.cwd = item.cwd;
    if (!output.isEmpty()) r.output = output;
    if (code) r.exitCode = code;
    if (status == "running") {
        if (oldStatus != "stopping") r.status = status;
    } else {
        r.status = status;
        if (!code && (status == "failed" || status == "denied")) {
            if (onlyRefused(r, "cancel")) r.status = "cancelled";
            else if (onlyRefused(r, "decline")) r.status = "denied";
        }
        r.nativeFinal = status != "unknown";
    }
    // The final snapshot includes aggregate output. Avoid synchronous disk I/O on each streamed delta.
    if (r.status != oldStatus || status != "running") {
        SaveObservation(entries_[id]);
    }
    if (status != "running") ClearNativePrompts(id, "resolved", false);
    Notify(item.sessionId,id);
}

void ApprovalModule::CancelNative(const QString& id, bool disconnected) {
    ClearNativePrompts(id, disconnected ? QStringLiteral("disconnected") : QStringLiteral("cancel"), !disconnected);
    auto& r = entries_[id].record;
    if (r.nativeFinal || r.status == "denied" || r.status == "cancelled") return;
    if (r.kind == "autoReview" && !disconnected) return; // Wait for the reviewer's actual decision.
    if (onlyRefused(r, "cancel") && r.output.isEmpty()) r.status = "cancelled";
    else r.status = disconnected ? "unknown" : "stopping";
    QString error;
    if (!Save(r, error)) qWarning().noquote() << error;
    Notify(r.sessionId);
}

void ApprovalModule::ObserveAutoReview(const NativeApprovalReview& review) {
    const auto& s = review.status;
    if (s != "inProgress" && s != "approved" && s != "denied" && s != "timedOut" && s != "aborted") return;
    if (review.item.kind != "autoReview") return;
    const auto id = EnsureNative(review.item);
    if (id.isEmpty()) return;
    auto& row = entries_[id].record;
    if (row.nativeFinal || (!row.targetItemId.isEmpty() && row.targetItemId != review.targetItemId)) return;
    row.status = s;
    row.nativeFinal = s != "inProgress";
    row.targetItemId = review.targetItemId;
    row.riskLevel = review.riskLevel;
    row.reason = review.rationale;
    row.command = {review.item.command};
    row.cwd = review.item.cwd;
    if (review.startedMs > 0) row.startedMs = review.startedMs;
    QString error;
    if (!Save(row, error)) qWarning().noquote() << error;
    Notify(row.sessionId);
}

void ApprovalModule::EndNativeTurn(const QString& sessionId, const QString& threadId, const QString& turnId) {
    if (sessionId.isEmpty() || threadId.isEmpty() || turnId.isEmpty()) return;
    for (const auto& id : entries_.keys()) {
        const auto r = entries_.value(id).record;
        if (!r.native || r.nativeFinal || r.sessionId != sessionId || r.threadId != threadId || r.turnId != turnId) continue;
        ClearNativePrompts(id, "resolved", false);
        auto& row = entries_[id].record;
        if (onlyRefused(row, "decline")) row.status = "denied";
        else if (onlyRefused(row, "cancel")) row.status = "cancelled";
        else row.status = "unknown";
        QString error;
        if (!Save(row, error)) qWarning().noquote() << error;
        Notify(sessionId);
    }
}
