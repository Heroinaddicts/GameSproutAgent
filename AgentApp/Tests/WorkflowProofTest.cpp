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

void testProof() {
    QTemporaryDir temp;
    check(temp.isValid(),"temporary directory");
    const auto base = QFileInfo(temp.path()).canonicalFilePath();
    const auto root = base + "/source", ticket = base + "/ticket";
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
        return TicketBuildEvidence::validate(ticket,root,request,files,error,call.callId,version);
    };
    const auto ordinary = [&] { return TicketBuildEvidence::validate(ticket,root,request,files,error); };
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
    check(!TicketBuildEvidence::validate(ticket,root,request,files,error,"other"),"wrong call");
    check(!TicketBuildEvidence::validate(ticket,root,request,files,error,call.callId,sha("other")),"wrong candidate");
    check(!TicketBuildEvidence::validate(ticket,root,request,{},error,call.callId),"missing attachments");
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
    for (const auto key : {"GIT_DIR","GIT_COMMON_DIR","GIT_WORK_TREE","GIT_INDEX_FILE","GIT_OBJECT_DIRECTORY"}) qunsetenv(key);
    check(QProcess::execute("git",{"-C",root,"init","-q"}) == 0,"git init");
    const QByteArray ignore = "ignored.go\nCommon/lib.go\n";
    writeFile(root+"/.gitignore",ignore);
    writeFile(root+"/ignored.go","ignored");
    check(QProcess::execute("git",{"-C",root,"add","-f","--",dep}) == 0,"git add");
    inputs.insert(".gitignore",sha(ignore));
    check(TicketBuildEvidence::record(call,receipt,inputs,error) && valid(),"Git-filtered proof");
    writeFile(root+"/ignored.go","modified");
    check(valid(),"ignored file");
    writeFile(root+"/new.go","added");
    check(!valid() && error.contains("new.go"),"new untracked source");
    check(QFile::remove(root+"/new.go") && valid(),"remove new source");
    const auto snapshot = base + "/snapshot";
    check(TicketSource::copySource(root,snapshot,error) && QFileInfo::exists(snapshot+"/"+dep)
          && !QFileInfo::exists(snapshot+"/ignored.go") && !QFileInfo::exists(snapshot+"/.env"),"staging filters");
    identity["workspaceId"] = QUuid::createUuid().toString();
    check(AgentApp::StateFile::Save(ticket+"/identity.json",identity,error) && !valid(),"replaced workspace");
}

void testIntegration() {
    QTemporaryDir temp;
    check(temp.isValid(),"temporary integration project");
    const auto base = QFileInfo(temp.path()).canonicalFilePath();
    const auto root = base + "/project";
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
        return IntegrationAcceptance::verify(group(),root,directories,error);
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
        const QJsonObject receipt{{"kind","build"},{"system","go"},{"mode",mode},{"cwd",cwd},{"ok",ok},
            {"exit_code",ok ? 0 : 1},{"candidate_version",sha(source)},{"original_call_id",reused ? "old" : id},
            {"reused",reused},{"evidence_kind",reused ? "prior_success" : "executed"}};
        if (ok) check(TicketBuildEvidence::record(call,receipt,{{"main.go",sha(source)}},error),"integration manifest");
        WorkflowRules::observe(ticket.workflow,"ticket_build",id,ok,receipt);
        IntegrationAcceptance::observe(ticket.workflow,call.ticketRevision,id,ok,receipt);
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
        testProof();
        testIntegration();
        qInfo() << "Verified fresh build identity, source filters, dependency changes and delivery bytes.";
        return 0;
    } catch (const std::exception& e) {
        qCritical() << e.what();
        return 1;
    }
}
