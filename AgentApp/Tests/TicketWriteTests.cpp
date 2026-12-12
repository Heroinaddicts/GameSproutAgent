#include "ToolRunModule.h"
#include "TicketFileTools.h"
#include "AgentStateFile.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QSemaphore>
#include <QTemporaryDir>
#include <QUuid>
#include <stdexcept>

#ifndef AGENT_TEST_TICKET_WRITES
#error Build the standalone ticket write test and its tool sources with AGENT_TEST_TICKET_WRITES
#endif

namespace {
enum class Stop { None, Before, After, Shutdown, FailCommit };
Stop action = Stop::None;
QSemaphore ready, resumeWrite;

void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

QString hash(const QByteArray& data) {
    return QString::fromLatin1(QCryptographicHash::hash(data,QCryptographicHash::Sha256).toHex());
}

void writeFile(const QString& path, const QByteArray& data) {
    QFile file(path);
    check(file.open(QIODevice::WriteOnly) && file.write(data)==data.size() && file.flush(),"fixture write");
}

QString version(const QString& path) {
    if (!QFileInfo::exists(path)) return "absent";
    QFile file(path);
    check(file.open(QIODevice::ReadOnly),"fixture read");
    return hash(file.readAll());
}

QJsonObject load(const QString& path) {
    QString error;
    QJsonObject data;
    check(AgentApp::StateFile::Load(path,data,error) && !data.isEmpty(),"missing persisted state");
    return data;
}

void save(const QString& path, const QJsonObject& data) {
    QString error;
    check(AgentApp::StateFile::Save(path,data,error),"fixture state write");
}

QJsonObject output(const QJsonObject& row) {
    return QJsonDocument::fromJson(row["output"].toString().toUtf8()).object();
}
}

// Executed by the real worker after persisting the intent, before publishing any bytes.
namespace TicketFileTools {
void beforePublish(QFileDevice& staged) {
    if (action == Stop::FailCommit) {
        // Force QSaveFile::commit() itself to fail, even on systems allowing rename of open files.
        dynamic_cast<QSaveFile&>(staged).cancelWriting();
    } else if (action == Stop::Before) {
        ready.release();
        if (!resumeWrite.tryAcquire(1,10000)) qFatal("write barrier timed out");
    }
}
}

struct TicketWriteFixture {
    QTemporaryDir temp;
    ToolRunModule tools;
    const QString rel = "Owner/example.txt";
    QString root, ticket, target, ledger, receipts;
    QJsonObject interrupted;

    explicit TicketWriteFixture(bool create = false) {
        check(temp.isValid(),"temporary directory");
        const auto base = QFileInfo(temp.path()).canonicalFilePath();
        root = base + "/project";
        ticket = base + "/workspaces/" + hash("demo") + "/tickets/1";
        target = root + "/" + rel;
        ledger = ticket + "/edits.json";
        check(QDir().mkpath(root+"/Owner") && QDir().mkpath(ticket+"/originals"),"fixture directories");
        if (!create) writeFile(target,"old");
        save(ticket+"/identity.json",{{"projectId","demo"},{"actorId","actor"},{"number",1},
             {"workspaceId",QUuid::createUuid().toString()},{"projectRoot",root},{"writableDirectories",QJsonArray{"Owner"}}});
        tools.root_ = base + "/project-tool-runs";
        receipts = tools.Directory("actor");
    }

    ProjectToolCall call(QString id, QString name, QJsonObject args) const {
        args["path"] = rel;
        return {"actor","thread","turn",id,root,name,args,1,1,ticket};
    }

    ProjectToolCall patch(QString id, QByteArray from, QString to) const {
        return call(id,"ticket_apply_patch",{{"expected_version",hash(from)},{"old_text",QString::fromUtf8(from)},{"new_text",to}});
    }

    QString receiptId(const ProjectToolCall& c) const {
        return hash((c.threadId+QChar(0)+c.turnId+QChar(0)+c.callId).toUtf8());
    }

    void execute(const ProjectToolCall& c, IToolRunModule::Completion reply) {
        if (c.ticketNumber) tools.ExecuteIsolated(c,{"Owner"},"1",std::move(reply));
        else tools.Execute(c,std::move(reply));
    }

    QJsonObject run(const ProjectToolCall& c, Stop stop = Stop::None) {
        const auto path = receipts+"/"+receiptId(c)+".json";
        int replies = 0;
        bool success = false;
        QString text;
        action = stop;
        execute(c,[&](bool ok,const QString& out) {
            ++replies;
            success = ok;
            text = out;
        });
        if (stop == Stop::Before) {
            check(ready.tryAcquire(1,10000),"worker did not reach the pre-commit barrier");
            interrupted = load(ledger);
            tools.Cancel(c.sessionId,c.turnId);
            resumeWrite.release();
        }
        // Barrier two: even the worker's future is complete, but Update has not collected it.
        check(tools.pool_.waitForDone(10000),"worker did not finish");
        action = Stop::None;
        check(replies==0 && load(path)["status"]=="running","result collected before Update");
        if (stop == Stop::After) tools.Cancel(c.sessionId,c.turnId);
        if (stop == Stop::Shutdown) tools.Release(nullptr);
        else tools.Update(nullptr);
        const auto row = load(path);
        if (stop == Stop::Shutdown) check(replies==0,"callback during shutdown");
        else check(replies==1 && success==(row["status"]=="completed") && row["output"]==text,
                   "callback and durable receipt disagree");
        return row;
    }

