#include "ToolRunModule.h"
#include "AgentStateFile.h"
#include "IProjectModule.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QtConcurrentRun>
#include <algorithm>

namespace {
QString digest(const QString& value) {
    return QString::fromLatin1(QCryptographicHash::hash(value.toUtf8(), QCryptographicHash::Sha256).toHex());
}

QString filename(const ProjectToolCall& c) {
    return digest(c.threadId + QChar(0) + c.turnId + QChar(0) + c.callId) + ".json";
}

bool sameCall(const ProjectToolCall& a, const ProjectToolCall& b) {
    return a.sessionId == b.sessionId && a.threadId == b.threadId && a.turnId == b.turnId && a.callId == b.callId;
}
}

bool ToolRunModule::Initialize(AgentApp::AgentModuleApi* api) {
    pool_.setMaxThreadCount(2);
    return AgentGetModule(api, projects_, ProjectModule);
}

bool ToolRunModule::Launch(AgentApp::AgentModuleApi*) {
    root_ = QDir(projects_->DataDirectory()).filePath("project-tool-runs");
    return QDir().mkpath(root_);
}

QJsonArray ToolRunModule::Definitions() const { return ProjectReadTools::Definitions(); }

QString ToolRunModule::Directory(const QString& sessionId) const {
    return QDir(root_).filePath(digest(sessionId));
}

bool ToolRunModule::Save(const ProjectToolRecord& r, const QString& output, QString& error) const {
    const auto& c = r.call;
    const QDir dir(Directory(c.sessionId));
    if (!dir.mkpath(".")) {
        error = QStringLiteral("无法创建本次工具记录目录");
        return false;
    }
    return AgentApp::StateFile::Save(dir.filePath(filename(c)),
        {{"session", c.sessionId}, {"thread", c.threadId}, {"turn", c.turnId}, {"id", c.callId},
         {"cwd", c.cwd}, {"name", c.name}, {"args", c.arguments}, {"status", r.status},
         {"startedMs", r.startedMs}, {"summary", r.summary}, {"output", output}}, error);
}

QList<ProjectToolRecord>& ToolRunModule::History(const QString& sessionId) const {
    auto it = history_.find(sessionId);
    if (it != history_.end()) return it.value();
    auto& list = history_[sessionId];
    const QDir dir(Directory(sessionId));
    for (const auto& file : dir.entryList({"*.json"}, QDir::Files)) {
        QJsonObject json;
        QString error;
        if (!AgentApp::StateFile::Load(dir.filePath(file), json, error)) {
            qWarning().noquote() << error;
            continue;
        }
        ProjectToolCall call{json["session"].toString(), json["thread"].toString(), json["turn"].toString(),
            json["id"].toString(), json["cwd"].toString(), json["name"].toString(), json["args"].toObject()};
        if (call.sessionId != sessionId || filename(call) != file) continue;
        ProjectToolRecord record{call, json["status"].toString(), json["summary"].toString(),
                                 json["startedMs"].toInteger()};
        if (record.status == "running") {
            record.status = "cancelled";
            record.summary = QStringLiteral("上次运行在工具完成前结束");
            if (!Save(record, record.summary, error)) qWarning().noquote() << error;
        }
        list.append(record);
    }
    std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) {
        return a.startedMs < b.startedMs || (a.startedMs == b.startedMs && a.call.callId < b.call.callId);
    });
    return list;
}

QList<ProjectToolRecord> ToolRunModule::Records(const QString& sessionId) const {
    return sessionId.isEmpty() ? QList<ProjectToolRecord>{} : History(sessionId);
}

