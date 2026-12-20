#include "TicketFileTools.h"
#include "AgentStateFile.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QUuid>
#ifdef Q_OS_WIN
#include <QProcess>
#endif
#include <stdexcept>
#include <barrier>
#include <future>

namespace {
QString hash(const QByteArray& bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());
}
void check(bool ok, const char* where) {
    if (!ok) throw std::runtime_error(where);
}
void write(const QString& name,const QByteArray& bytes) {
    QFile file(name);
    check(file.open(QIODevice::WriteOnly) && file.write(bytes)==bytes.size(),"cannot prepare fixture");
}

// Measure the actual text delivered to the native client, including the
// version, continuation and (for tickets) the serialized JSON envelope.
void checkReadPages(const QString& workspace, const QString& order) {
    const auto path=QStringLiteral("Owner/中文 页.txt");
    const auto emoji=QStringLiteral("\U0001F4C4");
    QStringList source{QString(599,u'首') + emoji.repeated(4000),QString(600,u'界'),QString()};
    for (int i=1;i<=40;++i)
        source.append(QString::number(i) + (i<=20 ? QStringLiteral(" 中文数据").repeated(100)
                                                  : QStringLiteral("\"\\\t\f").repeated(130)));
    source.append(QStringLiteral("末行") + emoji);
    const auto bytes=source.join('\n').toUtf8();
    const auto version=hash(bytes);
    write(workspace+"/"+path,bytes);
    const std::atomic_bool cancel=false;
    ProjectToolCall call{"actor","thread","turn","page",workspace,"ticket_read_file",{},1,2,order};
    for (const bool ticket : {false,true}) {
        int cursor=1;
        while (cursor<=source.size()) {
            call.arguments={{"path",path},{"start_line",cursor},{"line_count",80}};
            const auto result=ticket ? TicketFileTools::Execute(call,{"Owner"},"1",cancel)
                                     : ProjectReadTools::Execute(workspace,"read_file",call.arguments,cancel);
            const auto wire=result.text.toUtf8();
            check(result.success && !wire.isEmpty() && wire.size()<=10000 && QString::fromUtf8(wire)==result.text,
                  ticket ? "Ticket JSON exceeds native UTF-8 limit or splits a character"
                         : "Ordinary page exceeds native UTF-8 limit or splits a character");
            const auto body=ticket ? QJsonDocument::fromJson(wire).object() : result.details;
            check((!ticket || body["ok"]==true) && body["path"]==path && body["version"]==version,
                  "Missing page envelope or version");
            check(!body.contains("effectiveReadControls") && !body.contains("readPageEvidence"),
                  "Private read proof appeared in public response");
            const auto rows=body["lines"].toArray();
            check(!rows.isEmpty() && cursor-1+rows.size()<=source.size(),"Skipped or invented file contents");
            QString plain="version="+version+'\n';
            for (const auto& value: rows) {
                const auto row=value.toObject();
                const auto text=row["text"].toString();
                check(row["number"].toInt()==cursor && row["text"].isString() && text.isValidUtf16(),
                      "Page split a Unicode character or repeated a line");
                if (cursor==1) {
                    check(row["truncated"]==true && text.endsWith(QStringLiteral("…")) && text.size()>1 &&
                          source.first().startsWith(text.chopped(1)), "Overlong first line was lost or silently shortened");
                } else {
                    check(row["truncated"]==false && text==source.at(cursor-1),"Short row lost text or JSON escaping");
                }
                plain+=path+':'+QString::number(cursor)+": "+text+'\n';
                ++cursor;
            }
            const int next=cursor<=source.size() ? cursor : 0;
            check(body["next_line"].toInt(-1)==next,"Continuation skipped unread bytes or missed EOF");
            if (!ticket)
                check(result.text.startsWith(plain) && (!next || result.text.contains("start_line="+QString::number(next))),
                      "Visible plain text disagrees with the returned lines or cursor");
        }
    }
}
}

