#include "ApprovalModule.h"
#include "AgentStateFile.h"
#include "IProjectModule.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <algorithm>

namespace {
QString requestKey(const ProjectToolCall& c) {
    const QByteArray identity = QJsonDocument(QJsonArray{c.sessionId, c.threadId, c.turnId, c.callId}).toJson(QJsonDocument::Compact);
    return QString::fromLatin1(QCryptographicHash::hash(identity, QCryptographicHash::Sha256).toHex());
}

QString replyText(const ProjectCommandRecord& r) {
    QString text = r.status;
    if (r.exitCode) text += QStringLiteral(" · exit code %1").arg(*r.exitCode);
    if (!r.output.isEmpty()) text += '\n' + r.output;
    return text;
}

bool before(const ProjectCommandRecord& a, const ProjectCommandRecord& b) {
    return a.startedMs < b.startedMs || (a.startedMs == b.startedMs && a.requestId < b.requestId);
}
}

bool ApprovalModule::Initialize(AgentApp::AgentModuleApi* api) {
    return AgentGetModule(api, projects_, ProjectModule);
}

bool ApprovalModule::Launch(AgentApp::AgentModuleApi*) {
    observations_.setMaxThreadCount(1);
    directory_ = QDir(projects_->DataDirectory()).filePath("project-commands");
    QDir dir(directory_);
    if (!dir.mkpath(".")) return false;
    for (const auto& file : dir.entryList({"*.json"}, QDir::Files)) {
        QJsonObject obj;
        QString error;
        if (!AgentApp::StateFile::Load(dir.filePath(file), obj, error)) { qWarning().noquote() << error; continue; }
        ProjectCommandRecord r;
        r.requestId = obj["id"].toString();
        if (r.requestId + ".json" != file) continue;
        r.sessionId = obj["session"].toString();
        r.threadId = obj["thread"].toString();
        r.turnId = obj["turn"].toString();
        r.callId = obj["call"].toString();
        r.cwd = obj["cwd"].toString();
        r.reason = obj["reason"].toString();
        r.status = obj["status"].toString();
        r.startedMs = obj["startedMs"].toInteger();
        for (const auto arg : obj["argv"].toArray()) r.command << arg.toString();
        r.output = obj["output"].toString();
        if (obj["exitCode"].isDouble()) r.exitCode = obj["exitCode"].toInt();
        r.native = obj["native"].toBool();
        r.kind = obj["kind"].toString("command");
        r.targetItemId = obj["targetItemId"].toString();
        r.riskLevel = obj["riskLevel"].toString();
        r.nativeFinal = obj["nativeFinal"].toBool();
        r.approvalHistory = obj["approvals"].toObject();
        if (r.native && !r.nativeFinal) {
            for (const auto& key : r.approvalHistory.keys()) {
                auto prompt = r.approvalHistory.value(key).toObject();
                if (prompt["decision"] == "pending") {
                    prompt["decision"] = "disconnected";
                    r.approvalHistory.insert(key, prompt);
                }
            }
            if (r.status != "denied" && r.status != "cancelled") r.status = "unknown";
            if (!Save(r, error)) qWarning().noquote() << error;
        } else if (!r.native && (r.status == "running" || r.status == "stopping" || r.status == "pending")) {
            const bool pending = r.status == "pending";
            r.status = pending ? "cancelled" : "unknown";
            r.output += pending ? QStringLiteral("\n客户端已关闭，本次审批失效。")
                                : QStringLiteral("\n客户端已关闭，无法核实最终退出状态。");
            if (!Save(r, error)) qWarning().noquote() << error;
        }
        entries_.insert(r.requestId, {r});
    }
    return true;
}

static bool persist(const QString& directory, const ProjectCommandRecord& r, QString& error) {
    QJsonObject obj{{"id", r.requestId}, {"session", r.sessionId}, {"thread", r.threadId}, {"turn", r.turnId},
                    {"call", r.callId}, {"cwd", r.cwd}, {"reason", r.reason}, {"status", r.status},
                    {"argv", QJsonArray::fromStringList(r.command)}, {"startedMs", r.startedMs}, {"output", r.output}};
    if (r.exitCode) obj.insert("exitCode", *r.exitCode);
    if (r.kind == "autoReview") {
        obj.insert("targetItemId", r.targetItemId);
        obj.insert("riskLevel", r.riskLevel);
    }
    if (r.native) {
        obj.insert("kind", r.kind);
        obj.insert("native", true);
        obj.insert("nativeFinal", r.nativeFinal);
        obj.insert("approvals", r.approvalHistory);
    }
    return AgentApp::StateFile::Save(QDir(directory).filePath(r.requestId + ".json"), obj, error);
}

