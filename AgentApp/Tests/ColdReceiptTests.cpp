#include "ToolRunModule.h"
#include "AgentStateFile.h"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QUuid>
#include <atomic>
#include <cstdio>
#include <stdexcept>

static void require(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }
static QByteArray bytes(const QString& p) {
    QFile f(p); require(f.open(QIODevice::ReadOnly),"read"); return f.readAll();
}
static QString sha(const QByteArray& b) {
    return QString::fromLatin1(QCryptographicHash::hash(b,QCryptographicHash::Sha256).toHex());
}
static void save(const QString& p,const QJsonObject& data) {
    QString e; require(AgentApp::StateFile::Save(p,data,e),qPrintable(e));
}
static QJsonObject load(const QString& p) {
    QJsonObject data; QString e; require(AgentApp::StateFile::Load(p,data,e),qPrintable(e)); return data;
}
static std::atomic_int publishCount{0};
namespace TicketFileTools {
void beforePublish(QFileDevice&) { ++publishCount; }
}

struct TicketWriteFixture {
    ToolRunModule tools;

    QJsonObject verify(const QString& base, bool seed, bool index) {
        const auto root=base+"/project", ticket=base+"/workspaces/"+sha("demo")+"/tickets/1";
        const auto manifest=ticket+"/receipts-1.json";
        const auto path=index ? root+"/Owner/example.txt" : base+"/output/report.md";
        if (seed) {
            require(!QFileInfo::exists(base) && QDir().mkpath(root+"/Owner"),"not a fresh run");
            if (index) {
                require(QDir().mkpath(ticket+"/originals"),"ticket directory");
                save(ticket+"/identity.json",{{"projectId","demo"},{"actorId","actor"},{"number",1},
                     {"workspaceId",QUuid::createUuid().toString()},{"projectRoot",root},
                     {"writableDirectories",QJsonArray{"Owner"}}});
                QFile f(path); require(f.open(QIODevice::NewOnly|QIODevice::WriteOnly) && f.write("old")==3,"initial text");
            }
        }
        tools.root_=base+"/project-tool-runs";
        ProjectToolCall c{"actor","thread","turn","publish",root,"create_file",
            {{"path","@output/report.md"},{"content","complete"}}};
        c.rootDriveIdentity=c.outputDriveIdentity=QStringLiteral("");
        c.outputDirectory=base+"/output";
        if (index) {
            c = ProjectToolCall{"actor","thread","turn","index-unavailable",root,"ticket_apply_patch",
                {{"path","Owner/example.txt"},{"expected_version",sha("old")},{"old_text","old"},{"new_text","updated"}},
                1,1,ticket};
            c.scratchDirectory=root+"/Output";
            c.scratchDriveIdentity=QStringLiteral("");
            c.scratchDataDirectory=base;
        }
        const auto id=sha((c.threadId+QChar(0)+c.turnId+QChar(0)+c.callId).toUtf8());
        const auto receipt=tools.Directory(c.sessionId)+"/"+id+".json";
        const auto before=seed ? QByteArray() : bytes(receipt);
        const auto wanted=index ? QByteArray("updated") : QByteArray("complete");
        if (!seed) require(bytes(path)==wanted,"target lost between processes");
        if (!seed && index)
            require(load(manifest)["items"].toArray().first().toObject()["sha256"]!=sha(before),
                    "stale index fault missing on startup");
        int replies=0;
        bool ok=false;
        QString text;
        auto done=[&](bool success,const QString& answer){++replies; ok=success; text=answer;};
        if (index) tools.ExecuteIsolated(c,{"Owner"},"1",done);
        else tools.Execute(c,done);
        // A scheduled worker always has a pending job until the host collects the future.
        const int jobs=int(tools.jobs_.size());
        require(jobs==int(seed) && replies==int(!seed),"unexpected worker admission or early callback");
        require(tools.pool_.waitForDone(10000),"worker timeout");
        if (seed) {
            require(tools.jobs_.first()->result.result().success && bytes(path)==wanted &&
                    load(receipt)["status"]=="running","missing worker result before host collection");
            if (index) {
                require(QFile::rename(manifest,manifest+".held") && QDir().mkdir(manifest),"cannot obstruct index");
            }
        }
        tools.Update(nullptr);
        require(replies==1 && tools.jobs_.isEmpty() && ok==(seed || index),"wrong completion");
        const auto body=QJsonDocument::fromJson(text.toUtf8()).object();
        const auto history=tools.Records(c.sessionId);
        require(history.size()==1 && history.first().call.callId==c.callId &&
                history.first().call.turnId==c.turnId && history.first().call.threadId==c.threadId &&
                history.first().call.name==c.name,"receipt identity mismatch");
        const auto status=history.first().status;
        QString completeSha;
        if (seed || index) {
            const auto row=load(receipt);
            require(row["status"]=="completed" && status=="completed" && row["output"]==text &&
                    body["version"]==sha(wanted),"completed proof not durable");
            completeSha=sha(bytes(receipt));
        }
        if (seed && index) {
            require(QFileInfo(manifest).isDir() && QDir().rmdir(manifest) &&
                    QFile::rename(manifest+".held",manifest),"cannot restore index access");
        } else if (seed) {
            require(QFile::copy(receipt,base+"/before-truncation.json"),"cannot save completed proof");
            QFile original(receipt);
            require(original.open(QIODevice::ReadWrite) && original.size()>23 && original.resize(23) &&
                    original.flush(),"cannot truncate completed receipt");
        } else if (index) {
            QString error;
            require(tools.PrepareReceipts("demo","actor",1,1,error),qPrintable(error));
        } else {
            require(before.size()==23 && status=="unknown" && body["code"]=="RECEIPT_UNVERIFIED" &&
                    !QJsonDocument::fromJson(before).isObject(),"damaged evidence not marked unknown");
        }
        tools.Release(nullptr);
        require(bytes(path)==wanted && (seed || bytes(receipt)==before),"target or original mutated on replay");
        QJsonObject report{{"call",c.callId},{"tool",c.name},{"id",id},{"workerJobs",jobs},{"callbacks",replies},
                           {"target",path},{"targetSha256",sha(bytes(path))},{"receipt",receipt},
                           {"receiptSha256",sha(bytes(receipt))},{"receiptSize",bytes(receipt).size()},
                           {"status",status},{"ok",ok},{"code",body["code"]}};
        if (seed) report["completedSha256"]=completeSha;
        if (index) {
            const auto rows=load(manifest)["items"].toArray();
            const auto ref=rows.first().toObject();
            require(rows.size()==1 && ref["id"]==id && (ref["sha256"]==completeSha)==!seed,"index fault or repair mismatch");
            require(publishCount.load()==int(seed),"unexpected patch publication");
            report["beforePublishCalls"]=publishCount.load();
            report["manifest"]=manifest;
            report["indexedSha256"]=ref["sha256"];
        }
        return report;
    }
};

int main(int argc,char** argv) {
    QCoreApplication app(argc,argv);
    try {
        const auto args=app.arguments();
        require(args.size()==3 && (args[1]=="seed" || args[1]=="replay"),"usage: seed|replay fresh-scratch");
        const auto root=QFileInfo(args[2]).canonicalFilePath();
        require(!root.isEmpty(),"missing scratch");
        QJsonObject result{{"pid",QCoreApplication::applicationPid()},{"phase",args[1]}};
        result["N9"]=TicketWriteFixture{}.verify(root+"/ordinary",args[1]=="seed",false);
        result["D2"]=TicketWriteFixture{}.verify(root+"/ticket",args[1]=="seed",true);
        std::puts(QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
        return 0;
    } catch(const std::exception& e){std::fprintf(stderr,"%s\n",e.what());return 1;}
}
