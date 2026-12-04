#include "CollaborationTools.h"
#include "CodexAdapterModule.h"
#include "../Shared/ProjectFileAccess.h"

#include <QCryptographicHash>
#include <QJsonDocument>
#include <algorithm>

namespace {
constexpr int pageSize = 8;
QJsonObject schema(const QString& name, const QString& description, const QJsonObject& fields, QJsonArray required = {}) {
    return {{"name",name},{"description",description},
            {"inputSchema",QJsonObject{{"type","object"},{"properties",fields},
                                       {"required",required},{"additionalProperties",false}}}};
}

QString json(const QJsonObject& object) {
    return QString::fromUtf8(QJsonDocument(object).toJson(QJsonDocument::Compact));
}

bool allowed(const QJsonObject& args, const QStringList& names) {
    for (auto it = args.cbegin(); it != args.cend(); ++it) if (!names.contains(it.key())) return false;
    return true;
}

QString requestFieldsError(const QJsonObject& args, const QString& action) {
    QStringList names{"action","number","revision"};
    if (action == "create") names = {"action","peer","title","acceptance","task_id"};
    else if (action == "deliver") names.append({"note","paths","path_base","root"});
    else if (action == "accept" || action == "return" || action == "sign" || action == "withdraw") names.append("note");
    else if (action != "ack")
        return QStringLiteral("未知 action。可用操作为 create、accept、deliver、return、sign、withdraw、ack。");
    QStringList extra;
    for (auto it = args.cbegin(); it != args.cend(); ++it)
        if (!names.contains(it.key())) extra.append(it.key());
    if (extra.isEmpty()) return {};
    return QStringLiteral("%1 不接受字段 %2。请移除这些字段再重试。%1 可用字段为 %3。")
        .arg(action, extra.join(", "), names.join(", "));
}

bool attachmentPaths(const QJsonObject& args, const QStringList& directories, QStringList& paths, QString& error) {
    const auto base = args.value("path_base");
    const bool useSession = base.isUndefined() || base == "session";
    if (!useSession && base != "project") {
        error = QStringLiteral("path_base 可选 session（默认，当前会话工作目录）或 project（项目根目录）。");
        return false;
    }
    QString directory = directories.value(0);
    if (args.contains("root")) {
        directory = args.value("root").toString();
        if (!useSession || !directories.contains(directory)) {
            error = QStringLiteral("root 仅用于 path_base=session，且必须是本会话已绑定的完整目录名。可选目录：%1")
                .arg(directories.join(", "));
            return false;
        }
    }
    if (args.contains("paths") && !args["paths"].isArray()) {
        error = QStringLiteral("paths 需要相对文件路径组成的数组。");
        return false;
    }
    for (const auto& value : args["paths"].toArray()) {
        QString path = value.toString();
        if (!ProjectFileAccess::validRelative(path)) {
            error = QStringLiteral("附件必须是有效的相对文件路径，不能含上级目录或绝对路径：%1").arg(path);
            return false;
        }
        // Validate before normalizing. Do not collapse parent hops or choose a base by probing files.
        path.replace('\\','/');
        path = QDir::cleanPath(path);
        if (useSession && directory != ".") path.prepend(directory + '/');
        paths.append(path);
    }
    return true;
}

QJsonObject sessionAssignment(const AgentSession& session) {
    return {{"id", session.id}, {"name", session.name},
            {"role", session.parentSessionId.isEmpty() ? "project_main" : "component"},
            {"parent_session_id", session.parentSessionId}, {"responsibility", session.responsibility},
            {"relative_directory", session.relativeDirectory},
            {"relative_directories", QJsonArray::fromStringList(session.relativeDirectories)}};
}

QJsonObject summary(const CollaborationRequest& r) {
    return {{"number",r.number},{"revision",r.revision},{"delivery_version",r.deliveryVersion},
            {"status",r.status},{"title",r.title},{"requester",r.requesterId},{"responder",r.responderId}};
}

QJsonObject details(const CollaborationRequest& r, int offset) {
    auto row = summary(r);
    row["acceptance"] = r.acceptance;
    if (!r.taskId.isEmpty()) row["task_id"] = r.taskId;
    QJsonArray history;
    for (qsizetype i=r.history.size()-1-offset; i>=0 && history.size()<pageSize; --i) {
        const auto& e = r.history[i];
        QJsonObject event{{"revision",e.revision},{"delivery_version",e.deliveryVersion},{"action",e.action},
                          {"actor",e.actorId},{"note",e.note},{"received",e.received}};
        if (!e.snapshotId.isEmpty()) event["snapshot"] = e.snapshotId;
        if (!e.paths.isEmpty()) event["paths"] = QJsonArray::fromStringList(e.paths);
        history.append(event);
    }
    row["events_newest_first"] = history;
    row["more_events"] = offset + history.size() < r.history.size();
    return row;
}

void readDelivery(IChangeSetModule* changes, const CollaborationRequest& request, int version,
                  const QString& path, int offset, const IToolRunModule::Completion& done) {
    const auto event = std::find_if(request.history.cbegin(),request.history.cend(),[&](const CollaborationEvent& e) {
        return e.action == "deliver" && e.deliveryVersion == version;
    });
    if (event == request.history.cend()) { done(false,QStringLiteral("找不到该版本的交付。")); return; }
    QString error;
    QList<ChangeSetFile> files;
    if (!event->snapshotId.isEmpty()) files = changes->Files(request.projectId,event->snapshotId,error);
    if (!error.isEmpty()) { done(false,error); return; }
    QJsonObject result{{"number",request.number},{"delivery_version",version},{"snapshot",event->snapshotId},
                       {"note",event->note}};
    QJsonArray manifest;
    for (const auto& file : files) {
        QJsonObject entry{{"path",file.path},{"bytes",file.content.size()},{"sha256",file.sha256}};
        if (path.isEmpty()) { manifest.append(entry); continue; }
        if (file.path != path) continue;
        const auto& bytes = file.content;
        const bool text = bytes.isValidUtf8() && std::none_of(bytes.cbegin(),bytes.cend(),[](unsigned char ch) {
            return ch < 0x20 && ch != '\t' && ch != '\n' && ch != '\r';
        });
        entry["format"] = text ? "utf8" : "binary";
        if (text) {
            auto continuation = [&](qsizetype pos) { return pos < bytes.size() && (bytes.at(pos) & 0xc0) == 0x80; };
            if (offset > bytes.size() || continuation(offset)) {
                done(false,QStringLiteral("文本偏移无效，请使用上一页的 next_offset。")); return;
            }
            qsizetype end = std::min<qsizetype>(bytes.size(),qsizetype(offset)+2048);
            while (continuation(end)) --end;
            entry["text"] = QString::fromUtf8(bytes.constData()+offset,end-offset);
            if (end < bytes.size()) entry["next_offset"] = end;
        }
        result["file"] = entry;
        done(true,json(result)); return;
    }
    if (!path.isEmpty()) {
        QStringList available;
        for (const auto& file : files) available.append(file.path);
        done(false,QStringLiteral("交付 R%1 不含 %2。请使用该版本清单里的完整项目相对路径。可选文件：%3")
            .arg(version).arg(path, available.join(", ")));
        return;
    }
    result["files"] = manifest;
    if (!manifest.isEmpty()) {
        const auto firstPath = manifest.first().toObject().value("path");
        result["read_file_with"] = QJsonObject{{"tool","collaboration_inbox"},
            {"arguments",QJsonObject{{"number",request.number},{"delivery_version",version},{"path",firstPath}}}};
    }
    done(true,json(result));
}
}

