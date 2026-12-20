#include "AgentHistoryStore.h"
#include <QCoreApplication>
#include "ModelServiceError.h"

namespace {
void check(bool ok, const char* reason) {
    if (!ok) qFatal("%s", reason);
}

const AgentTraceRef liveRef{"worker","worker-thread","stream",{}};

// Replaying the actual native feed must not create a second source of truth.
void checkStream() {
    AgentHistoryStore store;
    const auto stream=[&] {
        store.Observe(liveRef,"state","running","running",3,{},{},1000);
        for (int i=0; i<1000; ++i)
            store.Observe(liveRef,"tool-result",QString::number(i),QString(500,'x'),0,{},{},1001+i);
    };
    stream();
    stream();
    const auto events=store.Timeline(liveRef,-1);
    check(events.size()==1001 && events.first().itemId=="running","lost or duplicated stream");
    for (qsizetype i=1; i<events.size(); ++i)
        check(events[i].sequence==i+1 && events[i].itemId==QString::number(i-1),"out-of-order stream");
    store.Observe(liveRef,"summary-delta","s","draft");
    store.Observe(liveRef,"summary","s","final");
    store.Observe(liveRef,"summary-delta","s","ignored");
    store.Observe(liveRef,"state","failed","failure");
    const auto rows=store.Timeline(liveRef,-1);
    const auto draft=store.Timeline(liveRef,1002);
    const auto final=store.Timeline(liveRef,1003);
    check(rows.size()==1003 && rows.last().text=="failure" &&
          store.Timeline(liveRef,0).isEmpty() && draft.size()==1002 && draft.last().text=="draft" &&
          draft.last().sequence==1002 && final.size()==1002 && final.last().text=="final" &&
          final.last().sequence==1003 && store.Timeline(liveRef,1001)==events,
          "cursor crossed a future summary or terminal event");
    store.ResetHistory();
    check(store.Turns("worker").isEmpty(),"unexpected native cache");
    stream();
    check(store.Timeline(liveRef,-1)==events,"cold replay changed order");
}

void checkProgress() {
    AgentHistoryStore store;
    store.Observe(liveRef,"state","running","running",3);
    auto child=liveRef;
    child.taskId="child";
    for (int i=0;i<4;++i) store.Observe(liveRef,"progress",QString::number(i),QString::number(i));
    store.Observe(child,"progress","nested","not public");
    store.Observe(liveRef,"answer","answer","not public");
    store.Observe(liveRef,"progress","long",QString(700,'x'));
    check(store.Timeline(liveRef,-1).first().itemId=="running" &&
          store.PublicProgress(liveRef,3)==QStringList{"2","3",QString(600,'x')} &&
          store.PublicProgress(liveRef,4).isEmpty() && store.PublicProgress(child,3).isEmpty(),
          "wrong native public progress or identity");
    store.Observe(liveRef,"state","running","running",4);
    check(store.PublicProgress(liveRef,3).isEmpty() && store.PublicProgress(liveRef,4).isEmpty(),
          "conflicting assignment leaked progress");

}

void checkFailureProjection() {
    AgentHistoryStore store;
    const AgentTraceRef root{"session","thread","turn",{}};
    auto child=root;
    child.taskId="child";
    const auto success=[&] {
        store.Observe(root,"tool-result","call","initial result",0,{},"ok",1030,
                      {{"status","completed"},{"exitCode",0}});
    };
    const auto reject=[&] {
        store.Observe(root,"tool-result","call","rejected",0,{},"error",1040,
                      {{"status","failed"},{"exitCode",1}});
    };
    store.Observe(root,"state","running","running",0,{},{},1000);
    store.Observe(root,"progress","note","working",0,{},{},1010);
    store.Observe(root,"tool-start","call","operation",0,{},{},1020);
    success();
    store.Observe(root,"state","failed","failed",0,{},{},1050);
    check(store.Agents(root,4).first().status=="running" &&
          store.Agents(root,-1).first().status=="failed" && store.Agents(root,-1).first().activity.isEmpty(),
          "A preceding tool result became the failure reason");
    store.Observe(root,"state","failed","turn rejected",0,{},{},1050);
    store.Observe(child,"tool-result","call","child result",0,{},"ok",1060);
    store.Observe(root,"receipt","child","child completed",0,{},{},1070);
    reject();
    success();
    const auto rows=store.Timeline(root,-1);
    check(rows.size()==6 && rows.at(1).kind=="progress" && rows.at(3).sequence==4 &&
          rows.at(3).outcome=="error" && rows.at(3).text=="rejected" &&
          rows.at(3).toolTarget.value("exitCode").toInt()==1 && rows.last().kind=="receipt" &&
          store.Timeline(child,-1).first().outcome=="ok","Conflicting receipts mixed outcomes or actors");
    const auto main=store.Agents(root,-1).first();
    check(main.status=="failed" && main.activity=="turn rejected","A late child receipt hid the turn error");

    // Detached reconciliation may see only the terminal header first.
    store.ResetHistory();
    store.Observe(root,"state","failed",{},0,{},{},1050);
    store.Observe(root,"state","running","running",0,{},{},1000);
    store.Observe(root,"progress","note","working",0,{},{},1010);
    success();
    store.Observe(root,"state","failed","turn rejected",0,{},{},1050);
    const auto replay=store.Timeline(root,-1);
    check(replay.size()==4 && replay.last().itemId=="failed" && replay.last().text=="turn rejected" &&
          store.Agents(root,-1).first().activity=="turn rejected","Restored failure detail was lost");

    store.ResetHistory();
    store.Observe(root,"state","unknown","pending");
    store.Observe(root,"receipt","child","child completed");
    check(store.Agents(root,-1).first().activity=="pending","Unconfirmed turn appeared to have a result");
    store.Observe(root,"state","running","running");
    reject();
    store.Observe(root,"tool-result","delivery","signed",7,"deliver","delivered");
    store.Observe(root,"tool-result","delivery","unrelated",8,"deliver","error");
    store.Observe(root,"tool-result","delivery","unbound",0,"deliver","error");
    check(store.Timeline(root,-1).last().outcome=="delivered","A foreign ticket changed the receipt");
    store.Observe(root,"tool-result","delivery","denied",7,"deliver","error");
    store.Observe(root,"tool-result","delivery","signed",7,"deliver","delivered");
    const auto delivery=store.Timeline(root,-1).last();
    check(delivery.outcome=="error" && delivery.text=="denied" && delivery.ticket==7,
          "A reloaded rejection kept the success body");
    store.Observe(root,"state","completed","completed");
    check(store.Agents(root,-1).first().status=="completed","A failed tool decided the whole turn");
}

void checkTurnIndex() {
    AgentHistoryStore store;
    const auto add = [&](const QString& session,int number) {
        const AgentTraceRef ref{session,"shared-thread",QString("round-%1").arg(number,3,10,QChar('0')),{}};
        store.Observe(ref,"state","completed",session,0,{},{},1000+number/2);
    };
    for (int i=104;i>=0;--i) add("alpha",i);
    add("other",42);
    const auto verify = [&](int count) {
        const auto turns=store.Turns("alpha");
        check(turns.size()==count && store.Turns("other").size()==1,"foreign or missing cached turn");
        for (int i=0;i<count;++i)
            check(turns[i].root.sessionId=="alpha" &&
                  turns[i].root.parentTurnId==QString("round-%1").arg(i,3,10,QChar('0')),
                  "unstable order for equal timestamps");
        const auto other=store.Turns("other").first().root;
        check(store.Timeline(other,1).value(0).text=="other" &&
              store.Timeline(turns[42].root,1).value(0).text=="alpha","cross-session timeline");
    };
    verify(105);
    add("alpha",105);
    verify(106);
    store.ResetHistory();
    check(store.Turns("alpha").isEmpty(),"native turns survived without replay");
    for (int i=0;i<106;++i) add("alpha",i);
    add("other",42);
    verify(106);
}
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    const QString thread = "bb6af606-30f2-4724-b998-30293fd49d80";
    checkStream();
    checkTurnIndex();
    checkProgress();
    checkFailureProjection();
    AgentHistoryStore history;
    auto ref = [&](const QString& turn) { return AgentTraceRef{"worker",thread,turn,{}}; };
    auto child=ref("order");
    child.taskId="child";
    const auto seedNative = [&](AgentHistoryStore& store) {
        qint64 ms = 1000;
        for (const QString turn : {"success","failure","error","abort","snapshot","live","open","order",
                                   "unbound","wrong-owner","review"}) {
            store.Observe(ref(turn),"state","running","running",0,{},{},++ms);
            store.Observe(ref(turn),"state","unknown","offline",0,{},{},9999);
        }
        store.Observe(ref("live"),"state","failed","live error",0,{},{},ms+1);
        store.Observe(child,"tool-result","retry","child",11,"deliver","error",ms);
        store.Observe(ref("order"),"tool-result","retry","partial",0,"deliver","ok",ms);
        store.Observe(ref("order"),"tool-result","reject","rejected",7,"deliver","error",ms);
    };
    seedNative(history);
    check(history.Turns("worker").size()==11,"missing initial native turns");
    history.ResetHistory();
    check(history.Turns("worker").isEmpty(),"native turns survived reset");
    AgentHistoryStore restored;
    check(restored.Turns("worker").isEmpty(),"Stale native events loaded before resume");
    seedNative(restored);
    auto verify = [&](AgentHistoryStore& store, const QString& turn, const QString& status) {
        const auto nodes = store.Agents(ref(turn),-1);
        check(nodes.size()==1 && nodes.first().status==status, "incorrect recovered status");
        int terminal = 0;
        for (const auto& e : store.Timeline(ref(turn),-1))
            if (e.kind=="state" && (e.itemId=="completed" || e.itemId=="failed" || e.itemId=="interrupted")) ++terminal;
        check(terminal==(status=="unknown" ? 0 : 1), "contradictory terminal states");
    };
    // The app-server adapter supplies native observations through the trace
    // writer. CheckTicketIntegrity exercises the corresponding full dynamic tool inputs.
    verify(restored,"success","unknown");
    const auto replay = [&](AgentHistoryStore& store) {
        auto terminal = [&](const QString& turn,const QString& status,const QString& text={}) {
            store.Observe(ref(turn),"state","running","running",0,{},{},1001);
            store.Observe(ref(turn),"state",status,text.isEmpty() ? status : text,0,{},{},1200);
        };
        terminal("success","completed");
        terminal("failure","failed",modelServiceErrorText("unexpected status 402 Payment Required, url: https://private.invalid"));
        terminal("error","failed","denied");
        terminal("abort","interrupted");
        terminal("snapshot","completed");
        store.Observe(ref("order"),"state","running","running",7,{},{},1010);
        for (const QString id : {"reject","other","foreign","stale","wrong-args","wrong-revision","explicit","retry"}) {
            const bool bound = !id.startsWith("wrong-");
            const auto ticket = bound ? 7 : 0;
            const auto target = bound ? QJsonObject{{"number",7}} : QJsonObject{};
            store.Observe(ref("order"),"tool-start",id,"collaboration_request",ticket,"deliver",{},1011,target);
            const QString outcome = id=="explicit" || id=="retry" ? "delivered" : id=="reject" ? "error" : "ok";
            store.Observe(ref("order"),"tool-result",id,"reply",ticket,"deliver",outcome,1012);
        }
        store.Observe(ref("order"),"state","completed","completed",7,{},{},1013);
        for (const QString turn : {"unbound","wrong-owner","review"}) {
            store.Observe(ref(turn),"tool-result","not-owned","reply",0,"deliver","error",1012);
            terminal(turn,"completed");
        }
    };
    replay(restored);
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
        replay(restored);
        restored.Observe(ref("snapshot"),"state","failed","transport error",0,{},{},1010);
        restored.Observe(ref("snapshot"),"state","unknown","late disconnect");
        verify(restored,"snapshot","failed");
        check(restored.Timeline(ref("order"),-1)==order, "non-idempotent journal replay");
    }
    AgentHistoryStore reopened;
    check(reopened.Turns("worker").isEmpty(),"Reopen unexpectedly recovered a local native mirror");
    seedNative(reopened);
    replay(reopened);
    reopened.Observe(ref("snapshot"),"state","failed","transport error",0,{},{},1010);
    for (const QString status : {"completed","failed","interrupted"})
        reopened.Observe(ref("direct-"+status),"state",status,status);
    verify(reopened,"snapshot","failed");
    verify(reopened,"success","completed");
    verify(reopened,"failure","failed");
    verify(reopened,"abort","interrupted");
    for (const QString status : {"completed","failed","interrupted"})
        verify(reopened,"direct-"+status,status);
    check(reopened.Timeline(ref("snapshot"),-1).last().text=="transport error", "lost failure detail");
    check(reopened.Timeline(ref("order"),-1)==order, "restart changed delivery history");
}
