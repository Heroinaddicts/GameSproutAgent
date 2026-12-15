#include "AgentTaskModule.h"
#include "AgentStateFile.h"
#include "ICollaborationModule.h"
#include "IProjectExecutionModule.h"
#include "IProjectModule.h"
#include "ISessionRoster.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <algorithm>

namespace {
bool earlier(const AgentTaskRecord& a, const AgentTaskRecord& b) {
    return a.createdMs < b.createdMs || (a.createdMs == b.createdMs && a.id < b.id);
}

QString taskId(const QString& session, const QString& thread, const QString& turn, const QString& call) {
    const QJsonDocument identity(QJsonArray{session, thread, turn, call});
    return QString::fromLatin1(QCryptographicHash::hash(identity.toJson(QJsonDocument::Compact),
                                                       QCryptographicHash::Sha256).toHex());
}

bool valid(const AgentTaskSpec& s) {
    return (s.kind == "read" || s.kind == "test") && !s.goal.trimmed().isEmpty() &&
        !s.scope.trimmed().isEmpty() && !s.acceptance.trimmed().isEmpty() &&
        (s.budgetTokens == 8192 || s.budgetTokens == 16384 || s.budgetTokens == 32768 || s.budgetTokens == 65536);
}

QJsonObject encode(const AgentTaskRecord& r) {
    const auto& s = r.spec;
    return {{"id",r.id}, {"session",r.sessionId}, {"parentThread",r.parentThreadId}, {"parentTurn",r.parentTurnId},
            {"call",r.callId}, {"cwd",r.cwd}, {"createdMs",r.createdMs}, {"title",s.title},
            {"goal",s.goal}, {"scope",s.scope}, {"input",s.input}, {"acceptance",s.acceptance},
            {"kind",s.kind}, {"budgetTokens",s.budgetTokens}};
}
}

bool AgentTaskModule::Initialize(AgentApp::AgentModuleApi* api) {
    collaboration_ = api->GetAgentModule<ICollaborationModule>("CollaborationModule");
    roster_ = api->GetAgentModule<ISessionRoster>("SessionModule");
    execution_ = api->GetAgentModule<IProjectExecutionModule>("ProjectExecutionModule");
    return AgentGetModule(api, projects_, ProjectModule);
}

bool AgentTaskModule::Launch(AgentApp::AgentModuleApi*) {
    const QDir dir(QDir(projects_->DataDirectory()).filePath("agent-tasks"));
    directory_ = dir.absolutePath();
    if (!dir.mkpath(".")) return false;
    for (const auto& file : dir.entryList({"*.json"}, QDir::Files)) {
        QJsonObject obj;
        QString error;
        if (!AgentApp::StateFile::Load(dir.filePath(file), obj, error)) { qCritical().noquote() << error; return false; }
        AgentTaskRecord r;
        r.id = obj["id"].toString();
        r.sessionId = obj["session"].toString();
        r.parentThreadId = obj["parentThread"].toString();
        r.parentTurnId = obj["parentTurn"].toString();
        r.callId = obj["call"].toString();
        r.cwd = obj["cwd"].toString();
        r.createdMs = obj["createdMs"].toInteger();
        r.spec = {obj["title"].toString(), obj["goal"].toString(), obj["scope"].toString(),
                  obj["input"].toString(), obj["acceptance"].toString(), obj["kind"].toString(),
                  obj["budgetTokens"].toInt()};
        if (file != r.id + ".json" || r.id != taskId(r.sessionId, r.parentThreadId, r.parentTurnId, r.callId) ||
            r.sessionId.isEmpty() || r.parentThreadId.isEmpty() || r.parentTurnId.isEmpty() ||
            r.callId.isEmpty() || r.cwd.isEmpty() || !valid(r.spec)) {
            qCritical() << "Invalid agent task record" << dir.filePath(file);
            return false;
        }
        records_.insert(r.id, r);
        bySession_[r.sessionId].append(r);
    }
    for (auto& rows : bySession_) std::sort(rows.begin(), rows.end(), earlier);
    if (collaboration_) {
        factsSubscription_ = collaboration_->Subscribe([this](const QString& project, qint64) {
            requirements_.remove(project);
        });
    }
    return true;
}

bool AgentTaskModule::Create(const ProjectToolCall& owner, const AgentTaskSpec& input, AgentTaskRecord& task,
                             bool& created, QString& error) {
    created = false;
    if (owner.sessionId.isEmpty() || owner.threadId.isEmpty() || owner.turnId.isEmpty() || owner.callId.isEmpty() ||
        owner.cwd.isEmpty() || !valid(input)) {
        error = QStringLiteral("需要有效的父会话、任务目标、范围、完成条件、类型和子 Agent 预算。");
        return false;
    }
    auto spec = input;
    if (spec.title.trimmed().isEmpty()) spec.title = spec.goal.simplified().left(60);
    const auto id = taskId(owner.sessionId, owner.threadId, owner.turnId, owner.callId);
    auto previous = records_.constFind(id);
    if (previous != records_.cend()) {
        if (previous->spec != spec || previous->cwd != owner.cwd) {
            error = QStringLiteral("同一次委派已登记了其他任务内容。");
            return false;
        }
        task = *previous;
        return true;
    }
    AgentTaskRecord r{id, owner.sessionId, owner.threadId, owner.turnId, owner.callId, spec, owner.cwd,
                      QDateTime::currentMSecsSinceEpoch()};
    if (!AgentApp::StateFile::Save(QDir(directory_).filePath(id + ".json"), encode(r), error)) return false;
    records_.insert(id, r);
    auto& rows = bySession_[r.sessionId];
    rows.insert(std::lower_bound(rows.cbegin(), rows.cend(), r, earlier) - rows.cbegin(), r);
    task = r;
    created = true;
    for (const auto token : listeners_.keys()) {
        const auto callback = listeners_.value(token);
        if (callback) callback(r.sessionId);
    }
    return true;
}

QList<AgentTaskRecord> AgentTaskModule::Records(const QString& sessionId) const {
    return bySession_.value(sessionId);
}

QStringList AgentTaskModule::SessionIds() const {
    return bySession_.keys();
}

quint64 AgentTaskModule::Subscribe(std::function<void(const QString&)> listener) {
    if (!listener) return 0;
    listeners_.insert(++nextToken_, std::move(listener));
    return nextToken_;
}

void AgentTaskModule::Release(AgentApp::AgentModuleApi*) noexcept {
    if (factsSubscription_) collaboration_->Unsubscribe(factsSubscription_);
    factsSubscription_ = 0;
    requirements_.clear();
    collaboration_ = nullptr;
    roster_ = nullptr;
    execution_ = nullptr;
    listeners_.clear();
    bySession_.clear();
    records_.clear();
    projects_ = nullptr;
}
