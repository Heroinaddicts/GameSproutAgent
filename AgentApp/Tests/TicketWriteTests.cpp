#include "ToolRunModule.h"
#include "TicketFileTools.h"
#include "AgentStateFile.h"
#include "ProjectEditTools.h"
#include "../Modules/Shared/TicketDeliveryScope.h"
#include "../Modules/Shared/WorkflowRules.h"
#include "../Modules/Shared/TicketSource.h"
#include "../Modules/Shared/TicketBuildEvidence.h"
#include "../Modules/Shared/BuildCandidate.h"
#include "../Modules/Shared/PlatformCapabilities.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSemaphore>
#include <QTemporaryDir>
#include <QThread>
#include <QUuid>
#include <filesystem>
#include <stdexcept>
#ifdef Q_OS_MACOS
#include <sys/wait.h>
#endif
#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <io.h>
#include <winioctl.h>
#endif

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

#ifdef Q_OS_WIN
HANDLE stateReader(const QString& path, bool shareDelete) {
    const auto native = QDir::toNativeSeparators(path);
    const auto share = FILE_SHARE_READ | FILE_SHARE_WRITE | (shareDelete ? FILE_SHARE_DELETE : 0);
    const auto held = CreateFileW(reinterpret_cast<LPCWSTR>(native.utf16()), GENERIC_READ,
                                  share, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    check(held != INVALID_HANDLE_VALUE,"open state reader");
    return held;
}

bool replacementDenied(const QString& error) {
    return error.contains(QRegularExpression(QStringLiteral("\\[stage=atomic_replace win32=[1-9][0-9]*\\]$")));
}

void sharedStateReplacement() {
    QTemporaryDir dir;
    check(dir.isValid(),"state directory");
    const auto path = dir.filePath("state.json");
    const QJsonObject first{{"version",1},{"revision",1},{"text","首版\n完整内容"}};
    const QJsonObject next{{"version",1},{"revision",2},{"text","新版本"}};
    save(path,first);
    const auto original = version(path);
    {
        const auto held = stateReader(path,true);
        const auto close = qScopeGuard([&]{ CloseHandle(held); });
        save(path,next);
        char bytes[1024];
        DWORD size = 0;
        check(ReadFile(held,bytes,sizeof(bytes),&size,nullptr) && hash(QByteArray(bytes,size)) == original &&
              QJsonDocument::fromJson(QByteArray(bytes,size)).object() == first,"reader lost the old snapshot");
        check(load(path) == next,"a new reader did not see the complete replacement");
    }
    const auto committed = version(path);
    {
        const auto held = stateReader(path,false);
        const auto close = qScopeGuard([&]{ CloseHandle(held); });
        QString error;
        check(!AgentApp::StateFile::Save(path,first,error) && replacementDenied(error),
              "replacement bypassed delete sharing or failed at a different stage");
    }
    check(version(path) == committed && load(path) == next,"failed replacement changed committed state");
    const auto entries = QDir(dir.path()).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
    check(entries == QStringList{"state.json"},"state replacement left a temporary file");
}
#endif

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
        ProjectToolCall result{"actor","thread","turn",id,root,name,args,1,1,ticket};
        result.scratchDirectory = root + "/Output";
        result.scratchDriveIdentity = QStringLiteral("");
        result.scratchDataDirectory = QFileInfo(root).absolutePath();
        return result;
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

#if defined(Q_OS_MACOS) || defined(Q_OS_WIN)
    void useParentFixture(const QString& base) {
        check(temp.remove(),"unused child fixture");
        root=base+"/project";
        ticket=base+"/workspaces/"+hash("demo")+"/tickets/1";
        tools.root_=base+"/project-tool-runs";
        receipts=tools.Directory("actor");
    }
#endif

    void ordinaryOutputReceipt() {
        const auto relative = (QString(110,'d') + '/').repeated(4) + "report.md";
        const auto name = "@output/" + relative;
        ProjectToolCall c{"actor","thread","turn","publish",root,"create_file",
                          {{"path",name},{"content","complete"}}};
        c.outputDirectory = QFileInfo(root).absolutePath() + "/output";
        c.rootDriveIdentity = c.outputDriveIdentity = QStringLiteral("");
        const auto path = c.outputDirectory + "/" + relative;
        const auto receipt = receipts + "/" + receiptId(c) + ".json";
        const auto row = run(c,Stop::After);
        check(row["status"] == "completed" && row["summary"].toString().size() > 1000 &&
              row["summary"] == row["output"] && output(row)["output_path"] == path &&
              output(row)["version"] == hash("complete") && version(path) == hash("complete"),
              "ordinary output receipt truncated or lost after late cancellation");
        const auto original = version(receipt);
        restartAndReplay(c,row);
        const auto deny = [&](const ProjectToolCall& request) {
            int rejected = 0;
            execute(request,[&](bool ok,const QString& error) { if (!ok && !error.isEmpty()) ++rejected; });
            check(rejected == 1 && tools.jobs_.isEmpty(),"mismatched output replayed or rescheduled");
        };
        auto redirected = c;
        redirected.outputDirectory += "-changed";
        deny(redirected);
        auto revoked = c;
        revoked.outputDirectory.clear();
        revoked.outputDriveIdentity = QString{};
        deny(revoked);
        auto next = c;
        next.turnId = "next";
        next.arguments["content"] = "replacement";
        const auto rejected = run(next);
        check(rejected["status"] == "failed" && output(rejected)["code"] == "ALREADY_EXISTS" &&
              !QFileInfo::exists(redirected.outputDirectory) && version(receipt) == original &&
              version(path) == hash("complete"),"continuation replaced a published file or its receipt");

        // Both fields agree but the original publication did not produce them.
        auto changed = row;
        changed["summary"] = QStringLiteral("{}");
        changed["output"] = QStringLiteral("{}");
        save(receipt,changed);
        deny(c);
        restart();
        deny(c);
        check(version(path) == hash("complete") && load(receipt) == changed,"replay rewrote damaged evidence");
        for (const auto& bytes : {QByteArray("{"), QByteArray(), QByteArray(R"({"version":999})")}) {
            writeFile(receipt,bytes);
            restart();
            int replies = 0;
            execute(c,[&](bool ok,const QString& text) {
                const auto body = QJsonDocument::fromJson(text.toUtf8()).object();
                check(!ok && body["code"]=="RECEIPT_UNVERIFIED","damaged original lacks refusal evidence");
                ++replies;
            });
            const auto history = tools.Records(c.sessionId);
            check(replies==1 && tools.jobs_.isEmpty() && !history.isEmpty() &&
                  history.last().call.callId==c.callId && history.last().status=="unknown" &&
                  version(receipt)==hash(bytes) && version(path)==hash("complete"),
                  "damaged original was changed, retried or treated as a known outcome");
        }
    }

#ifdef Q_OS_WIN
    void outputReceiptReplacement(bool shareDelete) {
        ProjectToolCall c{"actor","thread","turn","publish-report",root,"create_file",
                          {{"path","@output/protocol.md"},{"content","# Report\n"}}};
        c.outputDirectory = root + "/Output";
        c.rootDriveIdentity = c.outputDriveIdentity = QStringLiteral("");
        target = c.outputDirectory + "/protocol.md";
        const auto path = receipts+"/"+receiptId(c)+".json";
        int replies = 0;
        bool success = false;
        QString response;
        execute(c,[&](bool ok,const QString& text) { ++replies; success=ok; response=text; });
        check(tools.pool_.waitForDone(10000) && replies==0 && tools.jobs_.size()==1,"lost publication barrier");
        const auto pending = load(path);
        const auto proof = pending["publication"].toObject()["output"].toString();
        const auto digest = version(path);
        check(pending["status"]=="running" && !proof.isEmpty() && version(target)==hash("# Report\n"),
              "missing output or worker proof before Update");
        {
            const auto held = stateReader(path,shareDelete);
            const auto close = qScopeGuard([&]{ CloseHandle(held); });
            tools.Update(nullptr);
            check(replies==1 && success==shareDelete && !response.isEmpty() && tools.jobs_.isEmpty(),
                  "terminal callback ignored receipt replacement outcome");
            if (shareDelete) {
                const auto row = load(path);
                check(row["status"]=="completed" && !row.contains("publication") &&
                      row["output"]==proof && response==proof,"shared reader blocked final receipt");
            } else {
                check(replacementDenied(response),"missing atomic replacement failure in tool response");
                check(version(path)==digest && load(path)==pending,"failed final save lost the worker proof");
            }
        }
        recover(c,proof); // Reload the durable receipt, then replay this exact native call without a worker.
        check(version(target)==hash("# Report\n") &&
              QDir(c.outputDirectory).entryList(QDir::Files | QDir::Hidden)==QStringList{"protocol.md"},
              "recovery changed or duplicated the published report");
    }
#endif

    void unverifiedPublication(const ProjectToolCall& c) {
        const auto intent = version(ledger);
        int replies = 0;
        QString response;
        tools.Schedule(c,[&](bool ok,const QString& text) {
            ++replies;
            check(!ok,"unverified publication reported success");
            response = text;
        },[this](const std::atomic_bool&) { return ProjectEditTools::unverified(rel); });
        check(tools.pool_.waitForDone(10000),"unverified worker did not finish");
        tools.Update(nullptr);
        const auto row = load(receipts+"/"+receiptId(c)+".json");
        check(replies==1 && row["status"]=="unknown" && row["output"]==response &&
              output(row)["code"]=="WRITE_OUTCOME_UNKNOWN" && !output(row).contains("draft_id"),
              "uncertain publication became a retryable failure");
        const auto unresolved = [&] {
            const auto result = inspect("ticket_get_changes");
            check(result["ok"]==false && result["code"]=="READ_FAILED" && version(ledger)==intent,
                  "unreadable target settled the pending write");
        };
#ifdef Q_OS_WIN
        {
            const auto native = QDir::toNativeSeparators(target);
            const auto held = CreateFileW(reinterpret_cast<LPCWSTR>(native.utf16()),GENERIC_READ,0,
                                          nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
            check(held!=INVALID_HANDLE_VALUE,"could not hold the published file exclusively");
            const auto close = qScopeGuard([&]{ CloseHandle(held); });
            unresolved();
        }
#endif
        QDir project(root);
        check(project.rename("Owner","Offline") && !QFileInfo::exists(target),"could not hide parent directory");
        unresolved();
        check(project.rename("Offline","Owner"),"could not restore parent directory");
        recover(c); // Reopening the same call must replay only the unknown receipt, without a draft.
        check(version(ledger)==intent,"call replay consumed the pending write");
    }

    void ticketOutput(bool chinese = false) {
        struct Roster final : ISessionRoster {
            std::optional<SessionRosterEntry> FindSession(const QString& project, const QString& actor) const override {
                if (project == "demo" && actor == "actor") return SessionRosterEntry{"lead","thread",{"Owner"}};
                if (project == "demo" && actor == "lead") return SessionRosterEntry{{},"lead-thread",{"."}};
                return std::nullopt;
            }
        } roster;
        AgentProject project;
        project.id = "demo";
        project.path = root;
        project.rootDriveIdentity = QStringLiteral("");
        project.outputDirectory = QFileInfo(root).absolutePath() + "/ticket output";
        const auto directory = project.outputDirectory;
        QMap<qint64,CollaborationRequest> records;
        auto& order = records[1];
        order.number = order.revision = 1;
        order.status = "accepted";
        order.projectId = project.id;
        order.requesterId = "lead";
        order.responderId = "actor";
        order.origin = {"lead-thread","lead-turn","Complete the assigned work."};
        order.title = "Assigned work";
        order.workflow = WorkflowRules::initial("standard");
        AgentCollaborationWork turn{1,1,"execute","running","turn",{}};
        auto create = call("publish","ticket_create_file",{{"content","result"}});
        const auto name = QStringLiteral("@output/sub/result.txt");
        create.arguments["path"] = name;
        create.outputDirectory = directory;
        create.outputDriveIdentity = QStringLiteral("");
        const auto invoke = [&](const ProjectToolCall& c, bool allowed, bool expected, Stop stop = Stop::None) {
            QSemaphore held, resume;
            if (stop==Stop::Before) {
                tools.pool_.setMaxThreadCount(1);
                tools.pool_.start([&] {
                    held.release();
                    if (!resume.tryAcquire(1,10000)) qFatal("early cancellation barrier timed out");
                });
                check(held.tryAcquire(1,10000),"could not hold the replay worker");
            }
            int count = 0;
            QString result;
            tools.ScheduleTicketOutput(c,{"Owner"},project,turn,records,roster,[&](bool ok,const QString& text) {
                if (ok != expected || text.isEmpty()) {
                    const auto code = QJsonDocument::fromJson(text.toUtf8()).object()["code"].toString();
                    throw std::runtime_error(QStringLiteral("Unexpected output result call=%1 chinese=%2 expected=%3 actual=%4 code=%5")
                                             .arg(c.callId).arg(chinese).arg(expected).arg(ok).arg(code).toStdString());
                }
                if (stop==Stop::Before || (c.callId=="publish" && c.cancelled && c.cancelled->load()))
                    check(text==QStringLiteral("已取消工单输出核验。"),"cancelled recheck changed the publication verdict");
                result = text;
                ++count;
            });
            if (!allowed) check(count == 1 && tools.jobs_.isEmpty(),"unauthorized publication scheduled");
            if (stop==Stop::Before) {
                tools.Cancel(c.sessionId,c.turnId);
                resume.release();
            }
            check(tools.pool_.waitForDone(10000),"output worker did not finish");
            if (stop==Stop::After) tools.Cancel(c.sessionId,c.turnId);
            tools.Update(nullptr);
            check(count == 1,"missing output reply");
            return QJsonDocument::fromJson(result.toUtf8()).object();
        };
        const auto deny = [&](const ProjectToolCall& c) { invoke(c,false,false); };
        int replies = 0;
        execute(create,[&](bool ok,const QString&) { if (!ok) ++replies; });
        check(replies == 1 && tools.jobs_.isEmpty(),"unbound output fields granted write");
        check(!TicketFileTools::Execute(create,{"Owner"},"1",std::atomic_bool(false)).success,
              "unbound file worker accepted external path");
        for (const auto& path : QStringList{"@OUTPUT/file", "@output/../escape", "@output\\file",
                                           "@output/@output/x","@output/.env",directory + "/raw"}) {
            auto other = create;
            other.arguments["path"] = path;
            deny(other);
        }
        for (const auto& tool : QStringList{"ticket_apply_patch","ticket_read_file","ticket_read_draft","ticket_get_changes"}) {
            auto other = create;
            other.name = tool;
            deny(other);
        }
        auto forged = create;
        forged.outputDirectory += "/other";
        deny(forged);
        forged = create;
        forged.outputDriveIdentity = "//wrong/share";
        deny(forged);
        forged = create;
        forged.threadId = "other";
        deny(forged);
        forged = create;
        forged.verificationOnly = true;
        deny(forged);
        turn.kind = "review";
        deny(create);
        turn.kind = "execute";
        turn.phase = "blocked";
        deny(create);
        turn.phase = "running";
        ++order.revision;
        deny(create);
        --order.revision;
        auto stopped = create;
        stopped.callId = "early";
        stopped.cancelled = std::make_shared<std::atomic_bool>(true);
        invoke(stopped,true,false);
        check(!QFileInfo::exists(directory),"cancelled or rejected output created a directory");
        auto stage = create;
        stage.callId = "stage";
        stage.name = "ticket_stage_text";
        stage.arguments = {{"path",name},{"kind","replacement"},{"text","report\n"}};
        deny(stage);
        auto prefix = stage;
        prefix.callId = "stage-prefix";
        prefix.arguments["kind"] = "more";
        const auto first = chinese ? QStringLiteral("第一段中文内容\n").repeated(150) : QStringLiteral("first part\n");
        const auto last = chinese ? QStringLiteral("第二段中文结尾\n").repeated(150) : QStringLiteral("report\n");
        const auto combined = (first + last).toUtf8();
        prefix.arguments["text"] = first;
        const auto partial = invoke(prefix,true,true)["draft_id"].toString();
        check(partial == receiptId(prefix) && !QFileInfo::exists(directory),"unfinished draft published early");
        restart();
        auto premature = create;
        premature.callId = "premature";
        premature.arguments = {{"path",name},{"draft_id",partial}};
        check(invoke(premature,true,false)["code"]=="INCOMPLETE_DRAFT" && !QFileInfo::exists(directory),
              "unfinished draft accepted as a complete file");
        restart();
        stage.arguments["text"] = last;
        stage.arguments["previous_id"] = partial;
        stage.arguments["kind"] = "file";
        auto otherPath = stage;
        otherPath.callId = "different-path";
        otherPath.arguments["path"] = "@output/sub/other.txt";
        check(invoke(otherPath,true,false)["code"]=="INVALID_DRAFT" && !QFileInfo::exists(directory),
              "unfinished draft extended at a different path");
        const auto draft = invoke(stage,true,true)["draft_id"].toString();
        check(draft == receiptId(stage) && !QFileInfo::exists(directory),"staging wrote a file or lost its draft");
        create.arguments = {{"path",name},{"draft_id",draft}};
        auto redirected = create;
        redirected.callId = "redirected";
        redirected.outputDirectory = project.outputDirectory = directory + "-new";
        check(invoke(redirected,true,false)["code"] == "INVALID_DRAFT" && !QFileInfo::exists(project.outputDirectory),
              "staged content followed a changed output directory");
        project.outputDirectory = directory;
        const auto path = directory + "/sub/result.txt";
        restart();
        check(!QFileInfo::exists(directory),"rejected output left files in the authorized directory");
        if (chinese) {
            // Lose the completion callback after the only successful publication.
            ToolRunModule process;
            process.root_ = tools.root_;
            process.ScheduleTicketOutput(create,{"Owner"},project,turn,records,roster,
                                         [](bool,const QString&) { qFatal("unexpected callback before Update"); });
            check(process.pool_.waitForDone(10000) && process.jobs_.size()==1
                  && process.jobs_.first()->result.result().success && version(path)==hash(combined),
                  "interrupted output did not publish the authorized Chinese draft");
        }
        const auto receipt = receipts + "/" + receiptId(create) + ".json";
        if (chinese) {
            check(load(receipt)["status"]=="running","interruption did not precede the host completion");
        }
        // A late stop cannot reverse a completed write or a successful recovery check.
        const auto saved = invoke(create,true,true,Stop::After);
        check(saved["ok"] == true && saved["path"] == name && saved["output_path"] == path
              && saved["version"] == hash(combined) && version(path) == hash(combined),"invalid output receipt");
        check(!QFileInfo::exists(root+"/@output") && !QFileInfo::exists(ledger),"output changed source workspace");
        const auto before = version(receipt);
        restart();
        auto preCancelled = create;
        preCancelled.cancelled = std::make_shared<std::atomic_bool>(true);
        invoke(preCancelled,true,false);
        check(version(receipt)==before && version(path)==hash(combined),"pre-cancelled recheck changed the publication");
        invoke(create,true,false,Stop::Before);
        check(version(receipt)==before && load(receipt)["status"]=="completed" && version(path)==hash(combined),
              "cancelled recheck lost the existing publication");
        restart();
        check(invoke(create,true,true) == saved && version(receipt) == before,"lost output on replay");
        check(QDir(directory+"/sub").entryList(QDir::Files|QDir::Hidden)==QStringList{"result.txt"}
              && version(path)==hash(combined),"replay duplicated or changed the published draft");
        project.outputDirectory = directory + "-revoked";
        deny(create);
        project.outputDirectory = directory;
        auto collision = create;
        collision.callId = "other-create";
        collision.arguments = {{"path",name},{"content","replacement"}};
        check(invoke(collision,true,false)["code"] == "ALREADY_EXISTS" && version(path) == hash(combined),
              "existing output overwritten");
        writeFile(path,"external change");
        check(invoke(create,true,false)["code"] == "OUTPUT_CHANGED" && version(path) == hash("external change")
              && version(receipt) == before,"stale replay changed publication or its receipt");

        // Lose the host between atomic publication and Update. A workspace
        // restricted to Owner must still recover its distinct @output grant.
        const auto deep = (QString(110,'d') + '/').repeated(4);
        auto lost = create;
        lost.callId = "lost";
        lost.arguments = {{"path","@output/" + deep + "out.txt"},{"content","published"}};
        restart();
        {
            ToolRunModule process;
            process.root_ = tools.root_;
            process.ScheduleTicketOutput(lost,{"Owner"},project,turn,records,roster,
                                         [](bool,const QString&) { qFatal("unexpected callback before Update"); });
            check(process.pool_.waitForDone(10000) && process.jobs_.size() == 1
                  && process.jobs_.first()->result.result().success,"lost external publication");
        }
        const auto recovered = invoke(lost,true,true);
        const auto row = load(receipts + "/" + receiptId(lost) + ".json");
        check(row["status"] == "completed" && row["summary"].toString().size() > 1000 && row["summary"] == row["output"]
              && output(row) == recovered && recovered["version"] == hash("published")
              && recovered["output_path"] == directory + "/" + deep + "out.txt","truncated or missing external proof");
        auto changed = row;
        changed["summary"] = QStringLiteral("{}");
        save(receipts + "/" + receiptId(lost) + ".json",changed);
        restart();
        invoke(lost,false,false);
    }

    void failedInitialIndex(bool cold) {
        const auto c = patch("not-admitted","old","updated");
        const auto manifest=ticket+"/receipts-1.json", original=receipts+"/"+receiptId(c)+".json";
        QString error;
        check(tools.PrepareReceipts("demo","actor",1,1,error),"cannot create initial index");
        check(QFile::rename(manifest,manifest+".saved") && QDir().mkdir(manifest),"cannot block initial index");
        int replies=0;
        execute(c,[&](bool ok,const QString& why){ if (!ok && !why.isEmpty()) ++replies; });
        check(replies==1 && tools.jobs_.isEmpty() && version(target)==hash("old") &&
              !QFileInfo::exists(ledger),"initial index failure admitted a write");
        check(QDir().rmdir(manifest) && QFile::rename(manifest+".saved",manifest),"cannot restore initial index");
        if (cold) restart();
        check(tools.PrepareReceipts("demo","actor",1,1,error),"index remains unavailable after initial failure");
        const auto refs=load(manifest)["items"].toArray();
        if (QFileInfo::exists(original)) {
            check(load(original)["status"]=="failed" && refs.size()==1 &&
                  refs.first().toObject()["id"]==receiptId(c) && refs.first().toObject()["sha256"]==version(original),
                  "initial admission failure recovered as a running or unknown action");
        } else check(refs.isEmpty(),"index referenced a nonexistent intent");
        for (const auto& record : tools.Records(c.sessionId))
            check(record.status=="failed","unexecuted action blocks later work");
        auto retry=patch("explicit-retry","old","updated");
        retry.turnId="next-turn";
        check(run(retry)["status"]=="completed" && version(target)==hash("updated"),
              "new turn could not retry a rejected edit");
    }

    void failedTerminalIndex() {
        const auto c = patch("index-unavailable","old","updated");
        const auto manifest = ticket+"/receipts-1.json", original = receipts+"/"+receiptId(c)+".json";
        int replies = 0;
        QString result;
        execute(c,[&](bool ok,const QString& text){
            check(ok,"index-only failure overturned a completed write");
            result = text;
            ++replies;
        });
        check(tools.pool_.waitForDone(10000) && replies==0 && version(target)==hash("updated") &&
              load(original)["status"]=="running","worker failed before index fault injection");
        check(QFile::rename(manifest,manifest+".saved") && QDir().mkdir(manifest),"cannot block terminal index");
        tools.Update(nullptr);
        const auto row = load(original);
        const auto terminal = version(original);
        check(replies==1 && row["status"]=="completed" && row["output"]==result &&
              output(row)["version"]==hash("updated") && QFileInfo(manifest).isDir(),
              "terminal original or corresponding callback lost with index failure");
        check(QDir().rmdir(manifest) && QFile::rename(manifest+".saved",manifest),"cannot unblock index");
        const auto stale = load(manifest)["items"].toArray();
        check(stale.size()==1 && stale.first().toObject()["sha256"]!=terminal,"index failure not reproduced");
        restartAndReplay(c,row);
        QString error;
        check(tools.PrepareReceipts("demo","actor",1,1,error),"terminal index repair failed");
        const auto refs = load(manifest)["items"].toArray();
        check(refs.size()==1 && refs.first().toObject()["id"]==receiptId(c) &&
              refs.first().toObject()["sha256"]==terminal && version(original)==terminal &&
              version(target)==hash("updated"),"repair changed the write or failed to restore the original digest");
    }

    void verifyReadOnlyBoundary() {
        QString error;
        check(tools.PrepareReceipts("demo","actor",1,1,error),"cannot initialize receipt manifest");
        const auto manifest=ticket+"/receipts-1.json";
        const auto empty=load(manifest);
        check(empty["version"]==1 && empty["number"]==1 && empty["revision"]==1 && empty["project"]=="demo" &&
              empty["session"]=="actor" && empty["workspaceId"]==load(ticket+"/identity.json")["workspaceId"] &&
              empty["items"].isArray() && empty["items"].toArray().isEmpty(),"wrong initial receipt manifest");
        const auto deny=[&](ProjectToolCall c) {
            c.verificationOnly=true;
            int rejected=0;
            execute(c,[&](bool ok,const QString& why){ if (!ok && !why.isEmpty()) ++rejected; });
            check(rejected==1 && tools.jobs_.isEmpty(),"restricted operation reached the worker");
        };
        deny(patch("edit","old","new"));
        deny(call("create","ticket_create_file",{{"content","blocked"}}));
        deny(call("stage","ticket_stage_text",{{"text","blocked"}}));
        for (const QString mode : {"default","plugin"}) {
            auto c=call(mode,"ticket_build",{});
            c.arguments={{"mode",mode},{"system","go"},{"cwd","Owner"}};
            deny(c);
        }
        for (const QString name : {"run_project_command","edit_file","create_file","export_command"}) {
            ProjectToolCall c{"actor","thread","turn",name,root,name,{{"path",rel},{"content","blocked"}}};
            c.outputDirectory=temp.filePath("result");
            deny(c);
        }
        auto read=call("allowed","ticket_read_file",{});
        read.verificationOnly=true;
        check(run(read)["status"]=="completed" && version(target)==hash("old") &&
              !QFileInfo::exists(ledger),"restricted read or disk protection failed");
        const auto id=receiptId(read);
        const auto items=load(manifest)["items"].toArray();
        check(items.size()==1 && items.first().toObject()["id"]==id &&
              items.first().toObject()["sha256"]==version(receipts+"/"+id+".json"),"wrong receipt reference");
        check(QFile::remove(manifest),"remove generated receipt index");
        restart();
        check(tools.PrepareReceipts("demo","actor",1,1,error) && load(manifest)["items"].toArray()==items,
              "cold recovery failed to regenerate the receipt index");
        auto other=read;
        other.callId="missing-input";
        other.arguments["path"]="Owner/missing.txt";
        check(run(other)["status"]=="failed" && load(manifest)["items"].toArray().size()==2,
              "failed receipt missing from the same revision");
        const auto digest=version(manifest);
        for (const auto& removed : {receiptId(other),id}) {
            check(QFile::remove(receipts+"/"+removed+".json"),"cannot simulate missing receipt");
            restart();
            error.clear();
            check(!tools.PrepareReceipts("demo","actor",1,1,error) && !error.isEmpty() && version(manifest)==digest,
                  "cold recovery replaced a previously published index after losing receipt originals");
        }
    }

    void unblockPublication(const ProjectToolCall& call, bool cancel) {
        if (cancel) tools.Cancel(call.sessionId,call.turnId);
        resumeWrite.release();
    }

    void collectCommand() {
        check(tools.pool_.waitForDone(30000),"command did not finish or stop");
        tools.Update(nullptr);
    }

    QJsonObject command(const QString& id, const QString& outputDirectory, const QString& path,
                        const QString& script, const QString& expectedError = {},
                        const QJsonValue& inputs = QJsonValue(QJsonValue::Undefined)) {
        ProjectToolCall c{"actor","thread","turn",id,root,"export_command",{{"path",path},{"command",script}}};
        if (!inputs.isUndefined()) c.arguments["inputs"] = inputs;
        c.outputDirectory = outputDirectory;
        c.scratchDirectory = outputDirectory.isEmpty() ? root + "/Output" : outputDirectory;
        c.scratchDriveIdentity = QStringLiteral("");
        c.scratchDataDirectory = QFileInfo(root).absolutePath();
        const bool cancel = expectedError == "CANCELLED";
        int replies = 0;
        bool success = false;
        QString result;
        tools.Execute(c,[&](bool ok,const QString& text) { ++replies; success = ok; result = text; });
        if (cancel) tools.Cancel(c.sessionId,c.turnId);
        check(tools.pool_.waitForDone(120000),"export worker timeout");
        tools.Update(nullptr);
        const auto body = QJsonDocument::fromJson(result.toUtf8()).object();
        if (replies != 1 || success != expectedError.isEmpty() || body["ok"] != success ||
            (!success && body["code"] != expectedError)) {
            qCritical().noquote() << id << "replies" << replies << "success" << success << result.left(800);
            throw std::runtime_error("unexpected export_command response");
        }
        if (success || cancel) {
            const auto row = load(receipts+"/"+receiptId(c)+".json");
            check(row["status"] == (cancel ? "cancelled" : "completed") && row["output"] == result &&
                  row["outputDirectory"] == outputDirectory,
                  "export callback disagreed with durable receipt");
        }
        if (success) {
            const auto saved = outputDirectory + "/" + path.section('/',1);
            check(body["path"] == path && body["output_path"] == saved &&
                  body["exit_code"].toInt(-1) == 0 && body["bytes"].toInteger() == QFileInfo(saved).size() &&
                  body["version"] == version(saved), "export receipt disagreed with the published file");
        }
        qInfo().noquote() << id << (success ? QString::number(body["bytes"].toInteger()) + " bytes" : expectedError);
        return body;
    }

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
        if (result.success != published) qWarning().noquote() << c.name << c.callId << result.text;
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
QString shellPath(QString path) {
#ifdef Q_OS_WIN
    // Use the actual WSL mapping for our own marker, including non-default drive mounts.
    QProcess wsl;
    auto env = QProcessEnvironment::systemEnvironment();
    env.insert("WSL_UTF8","1");
    wsl.setProcessEnvironment(env);
    wsl.start(QDir(qEnvironmentVariable("SystemRoot")).filePath("System32/wsl.exe"),
              {"--cd","/","--exec","/usr/bin/wslpath","-a","-u",QDir::toNativeSeparators(path)});
    check(wsl.waitForFinished(15000) && wsl.exitStatus()==QProcess::NormalExit && wsl.exitCode()==0,
          "cannot convert fixture path through WSL");
    path = QString::fromUtf8(wsl.readAllStandardOutput()).trimmed();
#endif
    check(path.startsWith('/') && !path.contains('\n'),"invalid guest path");
    return "'" + path.replace("'","'\\''") + "'";
}

void projectCommand() {
    TicketWriteFixture f;
    const QString base = QFileInfo(f.root).absolutePath();
    const QString marker = base + "/untouched";
    writeFile(marker,"keep");
    const auto run = [&](QString id, QString command, QString expected, QString cwd = "Owner", bool cancel = false) {
        ProjectToolCall call{"actor","thread","turn",id,f.root,"run_project_command",
                             {{"cwd",cwd},{"command",command}}};
        call.scratchDirectory = base + QStringLiteral("/外部 输出");
        call.scratchDriveIdentity = QStringLiteral("");
        call.scratchDataDirectory = base;
        call.cancelled = std::make_shared<std::atomic_bool>(false);
        QString reply;
        int count = 0;
        f.execute(call,[&](bool, const QString& text) { reply=text; ++count; });
        if (cancel) {
            QThread::msleep(1500);
            call.cancelled->store(true);
        }
        f.collectCommand();
        const auto row = load(f.receipts+"/"+f.receiptId(call)+".json");
        if (row["status"] != expected) qWarning() << id << row["status"] << reply;
        check(count == 1 && row["status"] == expected && row["output"] == reply,"command outcome not preserved");
        check(version(marker)==hash("keep") && version(f.target)==hash("old") &&
              !QFileInfo::exists(f.root+"/Owner/run-test") && !QFileInfo::exists(base+"/ExportedFBX_animtest"),
              "a subprocess wrote outside its private copy");
        return reply;
    };
    // Exercise the real isolation launch before asking WSL for the fixture's guest path.
    check(run("nonzero","touch /tmp/failed; exit 21","failed").contains("21"),"lost process exit code");
    const auto script = QStringLiteral(
        "set -eu\n"
        "test ! -e /tmp/failed\n"
        "test \"$(cat example.txt)\" = old\n"
        "test \"$TEMP:$TMP:$TMPDIR:$AGENTAPP_SCRATCH\" = /tmp:/tmp:/tmp:/tmp\n"
        "mkdir run-test\n"
        "/bin/sh -ec 'echo trial > example.txt; echo child > \"$TMP/child.tmp\"; touch run-test/file'\n"
        "if mkdir %1/ExportedFBX_animtest || printf overwritten > %1/untouched; then exit 82; fi\n"
        "test -f run-test/file; cat \"$TEMP/child.tmp\"; echo managed-ok\n")
        .arg(shellPath(base));
    check(run("parent",script,"completed").contains("managed-ok"),"missing command output");
    run("cancel","touch /tmp/stopped; /bin/sh -c 'sleep 60' & wait","cancelled","Owner",true);
    run("next","test ! -e run-test && test ! -e /tmp/child.tmp && test ! -e /tmp/failed && test ! -e /tmp/stopped","completed");
    run("outside","echo invalid","failed","../");
    const auto bucket = base + QStringLiteral("/外部 输出/.agentapp-scratch");
    check(QDir().rmdir(bucket),"command did not use and release its selected output");
    writeFile(bucket,"keep");
    run("invalid-scratch","printf must-not-run","failed");
    check(version(bucket)==hash("keep") && !QFileInfo::exists(f.root+"/Output"),"fell back to an untrusted scratch");
    qInfo("Verified project scratch, child writes, exit, cancellation, fresh state and scope");
}

void exportInputs() {
    TicketWriteFixture f;
    const auto base = QFileInfo(f.root).absolutePath();
    const auto out = base + "/selected";
    const auto rejected = [&](QString id, const QJsonValue& inputs, QString reason) {
        f.command(id,out,"@output/denied.txt","printf must-not-run",reason,inputs);
        check(!QFileInfo::exists(out+"/denied.txt"),"invalid inputs published a file");
    };
    f.command("no-inputs",out,"@output/no-inputs.txt","test ! -e Owner && printf empty",{},QJsonArray{});
    f.command("all-inputs",out,"@output/all.txt","cat Owner/example.txt",{},QJsonArray{"."});
    check(version(out+"/all.txt") == hash("old"),"explicit complete view omitted source");
    rejected("wrong-type","Owner/example.txt","INVALID_ARGUMENT");
    rejected("wrong-member",QJsonArray{42},"INVALID_ARGUMENT");
    rejected("mixed",QJsonArray{".",f.rel},"INVALID_ARGUMENT");
    QJsonArray many;
    for (int i=0; i<65; ++i) many.append(QString::number(i));
    rejected("many",many,"INVALID_ARGUMENT");
    rejected("escape-input",QJsonArray{"../outside"},"OUT_OF_SCOPE");
    rejected("reserved-input",QJsonArray{"@output/x.txt"},"OUT_OF_SCOPE");
    rejected("directory-input",QJsonArray{"Owner"},"OUT_OF_SCOPE");
    writeFile(f.root+"/.env","private");
    rejected("protected-input",QJsonArray{".env"},"OUT_OF_SCOPE");
    const auto external = base+"/outside";
    writeFile(external,"keep");
    std::error_code err;
    const auto link = QFile(f.root+"/alias").filesystemFileName();
    std::filesystem::create_hard_link(QFile(external).filesystemFileName(),link,err);
    check(!err,"create hard link");
    rejected("hard-link",QJsonArray{"alias"},"OUT_OF_SCOPE");
    check(std::filesystem::remove(link),"remove fixture hard link");
    std::filesystem::create_symlink(QFile(external).filesystemFileName(),link,err);
    if (!err) { // Windows may disallow creating a symlink for an ordinary process.
        rejected("symbolic-link",QJsonArray{"alias"},"OUT_OF_SCOPE");
        check(std::filesystem::remove(link),"remove fixture symlink");
    }
    check(version(external)==hash("keep"),"outside marker changed");

    // No workload bytes are needed to exercise the automatic copy limit.
    QFile large(f.root+"/huge.bin");
    check(large.open(QIODevice::NewOnly|QIODevice::WriteOnly),"large file fixture");
#ifdef Q_OS_WIN
    DWORD returned = 0;
    check(DeviceIoControl(reinterpret_cast<HANDLE>(_get_osfhandle(large.handle())), FSCTL_SET_SPARSE,
                          nullptr, 0, nullptr, 0, &returned, nullptr),"enable sparse test file");
#endif
    check(large.resize(512LL*1024*1024),"resize sparse file");
    large.close();
#ifdef Q_OS_WIN
    {
        const auto systemRoot = qgetenv("SystemRoot");
        const auto restore = qScopeGuard([&] { qputenv("SystemRoot",systemRoot); });
        qputenv("SystemRoot",base.toUtf8());
        const auto failed = f.command("early-failure",out,"@output/denied.txt","printf PRIVATE_COMMAND",
                                      "ISOLATION_UNAVAILABLE");
        const auto json = QJsonDocument(failed).toJson();
        check(failed["stage"]=="prepare" && !failed["detail_code"].toString().isEmpty() &&
              !json.contains("PRIVATE_COMMAND") && !json.contains(base.toUtf8()) && !failed.contains("stderr"),
              "missing supervisor diagnostics or exposed private details");
    }
#endif
    const auto tooLarge = f.command("bounded",out,"@output/denied.txt","printf must-not-run","WORKSPACE_TOO_LARGE");
    check(tooLarge["message"].toString().contains("inputs") && !QFileInfo::exists(out+"/denied.txt"),
          "missing actionable large workspace hint");
    f.command("subset",out,"@output/subset.txt","test ! -e huge.bin && cat Owner/example.txt",{},QJsonArray{f.rel});
    check(version(out+"/subset.txt")==hash("old") && large.remove(),"subset view missing requested source");
    writeFile(f.root+"/.gitignore","private.txt\n");
    writeFile(f.root+"/private.txt","ignored");
    check(QProcess::execute("git",{"init","--quiet",f.root})==0,"fixture git init");
    rejected("ignored-input",QJsonArray{"private.txt"},"OUT_OF_SCOPE");
    f.command("git-input",out,"@output/git.txt","cat Owner/example.txt",{},QJsonArray{f.rel});
    check(version(out+"/git.txt")==hash("old"),"Git filtered an authorized source file");
}

#ifdef Q_OS_MACOS
void writerGuards() {
    QTemporaryDir dir;
    const auto data = QFileInfo(dir.path()).canonicalFilePath();
    QString reason;
    const auto gate=ManagedProcess::guardPath(data,"codex");
    {
        ManagedProcess::Writer writer;
        auto& p=writer.process();
        bool cleared=false;
        QObject::connect(&p,&QProcess::errorOccurred,&p,[&](auto e){
            if (e==QProcess::FailedToStart) cleared=ManagedProcess::finish(p,"codex",1000);
        });
        check(ManagedProcess::prepareWriter(p,data,"codex"),"reserve failed exec");
        p.start(data+"/missing",QStringList{});
        p.waitForFinished(3000);
        check(cleared && !QFileInfo::exists(gate) && ManagedProcess::prepareWriter(p,data,"codex")
              && ManagedProcess::stop(p,1000),"failed exec did not release the writer");
    }
    writeFile(gate+".prepare","partial");
    check(ManagedProcess::recoverWriters(data,reason) && !QFileInfo::exists(gate+".prepare"),"lost pre-reservation");
    for (const auto& damage : {QByteArray("partial"),ManagedProcess::bootId()+QByteArray(sizeof(pid_t),0)}) {
        writeFile(gate,damage);
        check(!ManagedProcess::recoverWriters(data,reason) && version(gate)==hash(damage),"damaged writer discarded");
        check(QFile::remove(gate),"remove fixture damage");
    }
    for (bool inherit : {false,true}) {
        int pipefd[2];
        check(::pipe(pipefd)==0,"fork barrier");
        pid_t pid=0;
        {
            ManagedProcess::Writer holder;
            check(ManagedProcess::prepareWriter(holder.process(),data,"codex") &&
                  !ManagedProcess::recoverWriters(data,reason),"lost live reservation");
            if (inherit) {
                pid=::fork();
                if (pid==0) {
                    ::close(pipefd[1]);
                    char token;
                    ::read(pipefd[0],&token,1);
                    ::_exit(0);
                }
                check(pid>0,"fork");
            }
        } // Parent lost before start or while its child still owns the reservation.
        ::close(pipefd[0]);
        const bool inherited=inherit && !ManagedProcess::recoverWriters(data,reason);
        ::close(pipefd[1]);
        if (inherit) {
            int status;
            check(::waitpid(pid,&status,0)==pid && WIFEXITED(status) && inherited,"forked child lost reservation");
        }
        check(ManagedProcess::recoverWriters(data,reason) && !QFileInfo::exists(gate),"abandoned reservation blocked recovery");
    }
    qInfo("Verified interrupted preparation, pre-start, inherited fork lock and damaged records");
    for (const auto& stage : {QStringLiteral("codex"),QStringLiteral("relay")}) {
        ManagedProcess::Writer writer;
        auto& process=writer.process();
        check(ManagedProcess::prepareWriter(process,data,stage),"writer reservation failed");
        process.start("/bin/sleep",{"30"});
        check(process.waitForStarted(),"writer start");
        check(!ManagedProcess::recoverWriters(data,reason) && reason.contains(stage) &&
              process.state()==QProcess::Running,"active writer was not protected");
        // Zero time cannot prove two complete scans. Keep the guard even
        // after the leader exits, until separate passive recovery succeeds.
        check(!ManagedProcess::finish(process,stage,0),"unconfirmed stop accepted");
        check(!ManagedProcess::prepareWriter(process,data,stage),"unconfirmed writer reused");
        check(process.state()==QProcess::NotRunning || process.waitForFinished(3000),"writer survived");
        check(QFileInfo::exists(ManagedProcess::guardPath(data,stage)) &&
              ManagedProcess::recoverWriters(data,reason) &&
              !ManagedProcess::prepareWriter(process,data,stage),"recovery or sticky shutdown failed");
        ManagedProcess::Writer next;
        check(ManagedProcess::prepareWriter(next.process(),data,stage),"writer reservation after recovery");
        next.process().start("/bin/sleep",{"30"});
        check(next.process().waitForStarted() && ManagedProcess::finish(next.process(),stage,2000)
              && !QFileInfo::exists(ManagedProcess::guardPath(data,stage)),"normal writer leaked guard");
    }
    qInfo("Verified writer ownership, bounded stop and passive recovery");
}

void buildViews() {
    TicketWriteFixture f;
    check(QDir().mkpath(f.root+"/Owner/empty") && QDir().mkpath(f.root+"/Vacant"),"empty project dirs");
    check(QDir().mkpath(f.root+"/node_modules/lib"),"ignored directory");
    writeFile(f.root+"/node_modules/lib/a.js","ignored");
    writeFile(f.root+"/.env","ignored");
    writeFile(f.root+"/Owner/test.PEM","ignored");
    const auto file=f.root+"/Owner/CMakeLists.txt";
    writeFile(file,R"cmake(cmake_minimum_required(VERSION 3.12)
project(Isolated NONE)
if(IS_DIRECTORY "empty" OR IS_DIRECTORY "../Vacant" OR EXISTS "../.env" OR EXISTS "test.PEM" OR EXISTS "../node_modules")
  message(FATAL_ERROR "extra input leaked")
endif()
enable_testing()
add_test(NAME current COMMAND /bin/true)
)cmake");
    auto id=load(f.ticket+"/identity.json");
    QJsonValue candidate;
    for (bool verify : {false,true}) {
        QStringList scope=verify ? QStringList{"Vacant"} : QStringList{"Owner"};
        id["writableDirectories"]=QJsonArray::fromStringList(scope);
        save(f.ticket+"/identity.json",id);
        auto c=f.call(verify ? "verify" : "develop","ticket_build",{});
        c.verificationOnly=verify;
        c.arguments={{"system","cmake"},{"cwd","Owner"},{"mode","test"}};
        int replies=0;
        QString response;
        static_cast<IIsolatedCommand&>(f.tools).ExecuteIsolated(c,scope,"1",[&](bool ok,const QString& out){
            if (!ok) qWarning().noquote()<<out.left(900);
            response=out;
            if (ok) ++replies;
        });
        f.collectCommand();
        check(replies==1,"empty directory changed the observed build inputs");
        const auto proof=load(TicketBuildEvidence::path(f.ticket,1));
        const auto inputs=proof["files"].toObject();
        const auto body=QJsonDocument::fromJson(response.toUtf8()).object();
        QString error;
        check(inputs.size()==2 && body["candidate_version"]==BuildCandidate::version(inputs)
            && proof["candidate"]==body["candidate_version"] && body["source_read_only"]==true &&
            TicketBuildEvidence::verifyInputs(f.root,true,inputs,error),"build and signoff inputs differ");
        if (verify) check(candidate==proof["candidate"],"role changed candidate");
        candidate=proof["candidate"];
    }
    const auto inputs=load(TicketBuildEvidence::path(f.ticket,1))["files"].toObject();
    QString error;
    writeFile(f.root+"/.env","ignored change");
    check(TicketBuildEvidence::verifyInputs(f.root,true,inputs,error),"excluded file invalidated candidate");
    writeFile(f.root+"/Owner/new.cpp","new source");
    check(!TicketBuildEvidence::verifyInputs(f.root,true,inputs,error),"new source retained stale candidate");
    qInfo()<<"Verified filtered and empty-directory independence, new source and live input witness"<<candidate;
}
#endif

#if defined(Q_OS_MACOS) || defined(Q_OS_WIN)
ProjectToolCall isolationTest(TicketWriteFixture& f,QString id,QString turn="turn",QString cwd="Owner") {
    auto c=f.call(id,"ticket_build",{});
    c.turnId=turn;
    c.verificationOnly=true;
    c.arguments={{"system","cmake"},{"mode","test"},{"cwd",cwd}};
    return c;
}

void interruptedBuild() {
    TicketWriteFixture f;
    const auto base=QFileInfo(f.root).absolutePath();
    const auto prior=isolationTest(f,"prior");
    const auto path=f.receipts+"/"+f.receiptId(prior)+".json";
    const auto pending=TicketBuildEvidence::barrierPath(f.ticket,1);
    check(QDir().mkpath(f.root+"/Owner/Other"),"other test directory");
    const QByteArray project="cmake_minimum_required(VERSION 3.12)\nproject(Work NONE)\nenable_testing()\n";
    writeFile(f.root+"/Owner/CMakeLists.txt",project+"message(STATUS \"ACTUAL_BUILD\")\nadd_test(NAME goal COMMAND /bin/sleep 4)\n");
    writeFile(f.root+"/Owner/Other/CMakeLists.txt",project+"add_test(NAME other COMMAND /bin/true)\n");
    QProcess owner;
    owner.setProcessChannelMode(QProcess::ForwardedChannels);
    owner.start(QCoreApplication::applicationFilePath(),{"--interrupted-owner",base});
    check(owner.waitForStarted(),"cannot start isolated worker");
    QDeadlineTimer deadline(45000);
    while (!QFileInfo::exists(pending) && !deadline.hasExpired() && !owner.waitForFinished(20)) {}
    const auto before=load(path);
    const auto lease=before["processLease"].toObject();
    const auto name=lease["name"].toString();
    check(before["status"]=="running" && name.size()==32 && QFileInfo::exists(pending),"process did not reserve");
    const auto staging=prior.scratchDirectory+"/.agentapp-scratch/"+name;
#ifdef Q_OS_MACOS
    const auto exchange=CommandScratch::exchangeTarget().directory+"/.agentapp-scratch/"+name;
#else
    const auto proof=staging+"/process.retired";
    const auto retired=[&] {
        return IsolatedCommand::guestRetired(lease,CommandScratch::retirementWitness(
            {prior.scratchDirectory,prior.scratchDriveIdentity,base},name));
    };
    check(TicketBuildEvidence::digest(lease["guest"].toString()) && lease["launcher"].toInteger()>0 &&
          lease["created"].toString().toULongLong()>0,"missing WSL instance or launcher identity");
#endif
    QFile held(staging+".lease");
    check(held.open(QIODevice::ReadOnly),"worker lease");
    bool started=false;
    while (!deadline.hasExpired() && !owner.waitForFinished(20)) {
#ifdef Q_OS_MACOS
        QFile out(exchange+"/exchange/out");
        if (out.open(QIODevice::ReadOnly) && out.readAll().contains("ACTUAL_BUILD")) { started=true; break; }
#else
        if (QFileInfo::exists(base+"/observed")) { started=true; break; }
#endif
    }
    check(started,"crash did not follow actual guest execution");
#ifdef Q_OS_WIN
    check(!IsolatedCommand::launcherRetired(lease) && !retired(),
          "active WSL build was reported retired");
#endif
    owner.kill();
#ifdef Q_OS_WIN
    OVERLAPPED range{};
    check(owner.waitForFinished(3000) && LockFileEx(reinterpret_cast<HANDLE>(_get_osfhandle(held.handle())),
          LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,0,1,0,&range),"failed to seize interrupted worker lease");
#else
    check(owner.waitForFinished(3000) && ::flock(held.handle(),LOCK_EX|LOCK_NB)==0,"failed to interrupt tool owner");
#endif
    auto& runner=static_cast<IIsolatedCommand&>(f.tools);
    QString error;
    auto prepare=[&]{return runner.PrepareReceipts("demo","actor",1,1,error);};
    const auto barrier=version(pending);
#ifdef Q_OS_WIN
    QDeadlineTimer retirement(15000);
    while ((!retired() || !IsolatedCommand::launcherRetired(lease))
           && !retirement.hasExpired()) QThread::msleep(50);
    check(retired() && IsolatedCommand::launcherRetired(lease),
          "WSL launcher or guest tree retirement unconfirmed after owner loss");
    {
        const auto locked=stateReader(path,false);
        const auto unlock=qScopeGuard([&] { CloseHandle(locked); });
        check(!prepare() && load(path)==before && QFileInfo::exists(staging),
              "locked original retired without a durable witness");
    }
    check(QFile::rename(proof,proof+".held"),"hold supervisor witness");
    held.close();
    CommandScratch::recoverRegistered(base);
    check(!prepare() && QFileInfo::exists(staging) && load(path)==before,
          "missing guest proof admitted execution or allowed a sweep to consume the lease");
    writeFile(proof,QByteArray(32,'x'));
    check(!prepare() && QFileInfo::exists(staging) && load(path)==before,"unrelated guest proof was trusted");
    check(QFile::remove(proof) && QFile::rename(proof+".held",proof),"restore supervisor witness");
    check(held.open(QIODevice::ReadOnly) && LockFileEx(reinterpret_cast<HANDLE>(_get_osfhandle(held.handle())),
          LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,0,1,0,&range),"hold recovered lease");
#endif
    check(!prepare() && load(path)["status"]=="unknown" && version(pending)==barrier,"live lease did not block");
    const auto blocked=isolationTest(f,"blocked","next");
    int rejected=0;
    f.execute(blocked,[&](bool ok,const QString& result){
        if (!ok && QJsonDocument::fromJson(result.toUtf8()).object()["code"]=="PROCESS_UNCONFIRMED" &&
            runner.ProcessEvidence(blocked)["started"]==false) ++rejected;
    });
    check(rejected==1 && !QFileInfo::exists(f.receipts+"/"+f.receiptId(blocked)+".json") &&
          version(pending)==barrier,"blocked admission lost unstarted evidence or created an intent");
    const auto original=load(path);
    auto changed=original;
    changed["ticketRevision"]=2;
    save(path,changed);
    const auto modified=version(path);
    held.close();
    check(!prepare() && error.contains("原始回执") && version(path)==modified,"replaced revision was overwritten");
    save(path,original);
    QDeadlineTimer wait(15000);
    while (!prepare() && !wait.hasExpired()) QThread::msleep(50);
    const auto settled=load(path);
    check(error.isEmpty() && settled["status"]=="cancelled" && settled["processSettled"]==true
          && output(settled)["code"]=="PROCESS_INTERRUPTED" && settled["processAction"]==before["processAction"]
          && settled["processCandidate"]==before["processCandidate"] && version(pending)==barrier,
          "owner loss did not yield an explicit, verifiable interruption");
    check(!QFileInfo::exists(staging) && !QFileInfo::exists(staging+".lease") &&
          !QFileInfo::exists(base+"/command-scratch/"+name+".json") && settled["processLease"]==lease,
          "settlement preceded lease cleanup");
#ifdef Q_OS_MACOS
    check(!QFileInfo::exists(exchange) && !QFileInfo::exists(exchange+".lease"),"exchange not retired");
#else
    check(!QFileInfo::exists(proof) && IsolatedCommand::guestRetired(lease,settled["processRetirement"].toString()),
          "WSL proof not captured before cleanup");
#endif
    f.restartAndReplay(prior,settled);
    const auto digest=version(path);
    auto run=[&](const ProjectToolCall& call) {
        int replies=0;
        f.execute(call,[&](bool,const QString&){ ++replies; });
        f.collectCommand();
        check(replies==1,"retry callback");
        return load(f.receipts+"/"+f.receiptId(call)+".json");
    };
    auto duplicate=run(isolationTest(f,"duplicate"));
    check(duplicate["started"]==false && output(duplicate)["code"]=="DUPLICATE_ACTION","old operation replayed");
    auto other=run(isolationTest(f,"other","next","Owner/Other"));
    check(other["status"]=="completed" && version(pending)==barrier,"unrelated verification altered prior target");
#ifdef Q_OS_WIN
    const auto noScratch=[&] {
        for (const auto& directory : {base+"/command-scratch",prior.scratchDirectory+"/.agentapp-scratch"})
            check(QFileInfo(directory).isDir() && QDir(directory).isEmpty(QDir::AllEntries | QDir::Hidden |
                  QDir::System | QDir::NoDotAndDotDot),"abandoned lease or guest witness");
    };
    for (bool afterGrant : {false,true}) {
        auto stop=isolationTest(f,afterGrant ? "post-grant" : "pre-grant","cancel");
        stop.cancelled=std::make_shared<std::atomic_bool>(false);
        static std::shared_ptr<std::atomic_bool> cancelled;
        cancelled=stop.cancelled;
        IsolatedCommand::beforeGrant=afterGrant ? +[](QProcess& process) {
            QObject::connect(&process,&QProcess::readyReadStandardOutput,&process,[] { cancelled->store(true); });
        } : +[](QProcess&) { cancelled->store(true); };
        const auto reset=qScopeGuard([] { IsolatedCommand::beforeGrant=nullptr; cancelled.reset(); });
        const auto cancelledRow=run(stop);
        check(cancelled->load() && cancelledRow["status"]=="cancelled" &&
              cancelledRow.contains("processAction")==afterGrant && (afterGrant || version(pending)==barrier),
              "cancellation crossed the execution grant");
        noScratch();
    }
#endif
    writeFile(f.target,"changed candidate");
    auto retry=run(isolationTest(f,"retry","next"));
    check(retry["status"]=="completed" && output(retry)["reused"]==false &&
          retry["processCandidate"]!=before["processCandidate"] && version(path)==digest &&
          TicketBuildEvidence::settled(f.ticket,1,error),"fresh verification did not settle the target");
    IsolatedCommand::commandSeconds=1;
    const auto restore=qScopeGuard([]{IsolatedCommand::commandSeconds=180;});
    const auto timeout=run(isolationTest(f,"timeout","last"));
    const auto body=output(timeout);
    check(timeout["status"]=="failed" && body["code"]=="TIMEOUT" && body["exit_code"]==124 &&
          body["candidate_version"]==retry["processCandidate"] && body["candidate_version"]==timeout["processCandidate"]
          && body["system"]=="cmake" && body["mode"]=="test" && body["cwd"]=="Owner" &&
          !TicketBuildEvidence::settled(f.ticket,1,error),"timeout lost target, pending or candidate");
#ifdef Q_OS_WIN
    noScratch();
#endif
    qInfo("Verified owner crash, live lease refusal, modified revision refusal, no replay, fresh candidate and timeout evidence");
}
#endif

#ifdef Q_OS_MACOS
void exportBoundaries() {
    TicketWriteFixture f;
    const auto out = QFileInfo(f.root).absolutePath()+"/reports";
    check(QFile::remove(f.target),"empty workspace for the exact aggregate boundary");
    const QList<QJsonValue> choices{QJsonValue(QJsonValue::Undefined),QJsonArray{"huge.bin"},QJsonArray{"."}};
    QFile file(f.root+"/huge.bin");
    for (int size : {513,511,512}) {
        check(file.open(QIODevice::WriteOnly) && file.resize(size * 1024LL * 1024),"sparse input");
        file.close();
        for (int i=0; i<choices.size(); ++i) {
            const auto id = QString("boundary-%1-%2").arg(size).arg(i);
            const auto name = "/"+id+".txt";
            const auto body = f.command(id,out,"@output"+name,"wc -c < huge.bin",
                                        size>512 ? "INPUT_TOO_LARGE" : "",choices[i]);
            const auto row = load(f.receipts+"/"+f.receiptId(f.call(id,"export_command",{}))+".json");
            check(output(row)==body,"export receipt differs");
            if (size>512) {
                check(row["status"]=="failed" && body["input"]=="huge.bin" && body["limit_bytes"]==512*1024*1024 &&
                      !QFileInfo::exists(out+name),"oversized input reached publication");
            } else {
                QFile result(out+name);
                check(result.open(QIODevice::ReadOnly) && result.readAll().trimmed().toLongLong()==size*1024LL*1024,
                      "guest did not receive the complete file");
            }
        }
    }
}
#endif

void exportCommand() {
    exportInputs();
    TicketWriteFixture f;
    const auto base = QFileInfo(f.root).absolutePath();
    const auto out = base + QStringLiteral("/外部 报告");
    f.command("markdown",out,"@output/report.md","printf '# Result\\n'; printf 'warning\\n' >&2");
    check(version(out+"/report.md") == hash("# Result\n"),"report did not contain stdout alone");

    const auto marker = base + "/host marker";
    writeFile(marker,"untouched");
    const auto script = QStringLiteral(
        "cat Owner/example.txt || exit 40\n"
        "if printf overwrite > Owner/example.txt; then exit 41; fi\n"
        "if printf outside > %1; then exit 42; fi\n"
        "/bin/sh -c 'if printf child > Owner/new.txt; then exit 43; fi; printf child-ok' || exit 44\n"
        "printf parent-ok\n").arg(shellPath(marker));
    f.command("isolation",out,"@output/isolated.txt",script);
    check(version(out+"/isolated.txt")==hash("oldchild-okparent-ok") && version(f.target)==hash("old") &&
          version(marker)==hash("untouched") && !QFileInfo::exists(f.root+"/Owner/new.txt"),
          "project, host or subprocess write escaped isolation");

    f.command("binary",out,"@output/raw.bin","printf '\\000\\377A\\r\\n\\000'; printf noise >&2");
    check(version(out+"/raw.bin")==hash(QByteArray::fromHex("00ff410d0a00")),"binary stdout changed");
    f.command("limit",out,"@output/max.bin","head -c 8388608 /dev/zero");
    check(version(out+"/max.bin")==hash(QByteArray(8*1024*1024,'\0')),"8 MiB boundary was truncated");
    f.command("oversize",out,"@output/large.bin","head -c 8388609 /dev/zero","OUTPUT_LIMIT");
    const auto failure = f.command("nonzero",out,"@output/failed.md","printf partial; exit 7","COMMAND_FAILED");
    check(failure["exit_code"] == 7,"lost shell exit status");
    qInfo() << "nonzero exit_code" << failure["exit_code"].toInt();
    f.command("empty",out,"@output/empty.md","printf diagnostic >&2","EMPTY_OUTPUT");
    f.command("cancel",out,"@output/cancelled.md","printf partial; sleep 2","CANCELLED");
    f.command("existing",out,"@output/report.md","printf replace","ALREADY_EXISTS");
    f.command("escape",out,"@output/../escaped.md","printf outside","OUT_OF_SCOPE");
    f.command("ordinary",out,"Owner/new.txt","printf source","OUT_OF_SCOPE");
    f.command("unbound",{},"@output/unbound.md","printf unbound","OUT_OF_SCOPE");
    f.command("nested",out,"@output/other/else.txt","printf nested","OUT_OF_SCOPE");
    f.command("reserved",out,"@output/@output","printf reserved","OUT_OF_SCOPE");
    check(!QFileInfo::exists(base+"/escaped.md") && !QFileInfo::exists(f.root+"/@output") &&
          !QFileInfo::exists(f.root+"/Owner/new.txt") && version(out+"/report.md")==hash("# Result\n"),
          "unauthorized path or overwrite reached disk");
    const auto flags = QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System;
    auto entries = QDir(out).entryList(flags,QDir::Name);
    const QDir bucket(out + "/.agentapp-scratch");
    check(bucket.exists() && bucket.entryList(flags).isEmpty(), "export command left scratch files");
    entries.removeOne(".agentapp-scratch");
    check(entries==QStringList{"isolated.txt","max.bin","raw.bin","report.md"},"unexpected files after failed exports");
    qInfo("Verified isolated shell and child, host guards, raw stdout, 8 MiB boundary and failed exports");
}

void wrongWorkspaceBinding() {
    TicketWriteFixture f;
    const auto path = f.ticket+"/identity.json";
    const auto original = load(path);
    const auto reject = [&](const QString& id) {
        const auto row = f.run(f.patch(id,"old","unauthorized"));
        const auto body = output(row);
        check(row["status"]=="failed" && body["code"]=="INVALID_WORKSPACE" &&
              row["workspaceId"].toString().isEmpty() && !body.contains("draft_id"),
              "Wrong binding produced a trusted workspace receipt or draft");
        check(version(f.target)==hash("old") && !QFileInfo::exists(f.ledger),
              "Rejected workspace edit changed the project or the edit ledger");
    };
    const QJsonObject wrong{{"projectId","other"},{"actorId","other"},{"number",2},{"projectRoot",f.root+"/Owner"},
                            {"workspaceId",original["workspaceId"].toString()+"extra"},{"writableDirectories",QJsonArray{".."}}};
    for (auto it=wrong.begin(); it!=wrong.end(); ++it) {
        auto changed = original;
        changed.insert(it.key(),it.value());
        save(path,changed);
        reject("wrong-"+it.key());
    }
    save(path,original);
    const auto alias = QFile(f.temp.filePath("other-identity.json")).filesystemFileName();
    std::filesystem::create_hard_link(QFile(path).filesystemFileName(),alias);
    reject("linked-identity");
    check(std::filesystem::remove(alias),"Cannot restore single-link identity");
    const auto row = f.run(f.patch("restored","old","authorized"));
    check(row["status"]=="completed" && row["workspaceId"]==original["workspaceId"] &&
          version(f.target)==hash("authorized"),"Valid binding did not recover after rejection");
}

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
        if (published) {
            writeFile(f.target,"third");
            f.unverifiedPublication(f.patch("lost-readback","changed","third"));
        }
        f.restart();
        const QByteArray actual = published ? "third" : "changed";
        f.checkChange("modified",actual);
        const auto recovered = load(f.ledger);
        check(version(f.target)==hash(actual) && !recovered.contains("pending") &&
              recovered["files"].toObject()[f.rel].toObject()["committed"]==hash(actual),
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

void concurrentEdits(bool cancel) {
    TicketWriteFixture ticket, editor;
    const auto sibling = ticket.root + "/Owner/other.txt";
    writeFile(sibling,"old");
    const auto edit = [&](const QString& id, const QString& path, const QByteArray& expected) {
        auto request = ticket.patch(id,expected,"ordinary");
        request.name = "edit_file";
        request.ticketNumber = request.ticketRevision = 0;
        request.ticketDirectory.clear();
        request.arguments["path"] = path;
        return editor.run(request);
    };
    const auto pending = ticket.patch("publishing","old","ticket");
    int replies = 0;
    bool success = false;
    action = Stop::Before;
    ticket.execute(pending,[&](bool ok,const QString&) { ++replies; success=ok; });
    check(ready.tryAcquire(1,10000),"ticket did not reach publication");
    auto unblock = qScopeGuard([&]{ ticket.unblockPublication(pending,true); });
    // The first worker holds the target while a separate tool pool edits the same project.
    const auto busy = edit("busy",ticket.rel,"old");
    check(busy["status"]=="failed" && output(busy)["code"]=="WORKSPACE_BUSY" &&
          version(ticket.target)==hash("old"),"ordinary edit overlapped ticket publication");
    check(edit("other","Owner/other.txt","old")["status"]=="completed" &&
          version(sibling)==hash("ordinary"),"unrelated path was blocked by the ticket");
    unblock.dismiss();
    ticket.unblockPublication(pending,cancel);
    ticket.collectCommand();
    check(replies==1 && success==!cancel && version(ticket.target)==hash(cancel ? "old" : "ticket"),
          "publication receipt disagrees with target");
    if (!cancel) {
        const auto stale = edit("stale",ticket.rel,"old");
        check(stale["status"]=="failed" && output(stale)["code"]=="VERSION_CHANGED" &&
              version(ticket.target)==hash("ticket"),"stale ordinary edit replaced committed ticket");
    }
    check(edit("retry",ticket.rel,cancel ? "old" : "ticket")["status"]=="completed" &&
          version(ticket.target)==hash("ordinary"),"publication or cancellation stranded a lock");
    if (!cancel) ticket.checkChange("changed_outside_ticket","ordinary");
}

void unavailablePlatform() {
    TicketWriteFixture fixture;
#ifdef Q_OS_WIN
    const auto system = qgetenv("SystemRoot");
    const auto restore = qScopeGuard([&] {
        if (system.isNull()) qunsetenv("SystemRoot");
        else qputenv("SystemRoot",system);
    });
    check(qputenv("SystemRoot",fixture.temp.path().toLocal8Bit()),"cannot isolate system launcher");
#endif
    const auto capabilities = PlatformCapabilities::query();
    for (const auto key : {"files","commandIsolation","process","toolchain","credentials","modelDeployment"}) {
        const auto entry = capabilities[key].toObject();
        check(entry["available"].isBool() && entry["backend"].isString() && !entry["reason"].toString().isEmpty(),
              "missing platform capability or explanation");
    }
    for (const auto key : {"commandIsolation","toolchain","modelDeployment"})
        check(capabilities[key].toObject()["available"]==false,"unverified platform capability advertised");
    const auto isolation = capabilities["commandIsolation"].toObject();
#ifdef Q_OS_WIN
    check(isolation["requiresProbe"]==false,"missing WSL launcher was considered executable");
#else
    if (isolation["requiresProbe"]==true) return; // Never start an actual supervisor in this test.
#endif
    check(PlatformCapabilities::probe()==capabilities,"probe lost the unavailable launcher");
    ProjectToolCall command{"actor","thread","turn","no-launcher",fixture.root,"run_project_command",
                            {{"cwd","Owner"},{"command","echo unavailable"}}};
    command.scratchDirectory = fixture.root + "/Output";
    command.scratchDriveIdentity = QStringLiteral("");
    command.scratchDataDirectory = QFileInfo(fixture.root).absolutePath();
    const auto row = fixture.run(command);
    check(row["status"]=="failed" && row["output"]==isolation["reason"] &&
          version(fixture.target)==hash("old"),"missing isolation did not produce a clear refusal");
}

void additionalWorkspace(QString mappedBase = {}) {
    TicketWriteFixture f;
    auto base = QFileInfo(f.root).absolutePath();
    if (!mappedBase.isEmpty()) {
        mappedBase = QDir::fromNativeSeparators(mappedBase);
        const ProjectFileAccess::DriveBinding volume(mappedBase.left(3));
        check(volume.available() && volume.mapped(), "AGENTAPP_TEST_MAPPED_OUTPUT must be a mapped drive");
        base = ProjectFileAccess::Directory(mappedBase, &volume).resolved;
        check(!base.isEmpty(), "mapped test base unavailable");
    }
    // A network share may not support QTemporaryDir's local owner ACL.
    const auto leaf = QStringLiteral("附加 工作区-") + QUuid::createUuid().toString(QUuid::Id128);
    const auto extra = QDir(base).filePath(leaf);
    check(QDir(base).mkdir(leaf), "could not create additional workspace");
    const auto primary = f.target;
    f.target = QDir(extra).filePath(f.rel);
    const auto cleanup = qScopeGuard([&] {
        QFile::remove(f.target);
        QDir(extra).rmdir("Owner");
        QDir(base).rmdir(leaf);
    });
    const auto call = [&](const QString& id, const QString& name, QJsonObject args) {
        args["root"] = extra;
        return ProjectToolCall{"actor","thread","turn",id,extra,name,args};
    };
    const auto create = call("create","create_file",{{"path",f.rel},{"content","second"}});
    const auto added = f.run(create);
    check(added["cwd"]==extra && added["args"].toObject()["root"]==extra && output(added)["version"]==hash("second"),
          "additional creation lost the selected workspace");
    const auto read = f.run(call("read","read_file",{{"path",f.rel}}));
    check(read["output"].toString().startsWith("version=" + hash("second")) &&
          f.run(call("list","list_directory",{{"path","Owner"}}))["output"].toString().contains(f.rel) &&
          f.run(call("search","search_text",{{"query","second"}}))["output"].toString().contains(f.rel),
          "read, list or search did not use the selected workspace");
    const auto edit = call("edit","edit_file",{{"path",f.rel},{"expected_version",hash("second")},
                                              {"old_text","second"},{"new_text","changed"}});
    const auto pending = f.interrupt(edit);
    f.recover(edit,pending["publication"].toObject()["output"].toString());
    check(version(primary)==hash("old") && version(f.target)==hash("changed"), "edited the wrong workspace");
    check(f.run(call("escape","read_file",{{"path","../project/" + f.rel}}))["status"]=="failed",
          "read crossed workspace boundary");
    auto reserved = call("output","create_file",{{"path","@output/denied.txt"},{"content","wrong"}});
    reserved.outputDirectory = f.root;
    bool denied = false;
    f.execute(reserved,[&](bool ok,const QString&) { denied = !ok; });
    check(denied && !QFileInfo::exists(f.root+"/denied.txt"), "workspace selector authorized output");

    // The command worker copies the same filtered tree into a local disposable directory.
    ProjectEditTools::Pins pins;
    check(ProjectEditTools::pinWorkspace(extra,pins,true) && pins.mapped()==!mappedBase.isEmpty(),
          "wrong drive binding for additional workspace");
    const auto copy = f.temp.filePath("copy");
    QString error;
    const auto visit = [&](const QString& path, bool directory) {
        return directory || TicketSource::copyFile(extra,copy,path,error,{},pins.drive.get());
    };
    check(TicketSource::visitTree(extra,{},visit,error,pins.drive.get()) &&
          version(QDir(copy).filePath(f.rel))==hash("changed"), "command snapshot missed the selected workspace");
    if (pins.mapped()) {
        const std::atomic_bool cancel{false};
        check(!ProjectReadTools::Execute(extra,"read_file",{{"path",f.rel}},cancel,true).success,
              "ticket read inherited an ordinary mapped workspace");
    }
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
#if defined(Q_OS_MACOS) || defined(Q_OS_WIN)
        if (app.arguments().value(1)=="--interrupted-owner" && app.arguments().size()==3) {
            TicketWriteFixture f;
            f.useParentFixture(app.arguments().at(2));
#ifdef Q_OS_WIN
            // Observe a real CMake message on the WSL pipe without consuming
            // any of the bytes the tool itself must still receive.
            IsolatedCommand::beforeGrant=[](QProcess& process) {
                QObject::connect(&process,&QProcess::readyReadStandardOutput,&process,
                    [&process,seen=QByteArray{}]() mutable {
                        seen+=process.peek(4096);
                        if (seen.contains("ACTUAL_BUILD"))
                            writeFile(QCoreApplication::arguments().at(2)+"/observed","started");
                    });
            };
#endif
            f.execute(isolationTest(f,"prior"),[](bool,const QString&){});
            f.collectCommand();
            return 1;
        }
#endif
#ifdef Q_OS_WIN
        if (app.arguments().contains("--interrupted-build")) {
            interruptedBuild();
            return 0;
        }
#endif
#ifdef Q_OS_MACOS
        if (app.arguments().contains("--isolation-contracts")) {
            writerGuards();
            buildViews();
            interruptedBuild();
            exportBoundaries();
            return 0;
        }
#endif
        if (app.arguments().contains("--project-command")) {
            projectCommand();
            return 0;
        }
        if (app.arguments().contains("--export-command")) {
            exportCommand();
            return 0;
        }
        {
            TicketWriteFixture f;
            ProjectToolCall c{"actor","thread","turn","cancel-output",f.root,"create_file",
                              {{"path","@output/plan.html"},{"content","<html>complete</html>"}}};
            c.outputDirectory = f.temp.filePath("result");
            c.cancelled = std::make_shared<std::atomic_bool>(true);
            const auto row = f.run(c);
            check(row["status"] == "cancelled" && !QFileInfo::exists(c.outputDirectory + "/plan.html"),
                  "A cancelled output RPC published a document");
        }
#ifdef Q_OS_WIN
        sharedStateReplacement();
        TicketWriteFixture{}.outputReceiptReplacement(false);
        TicketWriteFixture{}.outputReceiptReplacement(true);
#endif
        TicketWriteFixture{}.ordinaryOutputReceipt();
        wrongWorkspaceBinding();
        TicketWriteFixture{}.ticketOutput();
        TicketWriteFixture{}.ticketOutput(true);
        TicketWriteFixture{}.failedTerminalIndex();
        for (bool cold : {false,true}) TicketWriteFixture{}.failedInitialIndex(cold);
        TicketWriteFixture{}.verifyReadOnlyBoundary();
        unavailablePlatform();
        concurrentEdits(false);
        concurrentEdits(true);
        failedWriteAndRecovery();
        uncertainPublication();
        additionalWorkspace();
#ifdef Q_OS_WIN
        const auto mapped = qEnvironmentVariable("AGENTAPP_TEST_MAPPED_OUTPUT");
        if (!mapped.isEmpty()) additionalWorkspace(mapped);
#endif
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