QJsonArray CollaborationTools::Definitions() {
    const QJsonObject str{{"type","string"}}, positive{{"type","integer"},{"minimum",1}};
    return {
        schema("collaboration_inbox",
               "List project sessions with their role, responsibility and ordered project-relative working directories. "
               "The session and peers entries are the source of truth for configured responsibility and relative_directories. "
               "Use them to answer questions about project assignments. Also lists your incoming and outgoing requests. "
               "Pass number to read acceptance criteria, delivery notes, snapshots and event revisions. "
               "offset paginates summaries or events in groups of 8. With number and delivery_version list the immutable "
               "delivered files; copy its exact project-relative path to read archived UTF-8 text (next_offset in bytes) or binary metadata. "
               "Reading does not sign or accept work.",
               {{"number",positive},{"offset",QJsonObject{{"type","integer"},{"minimum",0}}},
                {"delivery_version",positive},{"path",str}}),
        schema("collaboration_request",
               "Coordinate with a named project session. To create, send only action=create, peer (name or id), "
               "title, acceptance, and optionally task_id. A project main dispatch to its own component runs automatically. "
               "Check existing requests before creating another; after creating, leave accept and deliver to the recipient. "
               "For manual accept send action, number and current revision only. "
               "For subsequent actions use the latest number and revision from the inbox or preceding response. "
               "Responder delivers with a note; paths default to the first session directory. For another assigned directory, "
               "supply its exact relative_directories label in root and paths relative to that directory. "
               "Set path_base=project only when providing paths from the project root, e.g. Runtime/api.h. "
               "Requester verifies the exact delivered version, then signs or returns with a specific reason. "
               "ack is for an incoming event only; do not ack your own operation.",
               {{"action",QJsonObject{{"type","string"},{"enum",QJsonArray{"create","accept","deliver","return","sign","withdraw","ack"}}}},
                {"number",positive},{"revision",positive},{"peer",str},{"title",str},{"acceptance",str},{"task_id",str},
                {"note",str},{"root",str},{"paths",QJsonObject{{"type","array"},{"items",str}}},
                {"path_base",QJsonObject{{"type","string"},{"enum",QJsonArray{"session","project"}}}}}, {"action"})
    };
}

