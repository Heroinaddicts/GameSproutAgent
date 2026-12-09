#include "ToolRunModule.h"
#include "AgentStateFile.h"
#include "IProjectModule.h"
#include "IsolatedCommand.h"
#include "TicketBuildTool.h"
#include "TicketFileTools.h"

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

void captureWorkspace(ProjectToolRecord& record) {
    const auto& call = record.call;
    if (call.ticketNumber <= 0) return;
    QDir ticket(call.ticketDirectory.isEmpty() ? QFileInfo(call.cwd).absolutePath() : call.ticketDirectory);
    QJsonObject identity;
    QString error;
    if (AgentApp::StateFile::Load(ticket.filePath("identity.json"), identity, error))
        record.workspaceId = identity.value("workspaceId").toString();
    // The relay also compares discovery receipts with sibling imports when restoring a ticket.
    QFile imports(ticket.filePath("imports.json"));
    if (!imports.exists()) record.importsVersion = digest(QString{});
    else if (imports.open(QIODevice::ReadOnly))
        record.importsVersion = QString::fromLatin1(QCryptographicHash::hash(imports.readAll(), QCryptographicHash::Sha256).toHex());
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

QJsonArray ToolRunModule::Definitions() const {
    auto defs = ProjectReadTools::Definitions();
    defs.append(IsolatedCommand::Definition());
    defs.append(TicketBuildTool::Definition());
    for (const auto& def : TicketFileTools::Definitions()) defs.append(def);
    return defs;
}

QString ToolRunModule::Directory(const QString& sessionId) const {
    return QDir(root_).filePath(digest(sessionId));
}

bool ToolRunModule::Save(const ProjectToolRecord& r, const QString& output, QString& error, const QJsonObject& details) const {
    const auto& c = r.call;
    const QDir dir(Directory(c.sessionId));
    if (!dir.mkpath(".")) {
        error = QStringLiteral("无法创建本次工具记录目录");
        return false;
    }
    QJsonObject row{{"session", c.sessionId}, {"thread", c.threadId}, {"turn", c.turnId}, {"id", c.callId},
         {"cwd", c.cwd}, {"name", c.name}, {"args", c.arguments}, {"status", r.status},
         {"startedMs", r.startedMs}, {"summary", r.summary}, {"output", output}};
    if (c.ticketNumber > 0) {
        row["ticketNumber"] = c.ticketNumber;
        row["ticketRevision"] = c.ticketRevision;
        row["workspaceId"] = r.workspaceId;
        if (!c.ticketDirectory.isEmpty()) row["ticketDirectory"] = c.ticketDirectory;
        if (!r.importsVersion.isEmpty()) row["importsVersion"] = r.importsVersion;
        if (c.name == "run_isolated_command" && details.value("workspaceChanged").isBool())
            row["workspaceChanged"] = details.value("workspaceChanged");
    }
    return AgentApp::StateFile::Save(dir.filePath(filename(c)), row, error);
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
            json["id"].toString(), json["cwd"].toString(), json["name"].toString(), json["args"].toObject(),
            json["ticketNumber"].toInteger(), json["ticketRevision"].toInt()};
        call.ticketDirectory = json["ticketDirectory"].toString();
        if (call.sessionId != sessionId || filename(call) != file) continue;
        ProjectToolRecord record{call, json["status"].toString(), json["summary"].toString(),
                                 json["startedMs"].toInteger(), json["workspaceId"].toString(), json["importsVersion"].toString()};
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
    Schedule(call, std::move(completion), [call](const std::atomic_bool& flag) {
        auto args = call.arguments;
        args.remove("root");
        return ProjectReadTools::Execute(call.cwd, call.name, args, flag);
    });
}

