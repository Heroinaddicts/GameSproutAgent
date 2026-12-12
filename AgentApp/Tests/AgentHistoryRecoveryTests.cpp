#include "AgentHistoryStore.h"
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QTemporaryDir>

namespace {
void check(bool ok, const char* reason) {
    if (!ok) qFatal("%s", reason);
}
QString json(const QJsonObject& value) {
    return QString::fromUtf8(QJsonDocument(value).toJson(QJsonDocument::Compact));
}
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QTemporaryDir temp;
    const QString thread = "bb6af606-30f2-4724-b998-30293fd49d80";
    const auto dir = temp.filePath("agent-history");
    check(temp.isValid() && QDir().mkpath(temp.filePath("codex/sessions")), "temporary storage");
    QFile journal(temp.filePath("codex/sessions/rollout-test-" + thread + ".jsonl"));
    check(journal.open(QIODevice::WriteOnly), "open journal");
    qint64 ms = 1000;
    auto row = [&](const QString& type, const QJsonObject& payload) {
        const auto time = QDateTime::fromMSecsSinceEpoch(++ms, Qt::UTC).toString(Qt::ISODateWithMs);
        const auto bytes = json({{"timestamp",time},{"type",type},{"payload",payload}}).toUtf8() + '\n';
        check(journal.write(bytes) == bytes.size(), "write journal");
    };
    row("session_meta", {{"id",thread}});
    AgentHistoryStore history;
    check(history.OpenHistory(dir), "open store");
    auto ref = [&](const QString& turn) { return AgentTraceRef{"worker",thread,turn,{}}; };
    QString active;
    auto start = [&](const QString& turn) {
        active=turn;
        row("event_msg", {{"type","task_started"},{"turn_id",turn}});
        history.Observe(ref(turn),"state","running","running",0,{},{},ms);
        history.Observe(ref(turn),"state","unknown","offline",0,{},{},9999);
    };
    auto finish = [&](const QString& turn) {
        row("event_msg", {{"type","task_complete"},{"turn_id",turn}});
    };
    start("success");
    row("event_msg", {{"type","error"},{"codex_error_info","ThreadRollbackFailed"}});
    finish("success");
    start("failure");
    row("event_msg", {{"type","task_complete"},{"turn_id","failure"},
                      {"error",QJsonObject{{"message","unexpected status 402 Payment Required, url: https://private.invalid"}}}});
    start("error");
    row("event_msg", {{"type","error"},{"message","denied"}});
    finish("error");
    start("abort");
    row("event_msg", {{"type","turn_aborted"},{"turn_id","abort"}});
    start("snapshot");
    finish("snapshot");
    start("live");
    history.Observe(ref("live"),"state","failed","live error",0,{},{},ms+1);
    finish("live");
    start("open");
    start("order");
    auto child=ref("order");
    child.taskId="child";
    history.Observe(child,"tool-result","retry","child",11,"deliver","error",ms);
    const QJsonObject assignment{{"number",7},{"revision",2},{"kind","execute"},{"responder","worker"},{"requester","main"}};
    row("response_item", {{"type","function_call_output"},{"name","gamesprout_collaboration_event"},
                          {"output",json(assignment)},{"internal_chat_message_metadata_passthrough",QJsonObject{{"turn_id","order"}}}});
    auto deliver = [&](const QString& id, QJsonObject args, int number, int revision, const QString& responder, bool error) {
        args["action"]="deliver";
        row("response_item", {{"type","function_call"},{"name","collaboration_request"},{"call_id",id},{"arguments",json(args)}});
        row("event_msg", {{"type","item_completed"},{"turn_id",active},
                          {"item",QJsonObject{{"type","McpToolCall"},{"id",id},{"status",error ? "failed" : "completed"}}}});
        const QJsonObject receipt{{"number",number},{"status","delivered"},{"delivery_version",1},
                                  {"revision",revision},{"responder",responder},{"requester","main"}};
        row("response_item", {{"type","function_call_output"},{"call_id",id},{"output",json(receipt)}});
    };
    deliver("reject",{},7,3,"worker",true);
    deliver("other",{},8,3,"worker",false);
    deliver("foreign",{},7,3,"another",false);
    deliver("stale",{},7,4,"worker",false);
    deliver("wrong-args",{{"number",8}},8,3,"worker",false);
    deliver("wrong-revision",{{"revision",3}},7,4,"worker",false);
    deliver("explicit",{{"number",7},{"revision",2}},7,3,"worker",false);
    deliver("retry",{},7,3,"worker",false);
    history.Observe(ref("order"),"tool-result","retry","partial",0,"deliver","ok",ms);
    finish("order");
    start("unbound");
    row("response_item", {{"type","function_call_output"},{"name","gamesprout_collaboration_event"},
                          {"output",json(assignment)},{"internal_chat_message_metadata_passthrough",QJsonObject{{"turn_id","order"}}}});
    deliver("no-assignment",{},7,3,"worker",false);
    finish("unbound");
    for (const QString turn : {"wrong-owner","review"}) {
        start(turn);
        auto other=assignment;
        other["responder"]="another";
        if (turn=="review") {
            other["kind"]="review";
            other["requester"]="worker";
        }
        row("response_item", {{"type","function_call_output"},{"name","gamesprout_collaboration_event"},
                              {"output",json(other)},{"internal_chat_message_metadata_passthrough",QJsonObject{{"turn_id",turn}}}});
        deliver("not-owned",{{"number",7},{"revision",2}},7,3,"worker",false);
        finish(turn);
    }
    journal.close();

