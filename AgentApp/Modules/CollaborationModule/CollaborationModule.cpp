#include "CollaborationModule.h"
#include "AgentStateFile.h"
#include "IAgentTaskModule.h"
#include "IChangeSetModule.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QJsonArray>
#include <algorithm>
#include <limits>

namespace {
QString nextStatus(const CollaborationRequest& request, const QString& action, const QString& actor) {
    if (actor == request.requesterId) {
        if (action == "create" && request.revision == 0) return "open";
        if (action == "withdraw" && request.revision > 0 && request.status != "withdrawn" && request.status != "signed")
            return "withdrawn";
        if (request.status == "delivered" && action == "return") return "returned";
        if (request.status == "delivered" && action == "sign") return "signed";
    } else if (actor == request.responderId) {
        if (request.status == "open" && action == "accept") return "accepted";
        if ((request.status == "accepted" || request.status == "returned") && action == "deliver") return "delivered";
    }
    return {};
}

bool validDetail(const QString& action, const QString& note, const QStringList& paths) {
    if (action != "deliver" && !paths.isEmpty()) return false;
    return (action != "deliver" && action != "return") || !note.trimmed().isEmpty();
}

void appendEvent(CollaborationRequest& request, CollaborationEvent event, const QString& status) {
    request.status = status;
    request.revision = event.revision;
    request.deliveryVersion = event.deliveryVersion;
    request.history.append(std::move(event));
}

QJsonObject encode(const CollaborationRequest& request) {
    QJsonArray events;
    for (const auto& event : request.history)
        events.append(QJsonObject{{"action",event.action},{"actor",event.actorId},{"note",event.note},
            {"paths",QJsonArray::fromStringList(event.paths)},{"snapshot",event.snapshotId},
            {"operation",event.operationId},{"createdMs",event.createdMs},{"received",event.received}});
    return {{"number",request.number},{"project",request.projectId},{"requester",request.requesterId},
            {"responder",request.responderId},{"title",request.title},{"acceptance",request.acceptance},
            {"task",request.taskId},{"events",events}};
}

bool decode(const QJsonObject& object, CollaborationRequest& request) {
    request.number = object["number"].toInteger();
    request.projectId = object["project"].toString();
    request.requesterId = object["requester"].toString();
    request.responderId = object["responder"].toString();
    request.title = object["title"].toString();
    request.acceptance = object["acceptance"].toString();
    request.taskId = object["task"].toString();
    if (request.number < 1 || request.projectId.isEmpty() || request.requesterId.isEmpty() ||
        request.responderId.isEmpty() || request.requesterId == request.responderId ||
        request.title.trimmed().isEmpty() || request.acceptance.trimmed().isEmpty()) return false;
    for (const auto value : object["events"].toArray()) {
        const auto row = value.toObject();
        CollaborationEvent e;
        e.action = row["action"].toString();
        e.actorId = row["actor"].toString();
        e.note = row["note"].toString();
        e.snapshotId = row["snapshot"].toString();
        if (!row["paths"].isArray() || !row["received"].isBool()) return false;
        for (const auto path : row["paths"].toArray()) {
            if (!path.isString() || path.toString().isEmpty()) return false;
            e.paths << path.toString();
        }
        e.operationId = row["operation"].toString();
        e.received = row["received"].toBool();
        e.createdMs = row["createdMs"].toInteger();
        const auto status = nextStatus(request,e.action,e.actorId);
        if (status.isEmpty() || e.operationId.isEmpty() || e.createdMs <= 0 ||
            !validDetail(e.action,e.note,e.paths) || e.snapshotId.isEmpty() != e.paths.isEmpty()) return false;
        e.revision = request.revision + 1;
        e.deliveryVersion = request.deliveryVersion + (e.action == "deliver");
        appendEvent(request,std::move(e),status);
    }
    return request.revision > 0;
}

bool reject(QString& error, const QString& message) {
    error = message;
    return false;
}
}

bool CollaborationModule::Initialize(AgentApp::AgentModuleApi* api) {
    return AgentGetModule(api,projects_,ProjectModule) && AgentGetModule(api,sessions_,SessionModule) &&
        AgentGetModule(api,tasks_,AgentTaskModule) && AgentGetModule(api,changes_,ChangeSetModule);
}