void ToolRunModule::ExecuteIsolated(const ProjectToolCall& call, const QStringList& writable, const QString& ticket, Completion completion) {
    QStringList readReceipts;
    if (call.name == "ticket_apply_patch" && (call.arguments.contains("start_line") || call.arguments.contains("draft_id"))) {
        const QDir directory(Directory(call.sessionId));
        const auto& history = History(call.sessionId);
        for (auto it = history.crbegin(); it != history.crend(); ++it) {
            const auto& prior = it->call;
            if (it->status == "completed" && prior.name == "ticket_read_file" && prior.threadId == call.threadId
                && prior.cwd == call.cwd
                && prior.ticketNumber == call.ticketNumber && prior.ticketRevision == call.ticketRevision
                && prior.arguments.value("path") == call.arguments.value("path"))
                readReceipts.append(directory.filePath(filename(prior)));
        }
    }
    const auto receiptDirectory = Directory(call.sessionId);
    Schedule(call, std::move(completion), [call,writable,ticket,readReceipts,receiptDirectory](const std::atomic_bool& flag) {
        if (IIsolatedCommand::IsFileTool(call.name))
            return TicketFileTools::Execute(call, writable, ticket, flag, readReceipts, receiptDirectory);
        return IsolatedCommand::Execute(call, writable, ticket, flag);
    });
}

void ToolRunModule::Schedule(const ProjectToolCall& call, Completion completion,
                            std::function<ProjectReadTools::Result(const std::atomic_bool&)> operation) {
    if (!completion) return;
    if (call.sessionId.isEmpty() || call.threadId.isEmpty() || call.turnId.isEmpty() ||
        call.callId.isEmpty() || call.cwd.isEmpty()) {
        completion(false, QStringLiteral("项目工具请求缺少会话或工作区"));
        return;
    }
    auto& records = History(call.sessionId);
    for (const auto& r : records) {
        if (!sameCall(r.call, call)) continue;
        // Older command receipts predate ticket metadata. Replay only the original
        // session, thread, turn, call ID, command and private directory in that case.
        const bool legacyCommand = !r.call.ticketNumber && call.ticketNumber > 0 && r.call.name == "run_isolated_command";
        if (r.call.name != call.name || r.call.arguments != call.arguments || r.call.cwd != call.cwd ||
            (!legacyCommand && (r.call.ticketNumber != call.ticketNumber || r.call.ticketRevision != call.ticketRevision))) {
            completion(false, QStringLiteral("重复调用的参数与原记录不符"));
            return;
        }
        for (const auto& job : jobs_) {
            if (sameCall(job->record.call, call)) {
                job->callbacks.append(std::move(completion));
                return;
            }
        }
        QJsonObject prior;
        QString error;
        if (!AgentApp::StateFile::Load(QDir(Directory(call.sessionId)).filePath(filename(call)), prior, error)
            || !prior.contains("output")) {
            completion(false, r.status != "completed" && !r.summary.isEmpty() ? r.summary : QStringLiteral("无法恢复已执行的工具结果"));
            return;
        }
        completion(r.status == "completed", prior["output"].toString());
        return;
    }

    auto job = std::make_shared<Job>();
    job->record = {call, "running", {}, QDateTime::currentMSecsSinceEpoch()};
    captureWorkspace(job->record);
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
    job->result = QtConcurrent::run(&pool_, [operation=std::move(operation), flag = job->cancelled] {
        return operation(*flag);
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
    QJsonObject details;
    bool success = false;
    if (job->cancelled->load()) {
        r.status = "cancelled";
        output = QStringLiteral("已停止本次项目工具调用");
    } else {
        const auto result = job->result.result();
        success = result.success;
        output = result.text;
        details = result.details;
        r.status = success ? "completed" : "failed";
    }
    const auto& call = r.call;
    const auto bodyField = call.name == "ticket_create_file" ? "content" : "new_text";
    if (!success && !r.workspaceId.isEmpty() && (call.name=="ticket_create_file" || call.name=="ticket_apply_patch")
        && call.arguments[bodyField].isString()) {
        auto failure = QJsonDocument::fromJson(output.toUtf8()).object();
        if (failure.isEmpty()) failure["message"] = output;
        failure["ok"] = false;
        failure["draft_id"] = QFileInfo(filename(call)).completeBaseName();
        failure["recovery"] = "The host retained your exact text. Use this draft_id instead of retyping it, with the current path and expected_version.";
        output = QString::fromUtf8(QJsonDocument(failure).toJson(QJsonDocument::Compact));
    }
    r.summary = output.left(1000);
    QString error;
    if (!Save(r, output, error, details)) {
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
