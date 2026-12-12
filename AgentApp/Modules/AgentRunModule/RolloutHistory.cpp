#include "RolloutHistory.h"
#include "ModelServiceError.h"
#include <QFile>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

namespace {
QString contents(const QJsonValue& value,const QString& type) {
    if (value.isString()) return value.toString();
    QStringList lines;
    for (auto item : value.toArray()) {
        auto part=item.toObject();
        if (part["type"] == type) lines.append(part["text"].toString());
    }
    return lines.join('\n');
}
struct Call {
    QString name, action;
    qint64 ticket=0;
    QString outcome;
    QJsonObject target;
    int revision=0;
};

struct Assignment {
    QJsonObject order;
    bool present=false;
};

// Only the dispatch event for this turn can supply omitted arguments. In
// particular, neither an inbox lookup nor a previous receipt is a binding.
void resolveTarget(Call& call,const QJsonObject& args,const Assignment& binding) {
    if (call.name=="collaboration_inbox") {
        call.ticket=args["number"].toInteger();
        return;
    }
    if (call.name!="collaboration_request") return;
    call.action=args["action"].toString();
    call.target.remove("number");
    if (call.action=="create") return;
    const auto number=args["number"];
    const auto revision=args["revision"];
    if (binding.present) {
        const auto& assignment=binding.order;
        const bool owns=(assignment["kind"]=="execute" && call.action=="deliver") ||
                        (assignment["kind"]=="review" && (call.action=="sign" || call.action=="return"));
        if (!owns || (!number.isUndefined() && number!=assignment["number"]) ||
            (!revision.isUndefined() && revision!=assignment["revision"])) return;
        call.ticket=assignment["number"].toInteger();
        call.revision=assignment["revision"].toInt();
    } else if (number.toInteger()>0 && revision.toInt()>0) {
        call.ticket=number.toInteger();
        call.revision=revision.toInt();
    }
    if (call.ticket>0) call.target["number"]=call.ticket;
}

bool delivered(const Call& call,const QJsonObject& receipt,const QString& session,const QJsonObject& assignment) {
    return call.ticket>0 && call.revision>0 && receipt["number"].toInteger()==call.ticket &&
           receipt["revision"].toInteger()==qint64(call.revision)+1 && receipt["status"]=="delivered" &&
           receipt["delivery_version"].toInt()>0 && receipt["responder"]==session &&
           (!assignment.contains("requester") || receipt["requester"]==assignment["requester"]);
}
}