bool ApprovalModule::Save(const ProjectCommandRecord& r, QString& error) const {
    // Authorization and cancellation have to be durable before replying.
    // Invalidate queued observations and serialize only against an in-flight
    // write for this request. Never wait for unrelated commands.
    const auto it=entries_.constFind(r.requestId);
    if (it==entries_.cend() || !it->write) return persist(directory_,r,error);
    const auto& state=it->write;
    ++state->generation;
    std::lock_guard lock(state->mutex);
    state->retry=!persist(directory_,r,error);
    return !state->retry;
}

void ApprovalModule::SaveObservation(Entry& entry) {
    // Live native item events report execution already authorized by Codex.
    // A later observation contains the entire command state and supersedes
    // any older one that has not started writing yet.
    if (!entry.write) entry.write=std::make_shared<NativeWrite>();
    const auto& state=entry.write;
    const auto version=++state->generation;
    observations_.start([state,version,record=entry.record,directory=directory_] {
        std::lock_guard lock(state->mutex);
        if (version!=state->generation.load()) return;
        QString error;
        state->retry=!persist(directory,record,error);
        if (state->retry) qWarning().noquote()<<error;
    });
}

QList<ProjectCommandRecord> ApprovalModule::Records(const QString& sessionId) const {
    const auto known=rows_.constFind(sessionId);
    if (known!=rows_.cend()) return known.value();
    auto& rows=rows_[sessionId];
    for (const auto& e : entries_) if (e.record.sessionId == sessionId) {
        auto r = e.record;
        if (r.native) {
            for (const auto& prompt : nativePrompts_) if (prompt.recordId == r.requestId) { r.status = "pending"; break; }
        }
        rows << r;
    }
    std::sort(rows.begin(), rows.end(), before);
    return rows;
}

void ApprovalModule::Submit(const ProjectToolCall& c, const QStringList& command, const QString& reason,
                            Start start, IToolRunModule::Completion reply) {
    const QString id = requestKey(c);
    auto it = entries_.find(id);
    if (it != entries_.end()) {
        const auto& r = it->record;
        if (r.cwd != c.cwd || r.command != command || r.reason != reason) {
            reply(false, QStringLiteral("重复调用与原命令不同"));
        } else if (r.status == "pending" || r.status == "running" || r.status == "stopping") {
            it->replies.append(std::move(reply));
        } else {
            reply(r.status == "completed", replyText(r));
        }
        return;
    }
    ProjectCommandRecord r{id, c.sessionId, c.threadId, c.turnId, c.callId, c.cwd, reason, "pending", {},
                           command, QDateTime::currentMSecsSinceEpoch(), {}};
    entries_.insert(id, {r, std::move(start), {std::move(reply)}});
    manualPending_.insert(id);
    QString error;
    if (!Save(r, error)) Close(id, "failed", error);
    else Notify(r.sessionId);
}

bool ApprovalModule::Decide(const QString& sessionId, const QString& id, bool allow, QString& error) {
    const auto prompt = nativePrompts_.constFind(id);
    if (prompt != nativePrompts_.cend()) {
        if (entries_.value(prompt->recordId).record.sessionId != sessionId) {
            error = QStringLiteral("该审批不属于当前会话");
            return false;
        }
        return FinishPrompt(id, allow ? "accept" : "decline", true, error);
    }
    auto it = entries_.find(id);
    if (it == entries_.end() || it->record.sessionId != sessionId || it->record.status != "pending" || !it->start) {
        error = QStringLiteral("该审批已失效或不属于当前会话");
        return false;
    }
    if (!allow) {
        Close(id, "denied", QStringLiteral("用户拒绝了此次命令。"));
        return true;
    }
    it->record.status = "running";
    if (!Save(it->record, error)) {
        Close(id, "failed", error);
        return false;
    }
    const auto entry = it->record;
    auto start = std::move(it->start);
    manualPending_.remove(id);
    rows_.remove(sessionId); // start() can synchronously inspect or finish this command.
    start(entry);
    Notify(sessionId);
    return true;
}

void ApprovalModule::Output(const QString& id, const QString& output) {
    auto it = entries_.find(id);
    if (it == entries_.end() || (it->record.status != "running" && it->record.status != "stopping")) return;
    it->record.output = it->stopError.isEmpty() ? output : it->stopError + '\n' + output;
    Notify(it->record.sessionId);
}