void ToolRunModule::Execute(const ProjectToolCall& call, Completion completion) {
    if (!completion) return;
    if (call.sessionId.isEmpty() || call.threadId.isEmpty() || call.turnId.isEmpty() ||
        call.callId.isEmpty() || call.cwd.isEmpty()) {
        completion(false, QStringLiteral("项目工具请求缺少会话或工作区"));
        return;
    }
    auto& records = History(call.sessionId);
    for (const auto& r : records) {
        if (!sameCall(r.call, call)) continue;
        if (r.call.name != call.name || r.call.arguments != call.arguments || r.call.cwd != call.cwd) {
            completion(false, QStringLiteral("重复调用的参数与原记录不符"));
            return;
        }
        for (const auto& job : jobs_) {
            if (sameCall(job->record.call, call)) {
                job->callbacks.append(std::move(completion));
                return;
            }
        }
        if (r.status == "failed" || r.status == "cancelled") {
            completion(false, r.summary);
            return;
        }
        QJsonObject prior;
        QString error;
        if (!AgentApp::StateFile::Load(QDir(Directory(call.sessionId)).filePath(filename(call)), prior, error)
            || !prior.contains("output")) {
            completion(false, QStringLiteral("无法恢复已执行的工具结果"));
            return;
        }
        completion(r.status == "completed", prior["output"].toString());
        return;
    }

    auto job = std::make_shared<Job>();
    job->record = {call, "running", {}, QDateTime::currentMSecsSinceEpoch()};
    QString error;
    if (!Save(job->record, {}, error)) {
        job->record.status = "failed";
        job->record.summary = error;
        records.append(job->record);
        Notify(call.sessionId);
        completion(false, error);
        return;
    }
    job->callbacks.append(std::move(completion));
    job->cancelled = std::make_shared<std::atomic_bool>(false);
    records.append(job->record);
    jobs_.append(job);
    job->result = QtConcurrent::run(&pool_, [call, flag = job->cancelled] {
        // The adapter resolved the requested label to call.cwd. Keep the original arguments in the audit record.
        auto args = call.arguments;
        args.remove("root");
        return ProjectReadTools::Execute(call.cwd, call.name, args, *flag);
    });
    Notify(call.sessionId);
}

void ToolRunModule::Cancel(const QString& sessionId, const QString& turnId) {
    for (const auto& job : jobs_) {
        const auto& c = job->record.call;
        if (c.sessionId == sessionId && (turnId.isEmpty() || c.turnId == turnId)) job->cancelled->store(true);
    }
}

void ToolRunModule::Finish(const std::shared_ptr<Job>& job, bool shuttingDown) {
    auto& r = job->record;
    QString output;
    bool success = false;
    if (job->cancelled->load()) {
        r.status = "cancelled";
        output = QStringLiteral("已停止本次项目工具调用");
    } else {
        const auto result = job->result.result();
        success = result.success;
        output = result.text;
        r.status = success ? "completed" : "failed";
    }
    r.summary = output.left(1000);
    QString error;
    if (!Save(r, output, error)) {
        qWarning().noquote() << error;
        success = false;
        r.status = "failed";
        r.summary = output = error;
    }
    for (auto& existing : history_[r.call.sessionId]) {
        if (sameCall(existing.call, r.call)) { existing = r; break; }
    }
    jobs_.removeOne(job);
    if (!shuttingDown) {
        Notify(r.call.sessionId);
        for (const auto& reply : job->callbacks) reply(success, output);
    }
}

void ToolRunModule::Update(AgentApp::AgentModuleApi*) {
    const auto snapshot = jobs_;
    for (const auto& job : snapshot) {
        if (job->result.isFinished()) Finish(job, false);
    }
}

quint64 ToolRunModule::Subscribe(std::function<void(const QString&)> listener) {
    if (!listener) return 0;
    listeners_.insert(++nextToken_, std::move(listener));
    return nextToken_;
}

void ToolRunModule::Notify(const QString& id) {
    const auto tokens = listeners_.keys();
    for (const auto token : tokens) {
        const auto fn = listeners_.value(token);
        if (fn) fn(id);
    }
}

void ToolRunModule::Release(AgentApp::AgentModuleApi*) {
    listeners_.clear();
    const auto pending = jobs_;
    for (const auto& job : pending) job->cancelled->store(true);
    pool_.waitForDone();
    for (const auto& job : pending) Finish(job, true);
    history_.clear();
    projects_ = nullptr;
}
