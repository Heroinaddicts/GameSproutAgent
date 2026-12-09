#include "RolloutHistory.h"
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
struct Call {QString name, action; qint64 ticket=0; QString outcome; QJsonObject target;};
}

QHash<QString,QList<AgentTraceEvent>> ReadRolloutHistory(const QString& session,const QString& thread,const QString& path) {
    QFile file(path);
    if (thread.isEmpty() || !file.open(QIODevice::ReadOnly)) return {};
    const auto meta=QJsonDocument::fromJson(file.readLine()).object();
    if (meta["type"]!="session_meta" || meta["payload"].toObject()["id"]!=thread) return {};
    QHash<QString,QList<AgentTraceEvent>> result;
    QString turn;
    QList<AgentTraceEvent> events;
    QHash<QString,Call> calls;
    while (!file.atEnd()) {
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
            append("state","running","running");
        }
        if (turn.isEmpty()) continue;
        if (row["type"]=="event_msg" && (type=="task_complete" || type=="turn_aborted")) {
            if (!payload["turn_id"].toString().isEmpty() && payload["turn_id"]!=turn) continue;
            const QString status=type=="task_complete" ? "completed" : "interrupted";
            append("state",status,status);
            result.insert(turn,events);
            turn.clear();
        }
        if (row["type"]=="event_msg" && type=="item_completed" && payload["turn_id"]==turn) {
            const auto item=payload["item"].toObject();
            auto call=calls.find(item["id"].toString());
            if (call!=calls.end() && item["type"]=="McpToolCall")
                call->outcome=(item["status"]=="failed" || item["result"].toObject()["isError"].toBool()) ? "error" : "ok";
        }
        if (row["type"]!="response_item") continue;
        const auto id=payload["id"].toString(), callId=payload["call_id"].toString();
        if (type=="function_call_output" && callId.isEmpty() && payload["name"]=="gamesprout_collaboration_event") {
            const auto origin=payload["internal_chat_message_metadata_passthrough"].toObject()["turn_id"].toString();
            const auto order=QJsonDocument::fromJson(payload["output"].toString().toUtf8()).object();
            const bool ours=(order["kind"]=="execute" && order["responder"]==session) ||
                            (order["kind"]=="review" && order["requester"]==session);
            if (ours && (origin.isEmpty() || origin==turn) && !events.isEmpty() && !events.first().ticket &&
                order["number"].toInteger()>0) events.first().ticket=order["number"].toInteger();
        } else if (type=="message" && payload["role"]=="assistant") {
            const auto text=contents(payload["content"],"output_text");
            if (!text.isEmpty()) append(payload["phase"]=="commentary" ? "progress" : "answer",id,text);
        } else if (type=="reasoning") {
            const auto summary=contents(payload["summary"],"summary_text");
            if (!summary.isEmpty()) append("summary",id,summary);
        } else if (type=="function_call" || type=="custom_tool_call") {
            auto args=QJsonDocument::fromJson(payload["arguments"].toString().toUtf8()).object();
            Call call{payload["name"].toString(),{},0};
            call.target=AgentToolTarget(args);
            if (call.name=="collaboration_inbox" || call.name=="collaboration_request") {
                if (call.name=="collaboration_request") call.action=args["action"].toString();
                if (call.action!="create") call.ticket=args["number"].toInteger();
            }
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
            if (outcome!="error" && call.name=="collaboration_request" && call.action=="deliver") {
                if (receipt["number"].toInteger()==call.ticket && receipt["delivery_version"].toInt()>0 &&
                    receipt["status"]=="delivered") outcome="delivered";

            }
            append("tool-result",callId,body,call,outcome);
        }
    }
    return result;
}
