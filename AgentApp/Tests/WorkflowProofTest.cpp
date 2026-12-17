#include "../Modules/Shared/IntegrationAcceptance.h"
#include "../Modules/ToolRunModule/TicketBuildTool.h"
#include "../Modules/ToolRunModule/ToolArguments.h"
#include <QCoreApplication>
#include <QDebug>
#include <QTemporaryDir>
#include <stdexcept>

namespace {
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

QString sha(const QByteArray& bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());
}

void writeFile(const QString& path, const QByteArray& bytes) {
    QFile file(path);
    check(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.flush(),"write fixture");
}

void isolateParent(const QString& base) {
    // TEMP may be under an ignored build directory. Preserve the non-Git
    // fixture elsewhere and keep the later, separate source repository.
    if (!TicketSource::repositoryRoot(base).isEmpty())
        check(QProcess::execute("git",{"-C",base,"init","-q"}) == 0,"isolate fixture from parent Git rules");
}

void testProof() {
    QTemporaryDir temp;
    check(temp.isValid(),"temporary directory");
    const auto base = QFileInfo(temp.path()).canonicalFilePath();
    isolateParent(base);
    const auto root = base + "/source", ticket = base + "/ticket";
    const CommandScratch::Target target{root + "/Output",QStringLiteral(""),base};
    check(QDir().mkpath(root+"/Owner") && QDir().mkpath(root+"/Common") && QDir().mkpath(ticket),"directories");
    const QString path = "Owner/file.go", dep = "Common/lib.go";
    writeFile(root+"/"+path,"source");
    writeFile(root+"/"+dep,"library");
    writeFile(root+"/.env","excluded");
    QJsonObject inputs{{path,sha("source")},{dep,sha("library")}};
    QList<ChangeSetFile> files{{path,sha("source"),"source"}};
    CollaborationRequest request;
    request.number = 1;
    request.revision = 2;
    request.projectId = "demo";
    request.responderId = "worker";
    ProjectToolCall call;
    call.name = "ticket_build";
    call.callId = "fresh";
    call.ticketNumber = request.number;
    call.ticketRevision = request.revision;
    call.sessionId = request.responderId;
    call.cwd = root;
    call.ticketDirectory = ticket;
    QString error;
    QJsonObject identity{{"projectId",request.projectId},{"actorId",call.sessionId},{"number",1},
        {"workspaceId",QUuid::createUuid().toString()},{"projectRoot",root},{"writableDirectories",QJsonArray{"Owner"}}};
    check(AgentApp::StateFile::Save(ticket+"/identity.json",identity,error),"identity");
    const auto version = sha("candidate");
    const QJsonObject receipt{{"kind","build"},{"mode","test"},{"ok",true},{"exit_code",0},
        {"candidate_version",version},{"original_call_id",call.callId},{"reused",false},{"evidence_kind","executed"}};
    const auto valid = [&] {
        error.clear();
        return TicketBuildEvidence::validate(ticket,root,request,files,error,call.callId,version,nullptr,target);
    };
    const auto ordinary = [&] { return TicketBuildEvidence::validate(ticket,root,request,files,error,{},{},nullptr,target); };
    check(ordinary() && !valid(),"only a required proof rejects missing evidence");
    auto reused = receipt;
    reused["reused"] = true;
    reused["original_call_id"] = "earlier";
    reused["evidence_kind"] = "prior_success";
    check(TicketBuildEvidence::record(call,reused,inputs,error) && ordinary() && !valid(),"reused receipt");
    auto legacy = receipt;
    legacy.remove("reused");
    check(TicketBuildEvidence::record(call,legacy,inputs,error) && ordinary() && !valid(),"missing provenance");
    check(TicketBuildEvidence::record(call,receipt,inputs,error) && valid(),"fresh receipt");
    // The receipt and every input remain valid. Changing the binding alone must invalidate the proof.
    const QJsonObject wrong{{"projectId","other"},{"actorId","lead"},{"number",2},{"projectRoot",base},
                            {"workspaceId",identity["workspaceId"].toString()+"extra"}};
    for (auto it=wrong.begin(); it!=wrong.end(); ++it) {
        auto changed = identity;
        changed.insert(it.key(),it.value());
        check(AgentApp::StateFile::Save(ticket+"/identity.json",changed,error) &&
              !ordinary() && !valid() && !error.isEmpty(),"Foreign identity authenticated a build receipt");
    }
    check(AgentApp::StateFile::Save(ticket+"/identity.json",identity,error) && valid(),"Restored build binding");
    check(!TicketBuildEvidence::validate(ticket,root,request,files,error,"other",{},nullptr,target),"wrong call");
    check(!TicketBuildEvidence::validate(ticket,root,request,files,error,call.callId,sha("other"),nullptr,target),"wrong candidate");
    check(!TicketBuildEvidence::validate(ticket,root,request,{},error,call.callId,{},nullptr,target),"missing attachments");
    ++request.revision;
    check(!valid(),"wrong revision");
    --request.revision;
    files[0].sha256 = sha("modified");
    check(!valid(),"snapshot bytes differ");
    files[0].sha256 = sha("source");
    writeFile(root+"/"+dep,"changed");
    check(ordinary() && !valid() && error.contains(dep),"dependency change outside write scope");
    check(QFile::remove(root+"/"+dep) && !valid(),"deleted dependency");
    writeFile(root+"/"+dep,"library");
    writeFile(root+"/.env","still excluded");
    check(valid(),"restored input and protected file");

    // A tracked file remains visible even if it now matches an ignore rule.
    check(QProcess::execute("git",{"-C",root,"init","-q"}) == 0,"git init");
    const QByteArray ignore = "ignored.go\nCommon/lib.go\n";
    writeFile(root+"/.gitignore",ignore);
    writeFile(root+"/ignored.go","ignored");
    check(QProcess::execute("git",{"-C",root,"add","-f","--",dep}) == 0,"git add");
    inputs.insert(".gitignore",sha(ignore));
    CommandScratch concurrent(target);
    check(concurrent.isValid(),"concurrent scratch");
    writeFile(concurrent.filePath("private.go"),"exclude");
    check(TicketBuildEvidence::record(call,receipt,inputs,error) && valid(),"Git-filtered proof");
    QByteArray listed;
    error.clear();
    check(!TicketSource::listGitFiles(root,{},listed,error,TicketSource::Enumeration::Default,{}) && !error.isEmpty(),
          "Git enumeration used an implicit scratch directory");
    writeFile(root+"/ignored.go","modified");
    check(valid(),"ignored file");
    writeFile(root+"/new.go","added");
    check(!valid() && error.contains("new.go"),"new untracked source");
    check(QFile::remove(root+"/new.go") && valid(),"remove new source");
    const auto snapshot = base + "/snapshot";
    check(TicketSource::copySource(root,snapshot,error,nullptr,target) && QFileInfo::exists(snapshot+"/"+dep)
          && !QFileInfo::exists(snapshot+"/Output/.agentapp-scratch") && QFileInfo::exists(concurrent.filePath("private.go"))
          && !QFileInfo::exists(snapshot+"/ignored.go") && !QFileInfo::exists(snapshot+"/.env"),"staging filters");
    identity["workspaceId"] = QUuid::createUuid().toString();
    check(AgentApp::StateFile::Save(ticket+"/identity.json",identity,error) && !valid(),"replaced workspace");
}