QHash<QString,QList<AgentTraceEvent>> ReadRolloutHistory(const QString& session,const QString& thread,const QString& path,
                                                         const std::atomic_bool* cancelled) {
    QFile file(path);
    if (thread.isEmpty() || !file.open(QIODevice::ReadOnly)) return {};
    const auto meta=QJsonDocument::fromJson(file.readLine()).object();
    if (meta["type"]!="session_meta" || meta["payload"].toObject()["id"]!=thread) return {};
    QHash<QString,QList<AgentTraceEvent>> result;
    QString turn;
    QList<AgentTraceEvent> events;
    QHash<QString,Call> calls;
    Assignment binding;
    QString failure;
    while (!file.atEnd()) {
        if (cancelled && cancelled->load()) return {};
        const auto row=QJsonDocument::fromJson(file.readLine()).object();
        const auto payload=row["payload"].toObject();
        const auto type=payload["type"].toString();
        const auto ms=QDateTime::fromString(row["timestamp"].toString(),Qt::ISODateWithMs).toMSecsSinceEpoch();
        if (ms<=0) continue;
        auto append=[&](QString kind,QString id,QString text,const Call& call={},QString outcome={}) {
            if (id.isEmpty()) id="rollout-"+QString::number(events.size()+1);
            auto metadata = kind=="tool-start" ? call.target : QJsonObject{};
            const auto bounded = BoundedTraceText(kind,text,metadata,call.name);
            events.append({events.size()+1,ms,{},kind,id,bounded,call.ticket,call.action,outcome,metadata});
        };
        if (row["type"]=="event_msg" && type=="task_started") {
            turn=payload["turn_id"].toString(); events.clear(); calls.clear();
            binding={};
            failure.clear();
            append("state","running","running");
        }
        if (turn.isEmpty()) continue;
        if (row["type"]=="event_msg" && !payload["turn_id"].toString().isEmpty() && payload["turn_id"]!=turn)
            continue;
        if (row["type"]=="event_msg" && type=="error") {
            // Same non-terminal exceptions as protocol::ErrorEvent::affects_turn_status.
            const auto info=payload["codex_error_info"];
            if (info!="ThreadRollbackFailed" && !info.toObject().contains("ActiveTurnNotSteerable")) {
                failure=payload["message"].toString();
                if (failure.isEmpty()) failure="failed";
            }
        }
        if (row["type"]=="event_msg" && (type=="task_complete" || type=="turn_aborted")) {
            const bool aborted=type=="turn_aborted";
            const auto error=payload["error"].toObject();
            const QString status=aborted ? "interrupted" :
                                 (payload["error"].isObject() || !failure.isEmpty()) ? "failed" : "completed";
            auto detail=error["message"].toString();
            if (detail.isEmpty() && !aborted) detail=failure;
            append("state",status,detail.isEmpty() ? status : modelServiceErrorText(detail));
            result.insert(turn,events);
            turn.clear();
            continue;
        }
        if (row["type"]=="event_msg" && type=="item_completed" && payload["turn_id"]==turn) {
            const auto item=payload["item"].toObject();
            auto call=calls.find(item["id"].toString());
            if (call!=calls.end() && item["type"]=="McpToolCall")
                call->outcome=(item["status"]=="failed" || item["result"].toObject()["isError"].toBool()) ? "error" : "ok";
        }
        if (row["type"]!="response_item") continue;
        const auto id=payload["id"].toString(), callId=payload["call_id"].toString();
        const auto origin=payload["internal_chat_message_metadata_passthrough"].toObject()["turn_id"].toString();
        if (!origin.isEmpty() && origin!=turn) continue;
        if (type=="function_call_output" && callId.isEmpty() && payload["name"]=="gamesprout_collaboration_event") {
            const auto order=QJsonDocument::fromJson(payload["output"].toString().toUtf8()).object();
            const bool ours=(order["kind"]=="execute" && order["responder"]==session) ||
                            (order["kind"]=="review" && order["requester"]==session);
            if (binding.present) continue;
            // A malformed or foreign dispatch must not turn into an unbound manual call.
            binding.present=true;
            if (ours && order["number"].toInteger()>0 && order["revision"].toInt()>0) {
                binding.order=order;
                events.first().ticket=order["number"].toInteger();
            }
        } else if (type=="message" && payload["role"]=="assistant") {
            const auto text=contents(payload["content"],"output_text");
            if (!text.isEmpty()) append(payload["phase"]=="commentary" ? "progress" : "answer",id,text);
        } else if (type=="reasoning") {
            const auto summary=contents(payload["summary"],"summary_text");
            if (!summary.isEmpty()) append("summary",id,summary);
        } else if (type=="function_call" || type=="custom_tool_call") {
            if (callId.isEmpty()) continue;
            const auto args=QJsonDocument::fromJson(payload["arguments"].toString().toUtf8()).object();
            Call call;
            call.name=payload["name"].toString();
            const QString prefix="mcp__gamesprout_project__";
            if (call.name.startsWith(prefix)) call.name.remove(0,prefix.size());
            call.target=AgentToolTarget(args);
            resolveTarget(call,args,binding);
            calls.insert(callId,call);
            append("tool-start",callId,call.name,call);
        } else if ((type=="function_call_output" || type=="custom_tool_call_output") && calls.contains(callId)) {
            auto call=calls.take(callId);
            const auto output=contents(payload["output"],"input_text");
            const auto marker=output.indexOf("Output:\n");
            const auto body=marker<0 ? output : output.mid(marker+8);
            const auto receipt=QJsonDocument::fromJson(body.trimmed().toUtf8()).object();
            QString outcome=call.outcome;
            if (outcome!="error" && call.name=="collaboration_request" && call.action=="create" &&
                receipt["number"].toInteger()>0 && !receipt["status"].toString().isEmpty() && !receipt["existing_ticket"].toBool()) {
                call.ticket=receipt["number"].toInteger();
                outcome="ok";
            }
            if (outcome!="error" && call.action=="deliver" && delivered(call,receipt,session,binding.order))
                outcome="delivered";
            append("tool-result",callId,outcome=="error" ? modelServiceErrorText(body) : body,call,outcome);
        }
    }
    return result;
}