    void restart() { tools.Release(nullptr); } // Clear memory and reopen receipts from the same data directory.

    void restartAndReplay(const ProjectToolCall& c, const QJsonObject& row) {
        restart();
        bool replayed = false;
        execute(c,[&](bool ok,const QString& text) {
            replayed = ok==(row["status"]=="completed") && row["output"]==text;
        });
        check(replayed && tools.jobs_.isEmpty(),"restart lost the receipt or repeated the write");
    }

    QJsonObject interrupt(const ProjectToolCall& c, bool published = true) {
        // This module is discarded without Update or Release. The fresh module
        // below sees only the actual files that survived the worker barrier.
        ToolRunModule process;
        process.root_ = tools.root_;
        const auto unexpected = [](bool,const QString&) { qFatal("callback before Update"); };
        if (c.ticketNumber) process.ExecuteIsolated(c,{"Owner"},"1",unexpected);
        else process.Execute(c,unexpected);
        check(process.pool_.waitForDone(10000) && process.jobs_.size()==1,"lost interrupted worker");
        const auto result = process.jobs_.first()->result.result();
        const auto row = load(receipts+"/"+receiptId(c)+".json");
        check(result.success==published && row["status"]=="running"
              && row.contains("publication")==published,"unexpected durable state at worker barrier");
        if (published) check(row["publication"].toObject()["output"]==result.text,"lost original worker output");
        return row;
    }

    void recover(const ProjectToolCall& c, const QString& expectedOutput = {}) {
        restart();
        const auto history = tools.Records(c.sessionId);
        const auto row = load(receipts+"/"+receiptId(c)+".json");
        const auto status = expectedOutput.isEmpty() ? "unknown" : "completed";
        bool found = false;
        for (const auto& record : history)
            if (record.call.callId==c.callId && record.status==status) found = true;
        check(found && row["status"]==status && !row.contains("publication"),"inconsistent recovered status");
        if (expectedOutput.isEmpty())
            check(output(row)["code"]=="WRITE_OUTCOME_UNKNOWN" && output(row)["ok"]==false,"uncertain write reported success");
        else check(row["output"]==expectedOutput && output(row)["version"]==version(target),"wrong recovered output");
        check(!output(row).contains("draft_id"),"interruption generated a draft");
        if (c.ticketNumber)
            check(inspect("ticket_read_draft",{{"draft_id",receiptId(c)}})["code"]=="INVALID_DRAFT",
                  "interrupted write was exposed as a failed draft");
        restartAndReplay(c,row);
    }

    QJsonObject inspect(const QString& name, QJsonObject args = {}) const {
        const std::atomic_bool cancelled{false};
        auto result = TicketFileTools::Execute(call("inspect",name,args),{"Owner"},"1",cancelled,{},receipts);
        return QJsonDocument::fromJson(result.text.toUtf8()).object();
    }

    void checkChange(const QString& status, const QByteArray& bytes) const {
        const auto changes = inspect("ticket_get_changes")["changes"].toArray();
        check(changes.size()==1,"expected exactly one change");
        const auto entry = changes.at(0).toObject();
        check(entry["status"]==status && entry["version"]==hash(bytes)
              && entry["base_version"]==hash("old"),"wrong change classification or version");
    }
};