AgentSession CodexAdapterModule::ProductSession(const QString& sessionId) const {
    for (const auto& project : projects_->Projects()) {
        for (const auto& session : productSessions_->Sessions(project.id)) {
            if (session.id == sessionId) return session;
        }
    }
    return {};
}

QJsonObject CodexAdapterModule::SessionContext(const QString& ownerId, bool includeInbox) const {
    const auto owner = ProductSession(ownerId);
    if (owner.id.isEmpty()) return {};
    auto assignment = sessionAssignment(owner);
    const auto active = sessions_.constFind(ownerId);
    if (active != sessions_.cend()) assignment["workspace_roots"] = QJsonArray::fromStringList(active->roots);
    if (includeInbox && owner.parentSessionId.isEmpty()) {
        QJsonArray components;
        for (const auto& member : productSessions_->Sessions(owner.projectId)) {
            if (member.parentSessionId != owner.id) continue;
            if (components.size() == pageSize) break;
            components.append(QJsonObject{{"name", member.name}, {"responsibility", member.responsibility},
                                          {"directories", QJsonArray::fromStringList(member.relativeDirectories)}});
        }
        if (!components.isEmpty()) assignment["component_assignments"] = components;
    }
    QJsonObject context{{"gamesprout_session", QJsonObject{{"kind", "application"}, {"value", json(assignment)}}}};
    if (!includeInbox) return context;
    QStringList refs;
    for (const auto& r : collaboration_->Requests(owner.projectId, owner.id)) {
        if (std::any_of(r.history.cbegin(), r.history.cend(), [&](const CollaborationEvent& e) {
                return e.actorId != owner.id && !e.received;
            })) {
            refs << QStringLiteral("#%1@%2").arg(r.number).arg(r.revision);
            if (refs.size() == pageSize) break;
        }
    }
    if (refs.isEmpty()) return context;
    // The assignment is user-configured. For peer-authored requests inject only host-issued numbers.
    const QString note = QStringLiteral("Pending cross-session events at the start of this turn: %1. "
        "Use collaboration_inbox for current details when relevant to the user's task.").arg(refs.join(", "));
    context["gamesprout_inbox"] = QJsonObject{{"kind","application"},{"value",note}};
    return context;
}

void CodexAdapterModule::BindDispatch(const QString& id, const QString& turnId) {
    auto live = sessions_.find(id);
    if (turnId.isEmpty() || live == sessions_.end() || children_.contains(id)) return;
    if (live->dispatch.number && live->dispatch.turnId == turnId) return;
    live->dispatch = {};
    const auto work = productSessions_->CollaborationTurn(id, turnId);
    if (work.number) live->dispatch.Bind(work, collaboration_->Requests(ProductSession(id).projectId, id));
}

