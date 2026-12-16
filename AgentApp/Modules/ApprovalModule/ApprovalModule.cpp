#include "ApprovalModule.h"
#include "AgentStateFile.h"
#include "IProjectModule.h"
#include <QJsonArray>
#include <QDebug>
#include <QDir>
#include <algorithm>

namespace {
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
        r.kind = obj["kind"].toString();
        if (r.sessionId.isEmpty() || r.threadId.isEmpty() || r.turnId.isEmpty() || r.callId.isEmpty() ||
            r.kind.isEmpty() || !obj["nativeFinal"].isBool() || !obj["approvals"].isObject() ||
            ItemKey({r.sessionId,r.threadId,r.turnId,r.callId,{},{},r.kind}) != r.requestId) continue;
        r.targetItemId = obj["targetItemId"].toString();
        r.riskLevel = obj["riskLevel"].toString();
        r.nativeFinal = obj["nativeFinal"].toBool();
        r.approvalHistory = obj["approvals"].toObject();
        if (!r.nativeFinal) {
            for (const auto& key : r.approvalHistory.keys()) {
                auto prompt = r.approvalHistory.value(key).toObject();
                if (prompt["decision"] == "pending") {
                    prompt["decision"] = "disconnected";
                    r.approvalHistory.insert(key, prompt);
                }
            }
            if (r.status != "denied" && r.status != "cancelled") r.status = "unknown";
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
    obj.insert("kind", r.kind);
    obj.insert("nativeFinal", r.nativeFinal);
    obj.insert("approvals", r.approvalHistory);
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
        for (const auto& prompt : nativePrompts_) if (prompt.recordId == r.requestId) { r.status = "pending"; break; }
        rows << r;
    }
    std::sort(rows.begin(), rows.end(), before);
    return rows;
}

bool ApprovalModule::Decide(const QString& sessionId, const QString& id, bool allow, QString& error) {
    const auto prompt = nativePrompts_.constFind(id);
    if (prompt == nativePrompts_.cend() || entries_.value(prompt->recordId).record.sessionId != sessionId) {
        error = QStringLiteral("该审批已失效或不属于当前会话");
        return false;
    }
    return FinishPrompt(id, allow ? "accept" : "decline", true, error);
}

void ApprovalModule::Cancel(const QString& sessionId, const QString& turnId, bool disconnected,
                            const QString& callId, const QString& threadId) {
    // A decision callback can re-enter the adapter. Iterate stable record IDs.
    for (const auto& id : entries_.keys()) {
        const auto entry = entries_.constFind(id);
        if (entry == entries_.cend()) continue;
        const auto& r = entry->record;
        if (r.sessionId != sessionId || (!threadId.isEmpty() && r.threadId != threadId) ||
            (!turnId.isEmpty() && r.turnId != turnId) || (!callId.isEmpty() && r.callId != callId)) continue;
        CancelNative(id, disconnected);
    }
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
    nativePrompts_.clear();
    entries_.clear();
    projects_ = nullptr;
}