void exerciseTicketFiles() {
    QTemporaryDir fixture;
    const auto root=QFileInfo(fixture.path()).canonicalFilePath();
    check(fixture.isValid() && !root.isEmpty(),"cannot resolve test root");
    const QDir tmp(root);
    const QString store=tmp.filePath("workspaces/"+hash("demo"));
    const QString order=store+"/tickets/1", workspace=tmp.filePath("live-project");
    check(QDir().mkpath(order+"/originals"),"cannot prepare ticket metadata");
    const QString rel="Owner/main.txt";
    const QByteArray before("\xef\xbb\xbf" "first\r\nsecond\r\n"), after("\xef\xbb\xbf" "new\r\nlines\r\nsecond\r\n");
    {
        const auto& dir=workspace;
        check(QDir().mkpath(dir+"/Owner") && QDir().mkpath(dir+"/Peer"),"cannot make fixture");
        write(dir+"/"+rel,before);
        write(dir+"/Peer/input.txt","peer");
    }
    QString err;
    const QString workspaceId=QUuid::createUuid().toString();
    check(AgentApp::StateFile::Save(order+"/identity.json",{{"projectId","demo"},{"actorId","actor"},{"number",1},
        {"projectRoot",workspace},{"writableDirectories",QJsonArray{"Owner"}},{"workspaceId",workspaceId}},err),"cannot bind identity");
    const std::atomic_bool cancel=false;
    ProjectToolCall call{"actor","thread","turn","call",workspace,{},{},1,2,order};
    QStringList readReceipts;
    auto invoke=[&](const QString& name,QJsonObject args) {
        call.name="ticket_"+name;
        call.arguments=args;
        const auto r=TicketFileTools::Execute(call,{"Owner"},"1",cancel,readReceipts);
        if (name=="read_file" && r.success) {
            const auto receipt=tmp.filePath(QString::number(readReceipts.size())+".json");
            check(AgentApp::StateFile::Save(receipt,{{"workspaceId",workspaceId},{"output",r.text}},err),"could not persist read receipt");
            readReceipts.append(receipt);
        }
        return QJsonDocument::fromJson(r.text.toUtf8()).object();
    };
    QJsonObject live;
    check(AgentApp::StateFile::Load(order+"/identity.json",live,err),"missing live identity");
    auto unbound=live;
    unbound.remove("projectRoot");
    unbound["group"]="1";
    check(AgentApp::StateFile::Save(order+"/identity.json",unbound,err) &&
          invoke("read_file",{{"path",rel}})["ok"]==false,"retired private workspace authorized a read");
    check(AgentApp::StateFile::Save(order+"/identity.json",live,err),"cannot restore current binding");
    check(invoke("find_files",{{"pattern","*.txt"}})["matches"].toArray().size()==2,"missing paths");
    check(invoke("find_files",{{"pattern","missing.go"}})["matches"].toArray().isEmpty(),"invented path");
    check(invoke("read_file",{{"path","Owner/missing.go"}})["code"]=="NOT_FOUND","missing file receipt");
    check(invoke("list_directory",{{"path","Owner"}})["entries"].toArray().size()==1,"bad listing");
    check(invoke("search_text",{{"query","second"}})["matches"].toArray().size()==1,"missing text");
    for (int count : {400,500}) {
        const auto shortPage = invoke("read_file",{{"path",rel},{"line_count",count}});
        check(shortPage["ok"]==true && shortPage["lines"].toArray().size()==2 && shortPage["next_line"]==0,
              "Large read request failed instead of returning all available lines");
    }
    check(invoke("find_files",{{"path","."},{"pattern","**/*"},{"limit",400}})["matches"].toArray().size()==2,
          "Recursive basename glob or large inventory limit rejected");
    check(invoke("find_files",{{"pattern","../*"},{"limit",400}})["code"]=="INVALID_ARGUMENT","accepted a path in basename glob");
    check(invoke("read_file",{{"path",rel},{"start_line",0}})["code"]=="INVALID_ARGUMENT","invalid start reported as I/O failure");
    const auto read=invoke("read_file",{{"path",rel}});
    check(read["version"]==hash(before) && read["lines"].toArray().size()==2,"bad read receipt");
    QJsonObject edit{{"path",rel},{"expected_version",read["version"]},{"old_text","first\n"},{"new_text","new\nlines\n"}};
    const auto changed=invoke("apply_patch",edit);
    if (changed["version"]!=hash(after) || changed["status"]!="modified") {
        QFile actual(workspace+"/"+rel); check(actual.open(QIODevice::ReadOnly),"missing patched file");
        throw std::runtime_error("failed CRLF/BOM patch: "+QJsonDocument(changed).toJson(QJsonDocument::Compact).toStdString()
                                 +" file="+actual.readAll().toHex().toStdString());
    }
    check(invoke("apply_patch",edit)["code"]=="VERSION_CHANGED","overwrote newer bytes");
    edit["path"]="Peer/input.txt";
    check(invoke("apply_patch",edit)["code"]=="OUT_OF_SCOPE","wrote peer");
    edit["path"]="../imports.json";
    check(invoke("apply_patch",edit)["code"]=="OUT_OF_SCOPE","escaped ticket");
    edit={{"path","Owner/new/note.txt"},{"expected_version","absent"},{"old_text",""},{"new_text","twice twice"}};
    const auto added=invoke("apply_patch",edit);
    if (added["status"]!="added")
        throw std::runtime_error("cannot create file: "+QJsonDocument(added).toJson(QJsonDocument::Compact).toStdString());
    edit["expected_version"]=added["version"]; edit["old_text"]="twice"; edit["new_text"]="one";
    check(invoke("apply_patch",edit)["code"]=="CONTEXT_MISMATCH","ambiguous patch applied");
    write(workspace+"/Owner/peer-delivery.txt","imported");
    // Unrelated live project files are not edits authored by the ticket.
    check(!QFileInfo::exists(order+"/imports.json"),"obsolete import ledger generated");
    const auto changes=invoke("get_changes",{})["changes"].toArray();
    check(changes.size()==2 && changes.first().toObject()["base_version"]==hash(before),"incorrect local changes");
    const auto detail=invoke("get_changes",{{"path",rel}})["changes"].toArray().first().toObject()["diff"].toObject();
    check(detail["available"].toBool() && detail["after"].toObject()["text"].toString().contains("lines"),"missing textual difference");
    const auto marker=tmp.filePath("outside/untouched");
    check(QDir().mkpath(tmp.filePath("outside")),"could not make external canary");
    write(marker,"canary");
#ifdef Q_OS_WIN
    QProcess mklink;
    mklink.setWorkingDirectory(workspace+"/Owner");
    mklink.start("cmd.exe",{"/d","/c","mklink","/J","linked",QDir::toNativeSeparators(tmp.filePath("outside"))});
    check(mklink.waitForFinished() && mklink.exitCode()==0,"could not make external junction");
#else
    check(QFile::link(tmp.filePath("outside"),workspace+"/Owner/linked"),"could not make external symlink");
#endif
    edit={{"path","Owner/linked/untouched"},{"expected_version",hash("canary")},{"old_text","canary"},{"new_text","changed"}};
    check(invoke("apply_patch",edit)["code"]=="INVALID_PATH","wrote through directory link");
    check(invoke("create_file",{{"path","Owner/linked/new.txt"},{"content","outside"}})["code"]=="INVALID_PATH"
          && !QFileInfo::exists(tmp.filePath("outside/new.txt")),"created file through directory link");
    check(invoke("create_file",{{"path","Peer/forbidden"},{"content","outside"}})["code"]=="OUT_OF_SCOPE","created in peer scope");
    const auto empty=invoke("create_file",{{"path","Owner/new/empty"},{"content",""}});
    check(empty["status"]=="added" && empty["version"]==hash({}),"empty creation failed");
    check(invoke("create_file",{{"path",rel},{"content","overwrite"}})["code"]=="ALREADY_EXISTS","overwrote existing path");
    check(invoke("read_file",{{"path",rel}})["version"]==hash(after),"duplicate create changed existing bytes");
    check(invoke("create_file",{{"path","Owner/new/missing-content"}})["code"]=="INVALID_ARGUMENT","accepted missing content");
    const auto extra = invoke("create_file",{{"path","Owner/never-created"},{"content","x"},{"env",QJsonObject{}}});
    check(extra["code"]=="INVALID_ARGUMENT" && extra["message"].toString().contains("env") &&
          extra["message"].toString().contains("content, draft_id, path") && !QFileInfo::exists(workspace+"/Owner/never-created"),
          "Unknown fields did not identify the registered file tool arguments");
    const auto badPatch = invoke("apply_patch",{{"path","Owner/new/missing"},{"expected_version","absent"},{"old_text","absent"},{"new_text","body"}});
    check(badPatch["code"]=="INVALID_ARGUMENT" && badPatch["message"].toString().contains("ticket_create_file"),"missing create guidance");
    QString racePath="Owner/concurrent/new.txt";
    std::barrier gate{2};
    auto race = [&](const QString& content) {
        auto competing = call;
        competing.name="ticket_create_file";
        competing.arguments={{"path",racePath},{"content",content}};
        gate.arrive_and_wait();
        const auto r=TicketFileTools::Execute(competing,{"Owner"},"1",cancel);
        return QJsonDocument::fromJson(r.text.toUtf8()).object();
    };
    auto first=std::async(std::launch::async,race,QStringLiteral("first"));
    auto second=std::async(std::launch::async,race,QStringLiteral("second"));
    const auto a=first.get(), b=second.get();
    const bool won=a["ok"].toBool();
    const auto winner=won ? a : b, loser=won ? b : a;
    check(winner["version"]==hash(won ? "first" : "second") && loser["code"]=="ALREADY_EXISTS","race failed to choose exactly one writer");
    check(invoke("read_file",{{"path",racePath}})["version"]==winner["version"],"race changed the winner's bytes");
    const QString rangePath="Owner/range.txt";
    const QByteArray mixed("\xef\xbb\xbf" "alpha\r\nsame\r\nsame\nomega");
    write(workspace+"/"+rangePath,mixed);
    QJsonObject range{{"path",rangePath},{"expected_version",hash(mixed)},{"start_line",2},{"end_line",3},{"new_text","new\nlines\n"}};
    auto portion = [&](int first,int count) {
        return invoke("read_file",{{"path",rangePath},{"start_line",first},{"line_count",count}});
    };
    portion(2,1);
    check(invoke("apply_patch",range)["code"]=="RANGE_NOT_READ","unread bytes overwritten");
    portion(3,1);
    auto invalid=range; invalid["old_text"]="same";
    check(invoke("apply_patch",invalid)["code"]=="INVALID_ARGUMENT","accepted conflicting patch selectors");
    invalid=range; invalid["end_line"]=5;
    check(invoke("apply_patch",invalid)["code"]=="INVALID_RANGE","accepted lines beyond EOF");
    invalid=range; invalid["start_line"]=2.5;
    check(invoke("apply_patch",invalid)["code"]=="INVALID_ARGUMENT","accepted fractional line");
    auto updated=invoke("apply_patch",range);
    check(updated["version"]==hash("\xef\xbb\xbf" "alpha\r\nnew\nlines\nomega"),"range edit lost BOM, mixed endings or untouched bytes");
    check(invoke("apply_patch",range)["code"]=="VERSION_CHANGED","stale range overwrote a newer version");
    range["expected_version"]=updated["version"];
    check(invoke("apply_patch",range)["code"]=="RANGE_NOT_READ","old observations accepted on a new version");
    portion(4,1);
    range["start_line"]=4; range["end_line"]=4; range["new_text"]="last\nline\n";
    updated=invoke("apply_patch",range);
    check(updated["version"]==hash("\xef\xbb\xbf" "alpha\r\nnew\nlines\nlast\nline"),"unterminated final line gained a newline");
    portion(1,1);
    range["start_line"]=1; range["end_line"]=1; range["expected_version"]=updated["version"]; range["new_text"]="";
    check(invoke("apply_patch",range)["version"]==hash("\xef\xbb\xbf" "new\nlines\nlast\nline"),"deleting a whole line left its terminator");
    write(workspace+"/"+rangePath,QByteArray(4000,'x')+"\n");
    range["expected_version"]=portion(1,1)["version"];
    check(invoke("apply_patch",range)["code"]=="RANGE_NOT_READ","truncated read authorized replacing hidden bytes");
    // At this layer a replacement draft has already been assembled. Only resulting bytes count.
    const QString edgePath="Owner/edge.txt";
    write(workspace+"/"+edgePath,"x");
    const int limit=8*1024*1024;
    QJsonObject edge{{"path",edgePath},{"expected_version",hash("x")},{"old_text","x"},
                     {"new_text",QString(limit-1,'a')+QStringLiteral("汉")}};
    check(invoke("apply_patch",edge)["code"]=="SIZE_OR_ENCODING","incorrect UTF-8 result size validation");
    edge["new_text"]=QString(limit,'a');
    check(invoke("apply_patch",edge)["version"]==hash(QByteArray(limit,'a')),"valid 8 MiB replacement was rejected");
    auto stopped=call;
    stopped.name="ticket_create_file";
    stopped.arguments={{"path","Owner/new/cancelled"},{"content","cancelled"}};
    const std::atomic_bool stop=true;
    check(!TicketFileTools::Execute(stopped,{"Owner"},"1",stop).success && !QFileInfo::exists(workspace+"/Owner/new/cancelled"),
          "cancelled create wrote a file");
    QFile original(marker);
    check(original.open(QIODevice::ReadOnly) && original.readAll()=="canary","modified external file");
    checkReadPages(workspace,order);
    call.sessionId="wrong actor";
    check(invoke("apply_patch",edit)["code"]=="INVALID_WORKSPACE","forged workspace accepted");
}