void testIntegration() {
    QTemporaryDir temp;
    check(temp.isValid(),"temporary integration project");
    const auto base = QFileInfo(temp.path()).canonicalFilePath();
    isolateParent(base);
    const auto root = base + "/project";
    const CommandScratch::Target target{base + "/external output",QStringLiteral(""),base};
    check(QDir().mkpath(root + "/Other"),"project directory");
    QMap<qint64,CollaborationRequest> records;
    QMap<qint64,QString> directories;
    QString error;
    for (int n : {1,2}) {
        auto& ticket = records[n];
        ticket.number = n;
        ticket.projectId = "p";
        ticket.requesterId = "lead";
        ticket.origin = {"thread","turn","Implement search and test it"};
        ticket.title = n == 1 ? "Implement search" : "Run existing tests";
        ticket.responderId = n == 1 ? "worker" : "tester";
        ticket.status = n == 1 ? "delivered" : "signed";
        ticket.revision = n == 1 ? 3 : 4;
        ticket.workflow = WorkflowRules::initial(n == 1 ? "change" : "standard");
        directories[n] = base + "/ticket-" + QString::number(n);
        const QJsonObject identity{{"projectId","p"},{"actorId",ticket.responderId},{"number",n},
            {"projectRoot",root},{"workspaceId",QUuid::createUuid().toString()}};
        check(QDir().mkpath(directories[n]) &&
              AgentApp::StateFile::Save(directories[n]+"/identity.json",identity,error),"ticket identity");
    }
    const auto group = [&] { return IntegrationAcceptance::group(records,records[1]); };
    const auto verify = [&] {
        error.clear();
        return IntegrationAcceptance::verify(group(),root,directories,error,nullptr,QStringLiteral(""),target);
    };
    records[2].status = "accepted";
    check(group().isEmpty(),"pending peer is not the final review");
    records[2].status = "withdrawn";
    check(group().isEmpty(),"withdrawn peer");
    records[2].status = "signed";
    records[2].origin.turnId = "elsewhere";
    check(group().isEmpty(),"another user turn");
    records[2].origin = {};
    records[2].parentNumber = 1;
    records[2].parentRevision = 2;
    records[2].requesterId = "worker";
    check(group().size() == 2,"nested verification belongs to the parent's group");
    records[2].origin = records[1].origin;
    records[2].parentNumber = records[2].parentRevision = 0;
    records[2].requesterId = "lead";
    records[1].workflow = WorkflowRules::initial("explore");
    check(group().isEmpty(),"analysis without development");
    records[1].workflow = WorkflowRules::initial("change");
    records[2].workflow["verificationOnly"] = true;
    check(group().size() == 2,"same origin");

    auto source = QByteArray("first");
    writeFile(root+"/main.go",source);
    const auto run = [&](int n, const QString& id, const QString& mode,
                         const QString& cwd = ".", bool ok = true, bool reused = false) {
        auto& ticket = records[n];
        ProjectToolCall call;
        call.name = "ticket_build";
        call.callId = id;
        call.ticketNumber = n;
        call.ticketRevision = ticket.revision - (ticket.status == "signed" ? 2 : 1);
        call.sessionId = ticket.responderId;
        call.cwd = root;
        call.ticketDirectory = directories[n];
        call.verificationOnly = WorkflowRules::verificationOnly(ticket.workflow);
        const QJsonObject receipt{{"kind","build"},{"system","go"},{"mode",mode},{"cwd",cwd},{"ok",ok},
            {"source_read_only",call.verificationOnly},
            {"exit_code",ok ? 0 : 1},{"candidate_version",sha(source)},{"original_call_id",reused ? "old" : id},
            {"reused",reused},{"evidence_kind",reused ? "prior_success" : "executed"}};
        if (ok) {
            if (call.verificationOnly) {
                auto unproven = receipt;
                unproven.remove("source_read_only");
                check(!TicketBuildEvidence::record(call,unproven,{{"main.go",sha(source)}},error),
                      "verification manifest accepted without isolation");
            }
            const auto recorded = TicketBuildEvidence::record(call,receipt,{{"main.go",sha(source)}},error);
            check(recorded == !(call.verificationOnly && reused),"integration manifest isolation or reuse");
        }
        WorkflowRules::observe(ticket.workflow,"ticket_build",id,ok,receipt);
        return IntegrationAcceptance::observe(ticket.workflow,call.ticketRevision,id,ok,receipt);
    };

    run(1,"compile1","default");
    check(!verify() && error.contains("mode=test"),"text-only verification cannot cover a test");
    run(1,"developer-test","test");
    check(!verify(),"implementation cannot sign for an independent verification assignment");
    run(2,"tests1","test");
    check(verify(),"the verification ticket needs no attachment");
    source = "second";
    writeFile(root+"/main.go",source);
    run(1,"compile2","default");
    check(!verify() && error.contains("mode=test"),"a newer compile does not cover earlier tests");
    records[2].revision += 3; // reopen -> deliver -> sign
    run(2,"other","test","Other");
    check(!verify() && error.contains("cwd=."),"wrong test target");
    run(2,"tests2","test");
    check(verify(),"rerun against current candidate");
    run(2,"failed","test",".",false);
    check(!verify(),"last successful manifest cannot hide a subsequent failure");
    run(2,"cache","test",".",true,true);
    check(!verify(),"cached success cannot stand in for the final tests");
    run(2,"again-other","test","Other");
    run(2,"again","test");
    check(verify(),"fresh test recovery");
    writeFile(root+"/Other/new.go","new file since the tests");
    check(!verify(),"project changed after both deliveries");
    check(QFile::remove(root+"/Other/new.go") && verify(),"exact source inputs restored");
    records[2].revision += 3;
    check(!verify(),"reopened delivery cannot borrow an earlier execution revision");

    // Start with no successful verifier receipt. The developer can cover "." for
    // its own build, but must never discharge the verifier's first failed test.
    auto& peer = records[2];
    peer.workflow = WorkflowRules::initial("standard");
    peer.workflow["verificationOnly"] = true;
    const auto bothGates = [&](bool expected, const char* why) {
        const bool independent = WorkflowRules::independentTests(peer.workflow,peer.revision-2,sha(source));
        const bool integrated = verify();
        check(independent == expected && integrated == expected,why);
    };
    run(1,"dev-current","test");
    run(2,"first-failure","test",".",false);
    run(2,"other-success","test","Other");
    bothGates(false,"B passed while the first real independent test A still failed");
    run(2,"root-success","test");
    bothGates(true,"A and B passed on the same candidate");
    check(!run(2,"root-success","test",".",false),"conflicting result on the same call ID accepted");
    bothGates(false,"conflicting failure left its previous success valid");
    run(2,"root-retest","test");
    bothGates(true,"fresh retest after conflicting results");

    IntegrationAcceptance::observe(peer.workflow,peer.revision,{},false,{});
    WorkflowRules::returned(peer.workflow);
    peer.workflow.remove("observedCalls");
    peer.workflow.remove("verificationReceipts");
    peer.revision += 3;
    run(2,"returned-other","test","Other");
    bothGates(false,"return erased the outstanding A target");
    source = "third";
    writeFile(root+"/main.go",source);
    run(1,"dev-third","test");
    run(2,"third-root","test");
    bothGates(false,"merged successful tests from two candidates");
    run(2,"third-other","test","Other");
    bothGates(true,"same-candidate recovery after return");

    // A debug reproduction is a baseline for a fix, not an independent verification assignment.
    auto& debug = records[1].workflow;
    debug = WorkflowRules::initial("debug");
    run(1,"debug-red","test",".",false);
    check(debug["stage"] == "compare" && debug["verificationTargets"].toArray().isEmpty(),
          "debug reproduction became a verifier obligation");
    check(WorkflowRules::advance(debug,"compare",{{"reference","expected"},{"difference","actual"}}).isEmpty() &&
          WorkflowRules::advance(debug,"hypothesize",{{"cause","bound"},{"experiment","adjust"}}).isEmpty(),
          "debug baseline was lost");
    WorkflowRules::observe(debug,"ticket_apply_patch","edit",true,{});
    run(1,"debug-same","test");
    check(!WorkflowRules::canDeliver(debug,{"main.go"}).isEmpty(),"same baseline passed as a fix");
    source = "fixed";
    writeFile(root+"/main.go",source);
    run(1,"debug-fixed","test");
    check(WorkflowRules::canDeliver(debug,{"main.go"}).isEmpty(),"valid debug retest was blocked");
    run(2,"fixed-root","test");
    run(2,"fixed-other","test","Other");
    bothGates(true,"debug baseline blocked independently verified fix");
}
}

int main(int argc, char** argv) {
    QCoreApplication app(argc,argv);
    try {
        const auto schema = TicketBuildTool::Definition()["inputSchema"].toObject();
        QJsonObject args{{"system","go"},{"cwd","."},{"mode","test"},{"fresh",true}};
        check(ToolArguments::Check("ticket_build",schema,args).isEmpty(),"test schema");
        args["fresh"] = "true";
        check(!ToolArguments::Check("ticket_build",schema,args).isEmpty(),"non-boolean fresh");
        for (const auto key : {"GIT_DIR","GIT_COMMON_DIR","GIT_WORK_TREE","GIT_INDEX_FILE","GIT_OBJECT_DIRECTORY"}) qunsetenv(key);
        testProof();
        testIntegration();
        qInfo() << "Verified fresh build identity, source filters, dependency changes and delivery bytes.";
        return 0;
    } catch (const std::exception& e) {
        qCritical() << e.what();
        return 1;
    }
}