bool CollaborationModule::Launch(AgentApp::AgentModuleApi*) {
    const QDir dir(QDir(projects_->DataDirectory()).filePath("collaborations"));
    if (!dir.mkpath(".")) return false;
    directory_ = dir.absolutePath();
    for (const auto& file : dir.entryList({"*.json"},QDir::Files)) {
        QJsonObject object;
        QString error;
        CollaborationRequest request;
        if (!AgentApp::StateFile::Load(dir.filePath(file),object,error) || !decode(object,request) ||
            file != QString::number(request.number) + ".json") {
            qCritical().noquote() << "Invalid collaboration record" << file << error;
            return false;
        }
        for (const auto& event : request.history) {
            auto& actor = operations_[event.actorId];
            if (actor.contains(event.operationId)) {
                qCritical().noquote() << "Duplicate collaboration operation in" << file;
                return false;
            }
            actor.insert(event.operationId,request.number);
        }
        records_.insert(request.number,std::move(request));
    }
    return true;
}

bool CollaborationModule::InProject(const QString& projectId, const QString& sessionId) const {
    for (const auto& session : sessions_->Sessions(projectId))
        if (session.id == sessionId && session.projectId == projectId) return true;
    return false;
}

QList<CollaborationRequest> CollaborationModule::Requests(const QString& projectId, const QString& sessionId) const {
    QList<CollaborationRequest> rows;
    if (!InProject(projectId,sessionId)) return rows;
    for (const auto& request : records_)
        if (request.projectId == projectId && (request.requesterId == sessionId || request.responderId == sessionId))
            rows << request;
    return rows;
}

bool CollaborationModule::Save(const CollaborationRequest& request, QString& error) {
    const auto path = QDir(directory_).filePath(QString::number(request.number) + ".json");
    if (!AgentApp::StateFile::Save(path,encode(request),error)) return false;
    records_.insert(request.number,request);
    const auto& event = request.history.last();
    operations_[event.actorId].insert(event.operationId,request.number);
    return true;
}

bool CollaborationModule::Create(const QString& projectId, const QString& requesterId, const QString& responderId,
                                const QString& title, const QString& acceptance, const QString& taskId,
                                const QString& operationId, CollaborationRequest& result, QString& error) {
    error.clear();
    if (requesterId == responderId || !InProject(projectId,requesterId) || !InProject(projectId,responderId))
        return reject(error,QStringLiteral("请在同一项目中选择两个不同的会话。"));
    if (operationId.trimmed().isEmpty() || title.trimmed().isEmpty() || acceptance.trimmed().isEmpty())
        return reject(error,QStringLiteral("请求需要目标、验收条件和操作标识。"));
    const qint64 prior = operations_.value(requesterId).value(operationId);
    if (prior) {
        const auto& request = records_.constFind(prior).value();
        if (request.history.first().operationId != operationId || request.requesterId != requesterId ||
            request.projectId != projectId || request.responderId != responderId || request.title != title.trimmed() ||
            request.acceptance != acceptance.trimmed() || request.taskId != taskId)
            return reject(error,QStringLiteral("此操作标识已用于不同的协作操作。"));
        result = request;
        return true;
    }
    if (!taskId.isEmpty()) {
        const auto tasks = tasks_->Records(requesterId);
        if (std::none_of(tasks.cbegin(),tasks.cend(),[&](const AgentTaskRecord& task){ return task.id == taskId; }))
            return reject(error,QStringLiteral("关联任务不属于发起会话。"));
    }
    if (!records_.isEmpty() && records_.lastKey() == std::numeric_limits<qint64>::max())
        return reject(error,QStringLiteral("协作编号已用尽。"));
    CollaborationRequest request;
    request.number = records_.isEmpty() ? 1 : records_.lastKey() + 1;
    request.projectId = projectId;
    request.requesterId = requesterId;
    request.responderId = responderId;
    request.title = title.trimmed();
    request.acceptance = acceptance.trimmed();
    request.taskId = taskId;
    CollaborationEvent event;
    event.revision = 1;
    event.action = "create";
    event.actorId = requesterId;
    event.operationId = operationId;
    event.createdMs = QDateTime::currentMSecsSinceEpoch();
    appendEvent(request,std::move(event),"open");
    if (!Save(request,error)) return false;
    result = request;
    Notify(projectId,request.number);
    return true;
}