void CodexAdapterModule::Collaborate(const ProjectToolCall& call, IToolRunModule::Completion done) {
    const auto owner = ProductSession(call.sessionId);
    if (owner.id.isEmpty() || owner.threadId != call.threadId) {
        done(false, QStringLiteral("该工具只供项目内各会话的主 Agent 调用。"));
        return;
    }
    const auto& a = call.arguments;
    const auto number = a["number"].toInteger(-1);
    auto live = sessions_.find(owner.id);
    if (live == sessions_.end()) { done(false,QStringLiteral("执行会话已结束。")); return; }
    BindDispatch(owner.id, call.turnId);
    if (call.name == "collaboration_inbox") {
        const int offset = a.contains("offset") ? a["offset"].toInt(-1) : 0;
        const bool delivery = a.contains("delivery_version");
        if (!allowed(a, {"number","offset","delivery_version","path"}) || offset < 0 || (a.contains("number") && number <= 0)
            || (delivery && (number <= 0 || a["delivery_version"].toInt() <= 0))
            || (a.contains("path") && (!delivery || a["path"].toString().isEmpty()))) {
            done(false, QStringLiteral("收件查询需要有效的编号或非负偏移量。")); return;
        }
        auto requests = collaboration_->Requests(owner.projectId,owner.id);
        if (number > 0) {
            for (const auto& r : requests) if (r.number == number) {
                if (delivery) {
                    const int version = a["delivery_version"].toInt();
                    readDelivery(changes_,r,version,a["path"].toString(),offset,[&](bool ok, const QString& output) {
                        if (ok) live->dispatch.ObserveDelivery(number, version);
                        done(ok, output);
                    });
                } else done(true,json(details(r,offset)));
                return;
            }
            done(false,QStringLiteral("本会话没有该协作请求。")); return;
        }
        std::sort(requests.begin(),requests.end(),[](const auto& l, const auto& r) { return l.number > r.number; });
        QJsonArray rows, peers;
        for (qsizetype i=offset; i<requests.size() && rows.size()<pageSize; ++i)
            rows.append(summary(requests[i]));
        const auto members = productSessions_->Sessions(owner.projectId);
        int peerCount = 0;
        for (const auto& s : members) {
            if (s.id == owner.id) continue;
            if (peerCount++ >= offset && peers.size() < pageSize) peers.append(sessionAssignment(s));
        }
        done(true,json({{"self",owner.id},{"name",owner.name},{"session",sessionAssignment(owner)},{"peers",peers},{"requests",rows},
                        {"more", offset + rows.size() < requests.size() || offset + peers.size() < peerCount}}));
        return;
    }

    const auto action = a["action"].toString();
    const auto fieldsError = requestFieldsError(a, action);
    if (!fieldsError.isEmpty()) { done(false,fieldsError); return; }
    const auto scopeError = live->dispatch.Check(action, number, a["revision"].toInt(-1));
    if (!scopeError.isEmpty()) { done(false, scopeError); return; }
    const auto op = QJsonDocument(QJsonArray{owner.id,call.threadId,call.turnId,call.callId}).toJson(QJsonDocument::Compact);
    const QString operation = "mcp:" + QString::fromLatin1(QCryptographicHash::hash(op,QCryptographicHash::Sha256).toHex());
    QString error;
    CollaborationRequest result;
    bool ok = false;
    if (action == "create") {
        QString peerId;
        const auto peer = a["peer"].toString().trimmed();
        for (const auto& s : productSessions_->Sessions(owner.projectId)) {
            if (s.id == peer) { peerId = s.id; break; }
            if (s.name.compare(peer,Qt::CaseInsensitive) == 0) peerId = s.id;
        }
        if (peerId.isEmpty()) { done(false,QStringLiteral("本项目找不到目标会话，请查询 collaboration_inbox。")); return; }
        ok = collaboration_->Create(owner.projectId,owner.id,peerId,a["title"].toString(),a["acceptance"].toString(),
                                    a["task_id"].toString(),operation,result,error);
    } else {
        const int revision = a["revision"].toInt(-1);
        if (number < 1 || revision < 1) {
            done(false,QStringLiteral("%1 需要正整数 number 和 revision。请从收件箱或上次操作的回执读取。").arg(action)); return;
        }
        if (action == "ack") {
            ok = collaboration_->Acknowledge(owner.projectId,owner.id,number,revision,error);
            done(ok,ok ? json({{"number",number},{"acknowledged_revision",revision}}) : error); return;
        }
        QStringList paths;
        if (action == "deliver" && !attachmentPaths(a,owner.relativeDirectories,paths,error)) { done(false,error); return; }
        ok = collaboration_->Apply(owner.projectId,owner.id,number,revision,action,a["note"].toString(),
                                   paths,operation,result,error);
    }
    done(ok,ok ? json(summary(result)) : error);
}
