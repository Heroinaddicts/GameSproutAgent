#include "CollaborationTools.h"
#include "CodexAdapterModule.h"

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
    QJsonObject result{{"number",request.number},{"delivery_version",version},{"snapshot",event->snapshotId}};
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
    if (!path.isEmpty()) { done(false,QStringLiteral("该交付不含此文件，请先查询该版本的文件清单。")); return; }
    result["files"] = manifest;
    done(true,json(result));
}
}

QJsonArray CollaborationTools::Definitions() {
    const QJsonObject str{{"type","string"}}, positive{{"type","integer"},{"minimum",1}};
    return {
        schema("collaboration_inbox",
               "List named sessions in the current project and incoming or outgoing requests belonging to you. "
               "Pass number to read acceptance criteria, delivery notes, snapshots and event revisions. "
               "offset paginates summaries or events in groups of 8. With number and delivery_version list the immutable "
               "delivered files; add path to read archived UTF-8 text (next_offset in bytes) or binary metadata. "
               "Reading does not sign or accept work.",
               {{"number",positive},{"offset",QJsonObject{{"type","integer"},{"minimum",0}}},
                {"delivery_version",positive},{"path",str}}),
        schema("collaboration_request",
               "Coordinate with a different named project session. To create a request supply peer (exact session name or id), "
               "title and acceptance. For other actions supply number and the current revision from the inbox. "
               "Responder can accept and deliver; deliver needs a note and optional repository-relative file paths. "
               "Requester can return for changes with a note, sign a delivery, or withdraw. ack confirms receipt only.",
               {{"action",QJsonObject{{"type","string"},{"enum",QJsonArray{"create","accept","deliver","return","sign","withdraw","ack"}}}},
                {"number",positive},{"revision",positive},{"peer",str},{"title",str},{"acceptance",str},{"task_id",str},
                {"note",str},{"paths",QJsonObject{{"type","array"},{"items",str}}}}, {"action"})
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

void CodexAdapterModule::AddInboxNotice(const QString& sessionId, QJsonObject& turn) const {
    const auto owner = ProductSession(sessionId);
    if (owner.id.isEmpty()) return;
    QStringList refs;
    for (const auto& r : collaboration_->Requests(owner.projectId, owner.id)) {
        if (std::any_of(r.history.cbegin(), r.history.cend(), [&](const CollaborationEvent& e) {
                return e.actorId != owner.id && !e.received;
            })) {
            refs << QStringLiteral("#%1@%2").arg(r.number).arg(r.revision);
            if (refs.size() == pageSize) break;
        }
    }
    if (refs.isEmpty()) return;
    // Only host-issued numbers enter application context. Peer-authored text is returned as tool data.
    const QString note = QStringLiteral("Pending cross-session events at the start of this turn: %1. "
        "Use collaboration_inbox for current details when relevant to the user's task.").arg(refs.join(", "));
    turn["additionalContext"] = QJsonObject{{"gamesprout_inbox", QJsonObject{{"kind","application"},{"value",note}}}};
}

void CodexAdapterModule::Collaborate(const ProjectToolCall& call, IToolRunModule::Completion done) {
    const auto owner = ProductSession(call.sessionId);
    if (owner.id.isEmpty() || owner.threadId != call.threadId) {
        done(false, QStringLiteral("该工具只供已绑定的项目主会话调用。"));
        return;
    }
    const auto& a = call.arguments;
    const auto number = a["number"].toInteger(-1);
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
                if (delivery) readDelivery(changes_,r,a["delivery_version"].toInt(),a["path"].toString(),offset,done);
                else done(true,json(details(r,offset)));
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
            if (peerCount++ >= offset && peers.size() < pageSize) peers.append(QJsonObject{{"id",s.id},{"name",s.name}});
        }
        done(true,json({{"self",owner.id},{"name",owner.name},{"peers",peers},{"requests",rows},
                        {"more", offset + rows.size() < requests.size() || offset + peers.size() < peerCount}}));
        return;
    }

    const auto action = a["action"].toString();
    const auto op = QJsonDocument(QJsonArray{owner.id,call.threadId,call.turnId,call.callId}).toJson(QJsonDocument::Compact);
    const QString operation = "mcp:" + QString::fromLatin1(QCryptographicHash::hash(op,QCryptographicHash::Sha256).toHex());
    QString error;
    CollaborationRequest result;
    bool ok = false;
    if (action == "create") {
        if (!allowed(a,{"action","peer","title","acceptance","task_id"})) {
            done(false,QStringLiteral("创建请求时包含不适用的参数。")); return;
        }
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
        QStringList fields{"action","number","revision"};
        if (action != "ack") fields.append("note");
        if (action == "deliver") fields.append("paths");
        if (!allowed(a,fields) || number < 1 || revision < 1 || (a.contains("paths") && !a["paths"].isArray())) {
            done(false,QStringLiteral("请按当前请求的编号与 revision 执行操作。")); return;
        }
        if (action == "ack") {
            ok = collaboration_->Acknowledge(owner.projectId,owner.id,number,revision,error);
            done(ok,ok ? json({{"number",number},{"acknowledged_revision",revision}}) : error); return;
        }
        QStringList paths;
        for (const auto& path : a["paths"].toArray()) {
            if (!path.isString() || path.toString().trimmed().isEmpty()) {
                done(false,QStringLiteral("文件路径必须是非空字符串。")); return;
            }
            paths.append(path.toString());
        }
        ok = collaboration_->Apply(owner.projectId,owner.id,number,revision,action,a["note"].toString(),
                                   paths,operation,result,error);
    }
    done(ok,ok ? json(summary(result)) : error);
}