    AgentHistoryStore restored;
    check(restored.OpenHistory(dir), "offline restart");
    auto verify = [&](AgentHistoryStore& store, const QString& turn, const QString& status) {
        const auto nodes = store.Agents(ref(turn),-1);
        check(nodes.size()==1 && nodes.first().status==status, "incorrect recovered status");
        int terminal = 0;
        for (const auto& e : store.Timeline(ref(turn),-1))
            if (e.kind=="state" && (e.itemId=="completed" || e.itemId=="failed" || e.itemId=="interrupted")) ++terminal;
        check(terminal==(status=="unknown" ? 0 : 1), "contradictory terminal states");
    };
    verify(restored,"success","completed");
    verify(restored,"failure","failed");
    verify(restored,"error","failed");
    verify(restored,"abort","interrupted");
    verify(restored,"open","unknown");
    verify(restored,"live","failed");
    check(restored.Timeline(ref("live"),-1).last().text=="live error", "overwrote live failure");
    const auto failure=restored.Timeline(ref("failure"),-1).last().text;
    check(failure.contains("402") && !failure.contains("private.invalid"), "raw service diagnostics");
    const auto childEvents=restored.Timeline(child,-1);
    check(childEvents.size()==1 && childEvents.first().ticket==11 && childEvents.first().outcome=="error",
          "child receipt matched a parent call");
    const auto order = restored.Timeline(ref("order"),-1);
    check(order.first().ticket==7, "missing assignment");
    QStringList delivered;
    int rejected = 0;
    for (const auto& e : order) {
        if (e.outcome=="delivered") delivered << e.itemId;
        if (e.itemId=="reject" && e.ticket==7 && e.outcome=="error") ++rejected;
        if (e.itemId.startsWith("wrong-"))
            check(!e.ticket && !e.toolTarget.contains("number"), "unvalidated tool target");
    }
    check(rejected==1 && delivered==QStringList{"explicit","retry"}, "invalid delivery attribution");
    for (const auto& e : restored.Timeline(ref("unbound"),-1))
        check(!e.ticket && e.outcome!="delivered", "assignment crossed turns");
    for (const QString turn : {"wrong-owner","review"})
        for (const auto& e : restored.Timeline(ref(turn),-1))
            if (e.itemId=="not-owned") check(!e.ticket && e.outcome!="delivered", "wrong owner or action");

    for (const QString status : {"completed","failed","interrupted"}) {
        const auto turn="direct-"+status;
        restored.Observe(ref(turn),"state","unknown","offline");
        restored.Observe(ref(turn),"state",status,status);
        restored.Observe(ref(turn),"state",status,status);
        verify(restored,turn,status);
    }
    for (int i=0;i<2;++i) {
        restored.RestoreRollout("worker",thread,journal.fileName());
        restored.Observe(ref("snapshot"),"state","failed","transport error",0,{},{},1010);
        restored.Observe(ref("snapshot"),"state","unknown","late disconnect");
        verify(restored,"snapshot","failed");
        check(restored.Timeline(ref("order"),-1)==order, "non-idempotent journal replay");
    }
    AgentHistoryStore reopened;
    check(reopened.OpenHistory(dir), "reopen corrected history");
    verify(reopened,"snapshot","failed");
    verify(reopened,"success","completed");
    verify(reopened,"failure","failed");
    verify(reopened,"abort","interrupted");
    for (const QString status : {"completed","failed","interrupted"})
        verify(reopened,"direct-"+status,status);
    check(reopened.Timeline(ref("snapshot"),-1).last().text=="transport error", "lost failure detail");
    check(reopened.Timeline(ref("order"),-1)==order, "restart changed delivery history");
}
