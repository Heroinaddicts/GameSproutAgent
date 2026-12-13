#include "../Modules/Shared/TicketBuildEvidence.h"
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
        qInfo() << "Verified fresh build identity, source filters, dependency changes and delivery bytes.";
        return 0;
    } catch (const std::exception& e) {
        qCritical() << e.what();
        return 1;
    }
}
