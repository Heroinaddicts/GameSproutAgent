#pragma once

#include "IDispatchWorkspace.h"
#include "RequirementChecks.h"
#include "../Modules/Shared/TicketBuildEvidence.h"

namespace RequirementChecks {
inline void writeSource(const QString& path,const QByteArray& bytes) {
    QFile file(path);
    require(file.open(QIODevice::WriteOnly|QIODevice::Truncate) && file.write(bytes)==bytes.size() &&
            file.flush(),"Cannot update fixture source");
}

// Use the host journal and manifest writer. Only the isolated compiler and editor are simulated.
inline void buildDirect(ICollaborationModule& collaboration,ISessionWorkflow& workflow,
                        const QString& actor,qint64 number,const QString& mode) {
    auto* workspace=dynamic_cast<IDispatchWorkspace*>(&collaboration);
    auto* journal=dynamic_cast<IWorkflowJournal*>(&collaboration);
    ProjectToolCall call;
    call.sessionId=actor;
    call.ticketNumber=number;
    call.ticketRevision=1;
    call.name="ticket_build";
    call.callId="green";
    QString error;
    QStringList dirs;
    require(workspace && journal && workspace->PrepareWorkspace("direct",actor,number,call.cwd,dirs,error),error);
    call.ticketDirectory=workspace->TicketDirectory("direct",number);
    const auto path=call.cwd+"/main.go";
    const auto sha=[](const QByteArray& bytes) {
        return QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());
    };
    const auto before=sha(QByteArray("package main\n"));
    const auto bytes=QByteArray("package main\n// ")+mode.toUtf8()+"\n";
    const auto after=sha(bytes);
    const auto receipt=[&](const QString& id,const QString& fileDigest,bool ok) {
        // The edit ledger stores the file hash. Build receipts identify the
        // compact, ordered path/hash inventory, even for a single input.
        QJsonArray inputs;
        inputs.append(QJsonArray{"main.go",fileDigest});
        const auto candidate=sha(QJsonDocument(inputs).toJson(QJsonDocument::Compact));
        require(candidate!=fileDigest && candidate==BuildCandidate::version({{"main.go",fileDigest}}),
                "Direct build inventory and host candidate disagree");
        return QJsonObject{{"kind","build"},{"system","go"},{"mode","test"},{"cwd","."},{"ok",ok},
            {"exit_code",ok?0:1},{"candidate_version",candidate},{"original_call_id",id},
            {"reused",false},{"evidence_kind","executed"}};
    };
    const auto step=[&](const QString& action,const QJsonObject& data) {
        require(workflow.AdvanceSessionWork(actor,number,action,data,error),error);
    };
    const auto observe=[&](const QString& tool,const QString& id,bool ok,const QJsonObject& proof) {
        require(journal->ObserveWorkflow("direct",actor,number,1,tool,id,ok,proof,error),error);
    };
    writeSource(path,"package main\n");
    if (mode=="debug") {
        observe(call.name,"red",false,receipt("red",before,false));
        step("compare",{{"reference","passing test"},{"difference","failed assertion"}});
        step("hypothesize",{{"cause","bound"},{"experiment","adjust bound"}});
    } else if (mode=="spec") {
        const QJsonObject item{{"id","range"},{"requirement","Check the range"},{"task","Validate"},{"check","test"}};
        step("propose",{{"proposal","Validate"},{"design","Check bounds"},{"items",QJsonArray{item}}});
        step("apply",{});
    }
    writeSource(path,bytes);
    const QJsonObject edits{{"main.go",QJsonObject{{"base",before},{"committed",after}}}};
    require(AgentApp::StateFile::Save(call.ticketDirectory+"/edits.json",{{"files",edits}},error),error);
    observe("ticket_apply_patch","edit",true,{{"status","modified"}});
    if (mode=="spec") step("task",{{"id","range"},{"result","Checked bounds"}});
    const auto passed=receipt(call.callId,after,true);
    require(TicketBuildEvidence::record(call,passed,{{"main.go",after}},error),error);
    if (mode=="change") {
        const auto report=[&](const QString& turn,bool ok) {
            auto proof=receipt(call.callId,after,ok);
            const QJsonArray key{actor,"direct-thread",turn,call.callId};
            proof["_host_execution"]=sha(QJsonDocument(key).toJson(QJsonDocument::Compact));
            observe(call.name,call.callId,ok,proof);
        };
        report("t1",true);
        require(workflow.SessionProgress(actor)["stage"]=="ready","Initial direct build was lost");
        report("t2",false);
        const auto failed=workflow.SessionProgress(actor);
        require(failed["stage"]=="build" && !failed.contains("build"),"A reused item id hid a fresh failure");
        report("t1",true);
        require(workflow.SessionProgress(actor)==failed,"An old success replaced a fresh failure");
        report("t3",true);
        const auto ready=workflow.SessionProgress(actor);
        require(ready["stage"]=="ready","A reused item id hid a fresh success");
        report("t3",true);
        report("t2",false);
        require(workflow.SessionProgress(actor)==ready,"Duplicate notifications rewound direct work");
    } else observe(call.name,call.callId,true,passed);
    if (mode=="spec") step("verify",{{"id","range"},{"callId",call.callId},{"evidence","Passed"}});
}
}