namespace {
void failedWriteAndRecovery() {
    TicketWriteFixture f;
    check(f.run(f.patch("first","old","changed"))["status"]=="completed","initial write failed");
    f.checkChange("modified","changed");
    const auto next = f.patch("second","changed","newer");
    const auto failed = f.run(next,Stop::FailCommit);
    check(failed["status"]=="failed" && output(failed)["code"]=="WRITE_FAILED"
          && version(f.target)==hash("changed"),"second commit failure was not reproduced");
    f.restartAndReplay(next,failed);
    f.checkChange("modified","changed");
    check(f.inspect("ticket_read_draft",{{"draft_id",output(failed)["draft_id"]}})["text"]=="newer","lost failed draft");
    writeFile(f.target,"newer"); // Even an external edit identical to the failed candidate is external.
    f.checkChange("changed_outside_ticket","newer");
    writeFile(f.target,"changed");
    f.run(f.patch("stop","changed","third"),Stop::Before);
    check(f.interrupted["pending"].toObject()["version"]==hash("third")
          && f.interrupted["files"].toObject()[f.rel].toObject()["committed"]==hash("changed"),
          "intent overwrote last committed version");
    // Simulate interruption on each side of rename with the very same on-disk intent.
    for (bool published : {false,true}) {
        save(f.ledger,f.interrupted);
        if (published) writeFile(f.target,"third");
        f.restart();
        const QByteArray actual = published ? "third" : "changed";
        f.checkChange("modified",actual);
        const auto recovered = load(f.ledger);
        check(!recovered.contains("pending") && recovered["files"].toObject()[f.rel].toObject()["committed"]==hash(actual),
              "restart did not settle the durable intent");
    }
    writeFile(f.target,"external");
    f.checkChange("changed_outside_ticket","external");
    writeFile(f.target,"old");
    f.checkChange("changed_outside_ticket","old");
}

void stopAtBarrier(bool create, Stop when) {
    TicketWriteFixture f(create);
    const auto c = create ? f.call("create","ticket_create_file",{{"content","changed"}})
                          : f.patch("patch","old","changed");
    const auto row = f.run(c,when);
    const auto result = output(row);
    f.restartAndReplay(c,row);
    const auto draft = f.inspect("ticket_read_draft",{{"draft_id",f.receiptId(c)}});
    const auto ledger = load(f.ledger);
    check(!ledger.contains("pending"),"normal completion left an intent");
    if (when == Stop::Before) {
        check(row["status"]=="cancelled" && result["draft_id"]==f.receiptId(c)
              && draft["text"]=="changed" && version(f.target)==(create ? QString("absent") : hash("old"))
              && ledger["files"].toObject().isEmpty(),"pre-commit cancellation changed bytes or lost draft");
    } else {
        check(row["status"]=="completed" && result["ok"]==true && result["version"]==hash("changed")
              && version(f.target)==hash("changed") && !result.contains("draft_id") && draft["code"]=="INVALID_DRAFT"
              && ledger["files"].toObject()[f.rel].toObject()["committed"]==hash("changed"),
              "late cancellation hid committed bytes or exposed a draft");
    }
}

void ordinaryLateStop(bool create) {
    TicketWriteFixture f(create);
    auto c = create ? f.call("create","create_file",{{"content","changed"}})
                    : f.patch("edit","old","changed");
    if (!create) c.name = "edit_file";
    c.ticketNumber = c.ticketRevision = 0;
    c.ticketDirectory.clear();
    const auto row = f.run(c,Stop::After);
    f.restartAndReplay(c,row);
    check(row["status"]=="completed" && output(row)["version"]==hash("changed")
          && version(f.target)==hash("changed") && !QFileInfo::exists(f.ledger),
          "late cancellation hid an ordinary edit or created a ticket ledger");
}

void lostBeforeUpdate(bool create, bool ordinary) {
    TicketWriteFixture f(create);
    auto c = create ? f.call("create","ticket_create_file",{{"content","changed"}})
                    : f.patch("edit","old","changed");
    if (ordinary) {
        c.name = create ? "create_file" : "edit_file";
        c.ticketNumber = c.ticketRevision = 0;
        c.ticketDirectory.clear();
    }
    const auto pending = f.interrupt(c);
    check(version(f.target)==hash("changed"),"worker barrier preceded publication");
    f.recover(c,pending["publication"].toObject()["output"].toString());
    check(version(f.target)==hash("changed"),"recovery changed the file");
}

void uncertainPublication() {
    {
        TicketWriteFixture f;
        const auto c = f.patch("edit","old","changed");
        auto pending = f.interrupt(c);
        // Losing the checkpoint leaves matching bytes and ledger, but no proof
        // binding this call to the commit. Replaying it would be unsafe.
        pending.remove("publication");
        save(f.receipts+"/"+f.receiptId(c)+".json",pending);
        f.recover(c);
        check(version(f.target)==hash("changed"),"missing proof triggered a rewrite");
    }
    {
        TicketWriteFixture f;
        const auto c = f.patch("edit","old","changed");
        f.interrupt(c);
        writeFile(f.target,"external");
        f.recover(c);
        f.checkChange("changed_outside_ticket","external");
    }
    {
        TicketWriteFixture f;
        const auto c = f.patch("edit","old","changed");
        f.interrupt(c);
        auto identity = load(f.ticket+"/identity.json");
        identity["workspaceId"] = QUuid::createUuid().toString();
        save(f.ticket+"/identity.json",identity);
        f.recover(c);
    }
    {
        TicketWriteFixture f;
        const auto first = f.patch("first","old","changed");
        const auto prior = f.interrupt(first);
        f.recover(first,prior["publication"].toObject()["output"].toString());
        const auto second = f.patch("second","old","changed");
        f.interrupt(second,false); // Identical path and desired hash, but no publication on this call.
        f.recover(second);
        const auto third = f.patch("third","old","changed");
        auto misplaced = f.interrupt(third,false);
        misplaced["publication"] = prior["publication"];
        save(f.receipts+"/"+f.receiptId(third)+".json",misplaced);
        f.recover(third);
    }
}
}

int main(int argc,char** argv) {
    QCoreApplication app(argc,argv);
    try {
        failedWriteAndRecovery();
        uncertainPublication();
        for (bool create : {false,true}) {
            ordinaryLateStop(create);
            lostBeforeUpdate(create,false);
            lostBeforeUpdate(create,true);
            for (auto action : {Stop::Before,Stop::After,Stop::Shutdown}) stopAtBarrier(create,action);
        }
        return 0;
    } catch (const std::exception& error) {
        qCritical("%s",error.what());
        return 1;
    }
}
