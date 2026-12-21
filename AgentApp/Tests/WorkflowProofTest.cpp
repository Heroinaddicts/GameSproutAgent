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

QString singleFileCandidate(const QString& digest) {
    // A single inner QJsonArray in braces can select the copy constructor.
    QJsonArray inventory;
    inventory.append(QJsonArray{"main.go",digest});
    return sha(QJsonDocument(inventory).toJson(QJsonDocument::Compact));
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

void testDeliveryContract(ProjectToolCall call, CollaborationRequest request, QList<ChangeSetFile> files,
                          const QJsonObject& inputs, const CommandScratch::Target& target) {
    const auto& root = call.cwd;
    const auto& ticket = call.ticketDirectory;
    const auto path = files.first().path;
    const QJsonObject contract{{"files",QJsonArray{path}},{"verification","test"}};
    check(DeliveryContract::validate(contract).isEmpty(),"valid exact file contract");
    for (const auto& names : {QJsonArray{}, QJsonArray{path,path.toUpper()}, QJsonArray{path,path+"/child"},
                              QJsonArray{"./file"}, QJsonArray{"../file"}, QJsonArray{"C:/file"},
                              QJsonArray{"@output/file"}, QJsonArray{"a/.env"}, QJsonArray{"nul.txt"},
                              QJsonArray{"*.go"}, QJsonArray{42}}) {
        check(!DeliveryContract::validate({{"files",names},{"verification","test"}}).isEmpty(),"invalid delivery paths");
    }
    check(!DeliveryContract::validate({{"files",QJsonArray{path}},{"verification","run"}}).isEmpty(),"unknown verification");
    call.threadId = "thread";
    call.turnId = "first";
    call.callId = "same-id";
    // Empty directories created to represent a worker's scope are not source inputs.
    const QJsonArray inventory{QJsonArray{"Common/lib.go",inputs["Common/lib.go"]},
        QJsonArray{path,inputs[path]}};
    const auto candidate = sha(QJsonDocument(inventory).toJson(QJsonDocument::Compact));
    const QJsonObject passed{{"kind","build"},{"system","go"},{"mode","test"},{"cwd","Owner"},
        {"ok",true},{"exit_code",0},{"source_read_only",true},{"candidate_version",candidate},
        {"original_call_id",call.callId},{"reused",false},{"evidence_kind","executed"}};
    QString error;
    const auto observe = [&](QJsonObject receipt, const QString& verification) {
        auto flow = WorkflowRules::initial("standard");
        flow["deliveryContract"] = QJsonObject{{"files",QJsonArray{path}},{"verification",verification}};
        receipt["_host_execution"] = WorkflowRules::detail::fingerprint(
            {call.sessionId,call.threadId,call.turnId,call.callId});
        check(IntegrationAcceptance::observe(flow,request.revision,call.callId,true,receipt),"contract observation");
        WorkflowRules::observe(flow,call.name,call.callId,true,receipt);
        request.workflow = flow;
    };
    const auto save = [&](const QJsonObject& receipt) {
        check(TicketBuildEvidence::record(call,receipt,inputs,error),"write supervisor manifest");
    };
    const auto valid = [&] {
        error.clear();
        return TicketBuildEvidence::validate(ticket,root,request,files,error,{},{},nullptr,target);
    };
    const auto signable = [&](const QString& hash) {
        auto delivered = request;
        delivered.status = "delivered";
        ++delivered.revision;
        return IntegrationAcceptance::verify({delivered},root,{{request.number,ticket}},error,nullptr,
                                              QStringLiteral(""),target,{{path,hash}});
    };
    observe(passed,"test");
    check(!valid(),"workflow claim with no matching manifest");
    save(passed);
    check(valid(),"supervised test with matching inputs");
    check(QDir(root).mkdir("empty-qa") && valid() && QDir(root).rmdir("empty-qa"),
          "Adding an empty verifier directory changed the source candidate");
    check(signable(files.first().sha256) && !signable(sha("other")),"signed snapshot must match tested bytes");
    const auto flow = request.workflow;
    check(DeliveryContract::checkSnapshot(flow,{path},files).isEmpty(),"signed exact bytes");
    check(!DeliveryContract::checkSnapshot(flow,{path,"extra"},files).isEmpty(),"incomplete archive");
    check(!DeliveryContract::check(flow,{path.toUpper()}).isEmpty(),"different case is not the exact promised file");
    auto missing = flow;
    missing["deliveryContract"] = QJsonObject{{"files",QJsonArray{path,"Owner/other.go"}},{"verification","test"}};
    request.workflow = missing;
    check(!valid(),"missing contracted attachment");
    request.workflow = flow;
    const auto bytes = files.first().content;
    files.first().content = "changed";
    check(!valid() && !DeliveryContract::checkSnapshot(flow,{path},files).isEmpty(),"content does not match digest");
    files.first().content = bytes;
    ++request.number;
    check(!valid(),"foreign ticket proof");
    --request.number;
    ++request.revision;
    check(!valid(),"wrong execution revision");
    --request.revision;
    request.workflow.remove("verificationReceipts");
    check(!valid(),"missing execution observation");
    request.workflow = flow;
    auto noIdentity = call;
    noIdentity.turnId.clear();
    check(TicketBuildEvidence::record(noIdentity,passed,inputs,error) && !valid(),"incomplete execution identity");
    call.turnId = "second";
    save(passed);
    check(!valid() && !signable(files.first().sha256),"same raw call ID in another turn");
    observe(passed,"build");
    check(valid(),"test satisfies a build contract");
    auto build = passed;
    build["mode"] = "default";
    build.remove("source_read_only");
    save(build);
    observe(build,"test");
    check(!valid(),"plain build cannot satisfy test");
    observe(build,"build");
    check(valid() && signable(files.first().sha256),"actual build satisfies a build contract");
    observe(passed,"test");
    check(!valid(),"manifest and observed target differ");
    auto different = passed;
    different["candidate_version"] = sha("unrelated inventory");
    save(different);
    check(!valid(),"manifest and workflow candidates differ");
    auto failed = passed;
    failed["exit_code"] = 1;
    failed["ok"] = false;
    check(!TicketBuildEvidence::record(call,failed,inputs,error),"failed test minted proof");
    auto command = passed;
    command["kind"] = "command";
    check(!TicketBuildEvidence::record(call,command,inputs,error),"command minted test proof");
    auto other = passed;
    other["cwd"] = "Common";
    save(other);
    observe(other,"test");
    check(!valid(),"sibling test cannot prove delivery despite whole-project inventory");
    observe(passed,"test");
    auto cached = passed;
    cached["reused"] = true;
    cached["evidence_kind"] = "prior_success";
    save(cached);
    check(!valid(),"cached success");
    auto unproven = passed;
    unproven.remove("source_read_only");
    save(unproven);
    check(!valid(),"missing read-only execution proof");
    save(passed);
    writeFile(root+"/Common/lib.go","different");
    check(!valid() && !signable(files.first().sha256),"current dependency differs from the validated input");
    writeFile(root+"/Common/lib.go","library");
    check(valid(),"restored inputs");
    QJsonObject binding;
    call.turnId = "interrupted";
    check(WorkspaceBinding::load(ticket,binding,error) && TicketBuildEvidence::beginExecution(call,binding,error)
          && !valid(),"loss after launch must not leave the previous proof usable");
    save(passed);
    check(!valid(),"later result without journal settlement");
    observe(passed,"test");
    check(valid(),"newly settled execution restores delivery eligibility");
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
    const auto inventoryVersion = [&] {
        QJsonArray inventory;
        for (const auto& key : inputs.keys()) inventory.append(QJsonArray{key,inputs.value(key)});
        return sha(QJsonDocument(inventory).toJson(QJsonDocument::Compact));
    };
    auto version = inventoryVersion();
    QJsonObject receipt{{"kind","build"},{"mode","test"},{"ok",true},{"exit_code",0},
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
    auto forged = receipt;
    forged["candidate_version"] = sha("candidate");
    check(TicketBuildEvidence::record(call,forged,inputs,error) &&
          !TicketBuildEvidence::validate(ticket,root,request,files,error,call.callId,
                                         forged["candidate_version"].toString(),nullptr,target),
          "A self-consistent claim authenticated a different inventory");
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
    testDeliveryContract(call,request,files,inputs,target);

    // A tracked file remains visible even if it now matches an ignore rule.
    check(QProcess::execute("git",{"-C",root,"init","-q"}) == 0,"git init");
    const QByteArray ignore = "ignored.go\nCommon/lib.go\n";
    writeFile(root+"/.gitignore",ignore);
    writeFile(root+"/ignored.go","ignored");
    check(QProcess::execute("git",{"-C",root,"add","-f","--",dep}) == 0,"git add");
    inputs.insert(".gitignore",sha(ignore));
    check(inventoryVersion()!=version,"Adding .gitignore did not change the candidate");
    version = inventoryVersion();
    receipt["candidate_version"] = version;
    CommandScratch concurrent(target);
    check(concurrent.isValid(),"concurrent scratch");
    writeFile(concurrent.filePath("private.go"),"exclude");
    check(TicketBuildEvidence::record(call,receipt,inputs,error) && valid(),"Git-filtered proof");
    QByteArray listed;
    error.clear();
    check(!TicketSource::listGitFiles(root,{},listed,error,TicketSource::Enumeration::Default,{}) && !error.isEmpty(),
          "Git enumeration used an implicit scratch directory");
    writeFile(root+"/ignored.go","modified");
    check(QDir().mkpath(root+"/node_modules"),"create ignored dependencies");
    writeFile(root+"/node_modules/another.go","excluded");
    writeFile(root+"/.env.local","excluded");
    writeFile(root+"/private.pem","excluded");
    check(valid(),"Git ignores and source exclusions");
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
        const auto version = singleFileCandidate(sha(source));
        const QJsonObject receipt{{"kind","build"},{"system","go"},{"mode",mode},{"cwd",cwd},{"ok",ok},
            {"source_read_only",call.verificationOnly},
            {"exit_code",ok ? 0 : 1},{"candidate_version",version},{"original_call_id",reused ? "old" : id},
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
    // This branch has a signed child and grandchild. Revoking only the root
    // must remove both obligations without erasing any historical signature.
    auto cancelled=records[1];
    cancelled.number=3;
    cancelled.status="withdrawn";
    records.insert(3,cancelled);
    for (int n:{4,5}) {
        auto child=records[2];
        child.number=n;
        child.parentNumber=n-1;
        child.parentRevision=2;
        child.origin={};
        child.requesterId=records[n-1].responderId;
        child.responderId="retired-"+QString::number(n);
        records.insert(n,child);
    }
    auto activeOnly=[&] {
        const auto selected=group();
        check(selected.size()==2 && selected.at(0).number==1 && selected.at(1).number==2 &&
              IntegrationAcceptance::group(records,records[4]).isEmpty() &&
              IntegrationAcceptance::group(records,records[5]).isEmpty() &&
              records[4].status=="signed" && records[5].status=="signed","Withdrawn descendants polluted selection");
    };
    activeOnly();
    check(verify(),"Withdrawn peers blocked the surviving same-version proof");
    const auto valid=records.take(2);
    check(group().isEmpty(),"Retired verification substituted for the only valid verifier");
    records[1].status="withdrawn";
    check(group().isEmpty(),"A signed descendant completed an entirely withdrawn group");
    records[1].status="delivered";
    records.insert(2,valid);
    source = "second";
    writeFile(root+"/main.go",source);
    run(1,"compile2","default");
    check(!verify() && error.contains("mode=test"),"a newer compile does not cover earlier tests");
    records[2].revision += 3; // reopen -> deliver -> sign
    run(2,"other","test","Other");
    check(!verify() && error.contains("cwd=."),"wrong test target");
    run(2,"tests2","test");
    activeOnly();
    check(verify(),"rerun against current candidate");
    for (int n:{3,4,5}) records.remove(n);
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
        // The verifier compares the inventory digest, not the bytes of one file.
        const auto digest=sha(source);
        const auto candidate=singleFileCandidate(digest);
        const bool independent = WorkflowRules::independentTests(peer.workflow,peer.revision-2,candidate);
        const bool integrated = verify();
        if (independent!=expected || integrated!=expected)
            qCritical() << why << "expected" << expected << "independent" << independent << "integrated" << integrated << error;
        check(independent == expected && integrated == expected,why);
        check(!WorkflowRules::independentTests(peer.workflow,peer.revision-2,digest),
              "A single-file digest stood in for the complete candidate");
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