bool CollaborationModule::Apply(const QString& projectId, const QString& actorId, qint64 number, int expectedRevision,
                                const QString& action, const QString& note, const QStringList& paths,
                                const QString& operationId, CollaborationRequest& result, QString& error) {
    error.clear();
    auto found = records_.constFind(number);
    if (found == records_.cend() || found->projectId != projectId || !InProject(projectId,actorId) ||
        (found->requesterId != actorId && found->responderId != actorId))
        return reject(error,QStringLiteral("当前会话无权操作此协作请求。"));
    if (operationId.trimmed().isEmpty() || action == "create")
        return reject(error,QStringLiteral("协作操作或标识无效。"));
    const auto prior = operations_.value(actorId).value(operationId);
    if (prior) {
        if (prior == number && expectedRevision >= 1 && expectedRevision < found->revision) {
            const auto& old = found->history.at(expectedRevision);
            if (old.actorId == actorId && old.operationId == operationId && old.action == action &&
                old.note == note.trimmed() && old.paths == paths) {
                result = *found;
                return true;
            }
        }
        return reject(error,QStringLiteral("此操作标识已用于不同的协作操作。"));
    }
    if (expectedRevision != found->revision)
        return reject(error,QStringLiteral("请求 #%1 已更新至修订 %2，请刷新后重试。").arg(number).arg(found->revision));
    const auto status = nextStatus(*found,action,actorId);
    if (status.isEmpty()) return reject(error,QStringLiteral("当前会话或请求状态不允许这项操作。"));
    if (!validDetail(action,note,paths))
        return reject(error,QStringLiteral("交付时请填写交付说明，退回时请填写理由。仅交付可附带文件。"));
    auto request = *found;
    CollaborationEvent event;
    if (!paths.isEmpty() && !changes_->Capture(projectId,paths,event.snapshotId,error)) return false;
    event.revision = request.revision + 1;
    event.deliveryVersion = request.deliveryVersion + (action == "deliver");
    event.action = action;
    event.actorId = actorId;
    event.note = note.trimmed();
    event.paths = paths;
    event.operationId = operationId;
    event.createdMs = QDateTime::currentMSecsSinceEpoch();
    // Acting on a specific revision proves receipt of the other party's earlier events.
    for (auto& earlier : request.history)
        if (earlier.actorId != actorId) earlier.received = true;
    appendEvent(request,std::move(event),status);
    if (!Save(request,error)) return false;
    result = request;
    Notify(projectId,number);
    return true;
}

bool CollaborationModule::Acknowledge(const QString& projectId, const QString& recipientId, qint64 number,
                                     int revision, QString& error) {
    error.clear();
    const auto found = records_.constFind(number);
    if (found == records_.cend() || found->projectId != projectId || !InProject(projectId,recipientId) ||
        revision < 1 || revision > found->revision || (found->requesterId != recipientId && found->responderId != recipientId) ||
        found->history.at(revision - 1).actorId == recipientId)
        return reject(error,QStringLiteral("此通知不属于当前会话，或修订号无效。"));
    if (found->history.at(revision - 1).received) return true;
    auto request = *found;
    request.history[revision - 1].received = true;
    if (!Save(request,error)) return false;
    Notify(projectId,number);
    return true;
}

quint64 CollaborationModule::Subscribe(std::function<void(const QString&,qint64)> listener) {
    if (!listener) return 0;
    listeners_.insert(++nextToken_,std::move(listener));
    return nextToken_;
}

void CollaborationModule::Notify(const QString& projectId, qint64 number) {
    for (const auto token : listeners_.keys()) {
        const auto callback = listeners_.value(token);
        if (callback) callback(projectId,number);
    }
}

void CollaborationModule::Release(AgentApp::AgentModuleApi*) {
    listeners_.clear();
    records_.clear();
    operations_.clear();
}
