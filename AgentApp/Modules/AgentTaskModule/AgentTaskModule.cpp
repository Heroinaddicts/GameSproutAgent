#include "AgentTaskModule.h"
#include "AgentStateFile.h"
#include "IChangeSetModule.h"
#include "ICollaborationModule.h"
#include "IProjectExecutionModule.h"
#include "IProjectModule.h"
#include "ISessionRoster.h"
#include "../Shared/AgentRecordLoader.h"
#include "../Shared/ProjectFileAccess.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QTemporaryFile>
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
            {"kind",s.kind}, {"budgetTokens",s.budgetTokens}, {"verificationOnly",s.verificationOnly}};
}
}

bool AgentTaskModule::Initialize(AgentApp::AgentModuleApi* api) {
    collaboration_ = api->GetAgentModule<ICollaborationModule>("CollaborationModule");
    changes_ = api->GetAgentModule<IChangeSetModule>("ChangeSetModule");
    roster_ = api->GetAgentModule<ISessionRoster>("SessionModule");
    execution_ = api->GetAgentModule<IProjectExecutionModule>("ProjectExecutionModule");
    return AgentGetModule(api, projects_, ProjectModule);
}

bool AgentTaskModule::Launch(AgentApp::AgentModuleApi*) {
    const QDir dir(QDir(projects_->DataDirectory()).filePath("agent-tasks"));
    directory_ = dir.absolutePath();
    if (!dir.mkpath(".") || !dir.isReadable() || ProjectFileAccess::isLink(QFileInfo(directory_))) return false;
    const ProjectFileAccess::Directory root(directory_);
    QTemporaryFile probe(dir.filePath(".write-XXXXXX"));
    if (root.resolved.isEmpty() || !probe.open() || probe.write("1", 1) != 1 || !probe.flush() || !probe.remove())
        return false;
    const auto files = dir.entryInfoList({"*.json"}, QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
    const auto open = [path = root.resolved](const QFileInfo& file, QFile& input) {
        return !ProjectFileAccess::isLink(file) && file.isFile() && input.open(QIODevice::ReadOnly) &&
               ProjectFileAccess::openedWithin(path, input);
    };
    AgentRecordLoader::forEach(files, open, [this](const QFileInfo& file, const AgentRecordLoader::Record& record) {
        const auto& obj = record.object;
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
                  obj["budgetTokens"].toInt(), obj["verificationOnly"].toBool()};
        const auto derived = taskId(r.sessionId, r.parentThreadId, r.parentTurnId, r.callId);
        auto expected = encode(r);
        expected.insert("version", 1);
        if (record.error != QFileDevice::NoError || obj != expected || file.fileName() != r.id + ".json" ||
            r.id != derived || r.sessionId.isEmpty() || r.parentThreadId.isEmpty() || r.parentTurnId.isEmpty() ||
            r.callId.isEmpty() || r.cwd.isEmpty() || r.createdMs <= 0 || !valid(r.spec) ||
            (r.spec.kind == "test" && !r.spec.verificationOnly)) {
            // A damaged record can name three different slots. Never create a
            // replacement at any of them, even if the damaged file is renamed.
            ++damagedTasks_;
            static const QRegularExpression safeName(QStringLiteral(R"(\A[0-9a-f]{64}\.json\z)"));
            if (taskExamples_.size() < 3 && safeName.match(file.fileName()).hasMatch())
                taskExamples_ << file.fileName().left(12);
            reservedIds_.insert(file.completeBaseName().toLower());
            reservedIds_.insert(r.id.toLower());
            reservedIds_.insert(derived);
            return;
        }
        records_.insert(r.id, r);
        bySession_[r.sessionId].append(r);
    });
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
    spec.verificationOnly = owner.verificationOnly || spec.verificationOnly || spec.kind == "test";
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
    const QFileInfo target(QDir(directory_), id + ".json");
    if (reservedIds_.contains(id) || target.exists() || ProjectFileAccess::isLink(target) ||
        ProjectFileAccess::isLink(QFileInfo(directory_))) {
        error = QStringLiteral("子 Agent 任务记录异常，已保留原文件。请修复历史记录后重启。");
        return false;
    }
    AgentTaskRecord r{id, owner.sessionId, owner.threadId, owner.turnId, owner.callId, spec, owner.cwd,
                      QDateTime::currentMSecsSinceEpoch()};
    if (!AgentApp::StateFile::Save(target.filePath(), encode(r), error)) return false;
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

QStringList AgentTaskModule::TaskRecoveryWarnings() const {
    if (!damagedTasks_) return {};
    const auto location = QStringLiteral("agent-tasks") +
        (taskExamples_.isEmpty() ? QString{} : " / " + taskExamples_.join(QStringLiteral("、")));
    return {QStringLiteral("已隔离 %1 条异常的子 Agent 任务记录（%2），原文件已保留。请修复后重启。")
                .arg(damagedTasks_).arg(location)};
}

quint64 AgentTaskModule::Subscribe(std::function<void(const QString&)> listener) {
    if (!listener) return 0;
    listeners_.insert(++nextToken_, std::move(listener));
    return nextToken_;
}

void AgentTaskModule::Release(AgentApp::AgentModuleApi*) noexcept {
    workspaceChecks_.Close();
    workspacePreviews_.clear();
    if (factsSubscription_) collaboration_->Unsubscribe(factsSubscription_);
    factsSubscription_ = 0;
    requirements_.clear();
    collaboration_ = nullptr;
    changes_ = nullptr;
    roster_ = nullptr;
    execution_ = nullptr;
    listeners_.clear();
    bySession_.clear();
    records_.clear();
    reservedIds_.clear();
    damagedTasks_ = 0;
    taskExamples_.clear();
    projects_ = nullptr;
}