void ApprovalModule::Finish(const QString& id, std::optional<int> code, const QString& error) {
    auto it = entries_.find(id);
    if (it == entries_.end() || (it->record.status != "running" && it->record.status != "stopping")) return;
    it->record.exitCode = code;
    if (it->record.status == "stopping") Close(id, "cancelled", error);
    else Close(id, code == 0 && error.isEmpty() ? "completed" : "failed", error);
}

void ApprovalModule::StopFailed(const QString& id, const QString& error) {
    auto it = entries_.find(id);
    if (it == entries_.end() || it->record.status != "stopping") return;
    it->record.status = "running";
    it->stopError = QStringLiteral("停止命令未获执行端确认，仍在等待进程退出：") + error;
    it->record.output = it->stopError + '\n' + it->record.output;
    QString saveError;
    if (!Save(it->record, saveError)) qWarning().noquote() << saveError;
    Notify(it->record.sessionId);
}

void ApprovalModule::Close(const QString& id, const QString& status, const QString& message) {
    manualPending_.remove(id);
    auto& e = entries_[id];
    e.record.status = status;
    if (!message.isEmpty()) {
        if (!e.record.output.isEmpty()) e.record.output += '\n';
        e.record.output += message;
    }
    QString error;
    if (!Save(e.record, error)) { qWarning().noquote() << error; e.record.output += '\n' + error; }
    const QString text = replyText(e.record);
    const QString session = e.record.sessionId;
    const auto replies = std::exchange(e.replies, {});
    e.start = {};
    Notify(session);
    for (const auto& reply : replies) reply(status == "completed", text);
}

QStringList ApprovalModule::Cancel(const QString& sessionId, const QString& turnId, bool disconnected,
                                   const QString& callId, const QString& threadId) {
    QStringList terminate;
    const auto ids = entries_.keys();
    for (const auto& id : ids) {
        auto& r = entries_[id].record;
        if (r.sessionId != sessionId || (!threadId.isEmpty() && r.threadId != threadId) ||
            (!turnId.isEmpty() && r.turnId != turnId) ||
            (!callId.isEmpty() && r.callId != callId)) continue;
        if (r.native) { CancelNative(id, disconnected); continue; }
        if (r.status == "pending") Close(id, "cancelled", QStringLiteral("审批已取消，命令未启动。"));
        else if (r.status == "running" || r.status == "stopping") {
            if (disconnected) Close(id, "unknown", QStringLiteral("执行连接已断开，最终退出状态未知。"));
            else if (r.status != "stopping") {
                r.status = "stopping";
                QString error;
                if (!Save(r, error)) qWarning().noquote() << error;
                terminate << id;
                Notify(sessionId);
            }
        }
    }
    return terminate;
}

quint64 ApprovalModule::Subscribe(std::function<void(const QString&)> listener) {
    if (!listener) return 0;
    listeners_.insert(++nextId_, std::move(listener));
    return nextId_;
}

void ApprovalModule::Notify(QString sessionId, const QString& nativeId) {
    if (nativeId.isEmpty()) {
        rows_.remove(sessionId);
    } else if (auto it=rows_.find(sessionId); it!=rows_.end()) {
        auto row=entries_.constFind(nativeId)->record;
        for (const auto& prompt : std::as_const(nativePrompts_))
            if (prompt.recordId==nativeId) { row.status="pending"; break; }
        // Native shell items keep their start timestamp. Approval changes
        // and auto-reviews (whose timestamp can change) invalidate instead.
        auto& list=it.value();
        const auto pos=std::lower_bound(list.cbegin(),list.cend(),row,before);
        const auto index=pos-list.cbegin();
        if (pos!=list.cend() && pos->requestId==nativeId) list.replace(index,row);
        else list.insert(index,row);
    }
    for (const auto token : listeners_.keys()) {
        const auto fn = listeners_.value(token);
        if (fn) fn(sessionId);
    }
}

void ApprovalModule::Release(AgentApp::AgentModuleApi*) {
    listeners_.clear();
    observations_.waitForDone();
    for (const auto& entry : std::as_const(entries_)) {
        if (!entry.write || !entry.write->retry) continue;
        QString error;
        if (!persist(directory_,entry.record,error)) qCritical().noquote()<<error;
    }
    rows_.clear();
    manualPending_.clear();
    nativePrompts_.clear();
    entries_.clear();
    projects_ = nullptr;
}
