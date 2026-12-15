#include "AgentHistoryStore.h"
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QElapsedTimer>
#include <QProcess>
#include <QTemporaryDir>
#include <QThread>
#include <cstdlib>
#include <cstdio>

namespace {
void check(bool ok, const char* reason) {
    if (!ok) qFatal("%s", reason);
}
QString json(const QJsonObject& value) {
    return QString::fromUtf8(QJsonDocument(value).toJson(QJsonDocument::Compact));
}

const AgentTraceRef liveRef{"worker","worker-thread","stream",{}};

// Deliberately skip destructors: only complete appended rows are available
// after a hard stop. A copied tail models the commit/unlink crash window.
void crashWriter(const QString& directory) {
    AgentHistoryStore live;
    check(live.OpenHistory(directory), "open streaming history");
    QElapsedTimer clock;
    clock.start();
    live.Observe(liveRef,"state","running","running",3);
    for (int i=0; i<1000; ++i)
        live.Observe(liveRef,"tool-result",QString::number(i),QString(500,'x'));
    const auto posted=clock.elapsed();
    check(live.FlushHistory(),"flush streaming journal");
    check(QDir(directory).entryList({"*.json"},QDir::Files).isEmpty(),"a running turn has been fully serialized");
    std::printf("Posted 1001 events in %lld ms, drained in %lld ms total\n",
                static_cast<long long>(posted),static_cast<long long>(clock.elapsed()));
    std::fflush(stdout);
    std::_Exit(0);
}

void checkJournal(const QDir& dir) {
    QProcess child;
    child.setProcessChannelMode(QProcess::ForwardedChannels);
    child.start(QCoreApplication::applicationFilePath(),{"--crash-writer",dir.path()});
    check(child.waitForFinished(20000) && child.exitStatus()==QProcess::NormalExit && !child.exitCode(),"writer child");
    const auto base=dir.filePath(AgentHistoryJournal::Key(liveRef));
    const auto path=base+".pending", saved=base+".json";
    QFile file(path);
    check(file.open(QIODevice::ReadOnly),"read journal");
    const auto body=file.readAll();
    file.close();
    check(body.count('\n')==1001 && body.size()<1024*1024,"not one compact row per event");
    check(file.open(QIODevice::Append) && file.write("{\"torn\":")>0,"append torn tail");
    file.close();

    AgentHistoryStore store;
    check(store.OpenHistory(dir.path()),"recover completed rows");
    auto events=store.Timeline(liveRef,-1);
    check(events.size()==1001 && events.first().itemId=="running","lost journal");
    for (qsizetype i=1; i<events.size(); ++i)
        check(events[i].sequence==i+1 && events[i].itemId==QString::number(i-1),"out-of-order append");
    store.Observe(liveRef,"tool-result","1","duplicate");
    store.Observe(liveRef,"summary-delta","s","draft");
    store.Observe(liveRef,"summary","s","final");
    store.Observe(liveRef,"summary-delta","s","ignored");
    store.Observe(liveRef,"state","failed","failure");
    check(QFileInfo::exists(saved) && !QFileInfo::exists(path),"failure checkpoint not published");
    check(store.CloseHistory(),"close corrected journal");

    // Reading the turn list should not deserialize the event body.
    AgentHistoryStore indexed;
    check(indexed.OpenHistory(dir.path()) && indexed.Turns("worker").size()==1,"read index");
    check(QFile::rename(saved,saved+".hold"),"temporarily detach snapshot");
    check(indexed.Timeline(liveRef,-1).isEmpty(),"eager snapshot read");
    check(QFile::rename(saved+".hold",saved),"restore snapshot");
    const auto rows=indexed.Timeline(liveRef,-1);
    check(rows.size()==1003 && rows.at(1001).text=="final" && rows.last().text=="failure","recover snapshot");
    // Cutoffs are journal sequence numbers, even when summaries collapse several rows.
    const auto draft=indexed.Timeline(liveRef,1002);
    const auto final=indexed.Timeline(liveRef,1003);
    check(indexed.Timeline(liveRef,0).isEmpty() && draft.size()==1002 && draft.last().text=="draft" &&
          draft.last().sequence==1002 && final.size()==1002 && final.last().text=="final" &&
          final.last().sequence==1003 && indexed.Timeline(liveRef,1001)==rows.mid(0,1001),
          "recovery cursor crossed a future summary or terminal event");
    check(indexed.CloseHistory(),"close index");

    // A cold UI lookup returns before any completion can run, even on a
    // warm filesystem. Multiple views share a read but receive actor-specific
    // notifications. An authoritative update must win over a late snapshot.
    check(indexed.OpenHistory(dir.path()),"open display index");
    auto nested=liveRef;
    nested.taskId="child";
    indexed.Observe(nested,"created","task","Child title");
    check(indexed.CloseHistory() && indexed.OpenHistory(dir.path()),"reopen display index");
    int rootReady=0, childReady=0;
    indexed.SubscribeTrace([&](const AgentTraceRef& who) {
        check(QThread::currentThread()==QCoreApplication::instance()->thread(),"notified off owner thread");
        if (who==liveRef) ++rootReady;
        else if (who==nested) ++childReady;
        else check(false,"foreign turn callback");
    });
    check(indexed.DisplayTimeline(liveRef).isEmpty() && indexed.DisplayAgents(liveRef).isEmpty() &&
          indexed.DisplayTimeline(nested).isEmpty() && !childReady && !rootReady,"blocking display lookup");
    auto waitForDisplay=[&] {
        QElapsedTimer timer;
        timer.start();
        while ((!rootReady || !childReady) && timer.elapsed()<5000) {
            QCoreApplication::processEvents();
            QThread::msleep(1);
        }
        check(rootReady==1 && childReady==1,"missing or duplicated ready callback");
    };
    waitForDisplay();
    check(indexed.DisplayTimeline(liveRef)==rows && indexed.DisplayAgents(liveRef).size()==2 &&
          indexed.DisplayTimeline(nested).size()==1,"wrong display projection");
    check(indexed.CloseHistory() && indexed.OpenHistory(dir.path()),"reopen for race");
    check(indexed.DisplayTimeline(nested).isEmpty(),"display changed before completion");
    rootReady=childReady=0;
    indexed.SubscribeTrace([&](const AgentTraceRef& who) {
        if (who==liveRef) ++rootReady;
        if (who==nested) ++childReady;
    });
    indexed.Observe(liveRef,"answer","late","new live event");
    waitForDisplay();
    check(indexed.DisplayTimeline(liveRef).size()==rows.size()+1,"lost live state to stale display read");
    check(indexed.CloseHistory() && indexed.OpenHistory(dir.path()),"reopen for cancellation");
    check(indexed.DisplayTimeline(liveRef).isEmpty() && indexed.CloseHistory(),"cancel display read");
    check(indexed.OpenHistory(dir.path()),"reopen cancelled reader");
    indexed.SubscribeTrace([](const AgentTraceRef&){ check(false,"stale callback after reopen"); });
    QCoreApplication::processEvents();
    const auto latest=indexed.Timeline(liveRef,-1);
    check(latest.size()==rows.size()+1 && indexed.CloseHistory(),"state after cancelled reader");

    check(file.open(QIODevice::WriteOnly) && file.write(body)==body.size(),"simulate stale journal");
    file.close();
    check(store.OpenHistory(dir.path()) && store.Timeline(liveRef,-1)==latest,"log replayed after snapshot commit");
    check(store.CloseHistory(),"close stale log");
    check(file.open(QIODevice::WriteOnly) && file.write("invalid\n")>0,"committed invalid row");
    file.close();
    check(!store.OpenHistory(dir.path()),"accepted malformed committed row");
}

void checkTurnIndex(const QString& directory) {
    AgentHistoryStore store;
    check(store.OpenHistory(directory),"open history for paging");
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
    check(store.CloseHistory() && store.OpenHistory(directory),"reopen turn index");
    verify(106);
    check(store.CloseHistory(),"close turn index");
}

void checkWriteFailure(const QDir& dir) {
    AgentHistoryStore store;
    check(store.OpenHistory(dir.path()),"open failure test");
    check(QDir().rmdir(dir.path()),"simulate missing disk");
    store.Observe(liveRef,"answer","first","keep");
    check(!store.FlushHistory(),"failure hidden");
    check(dir.mkpath("."),"restore disk");
    store.Observe(liveRef,"answer","second","also keep");
    check(store.FlushHistory(),"retry failed snapshot");
    store.Observe(liveRef,"answer","third","after recovery");
    const auto expected=store.Timeline(liveRef,-1);
    check(store.CloseHistory() && store.OpenHistory(dir.path()),"reopen recovered disk");
    check(expected.size()==3 && store.Timeline(liveRef,-1)==expected,"lost row on write failure");
}
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    if (argc==3 && app.arguments().at(1)=="--crash-writer") crashWriter(app.arguments().at(2));
    QTemporaryDir temp;
    const QString thread = "bb6af606-30f2-4724-b998-30293fd49d80";
    const auto dir = temp.filePath("agent-history");
    check(temp.isValid() && QDir().mkpath(temp.filePath("codex/sessions")), "temporary storage");
    checkJournal(QDir(temp.filePath("stream")));
    checkTurnIndex(temp.filePath("turn-index"));
    checkWriteFailure(QDir(temp.filePath("write-failure")));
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
    check(history.CloseHistory(),"drain before restart");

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
    check(restored.CloseHistory(),"drain before corrected restart");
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
