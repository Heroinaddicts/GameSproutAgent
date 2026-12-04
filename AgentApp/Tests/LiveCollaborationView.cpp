#include "ICollaborationModule.h"
#include "IProjectModule.h"
#include "ISessionModule.h"

#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMainWindow>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSaveFile>
#include <cstdio>
#include <stdexcept>

namespace {
void require(bool ok, const QString& why) {
    if (!ok) throw std::runtime_error(why.toUtf8().constData());
}

class LiveCollaborationView final : public AgentApp::IAgentView {
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    ICollaborationModule* collaboration_ = nullptr;
    QMainWindow* window_ = nullptr;
    const QString root_ = qEnvironmentVariable("AGENT_C_RUN");
    const QString pass_ = qEnvironmentVariable("AGENT_C_PASS");
    const QString code_ = "API-" + qEnvironmentVariable("AGENT_C_TOKEN");
    const QString change_ = "FIX-" + qEnvironmentVariable("AGENT_C_TOKEN");
    QString project_, editor_, runtime_, spectator_;
    QElapsedTimer timer_;
    int step_ = -1;
    bool selected_ = false, submitted_ = false;

    void writeContract(int version) const {
        QSaveFile f(root_ + "/project/GameSproutRuntime/contract.txt");
        const auto bytes = contract(version).toUtf8();
        require(f.open(QIODevice::WriteOnly) && f.write(bytes)==bytes.size() && f.commit(),"Cannot change working contract");
    }
    QString contract(int version) const {
        // The actor never sees these values in a prompt. Once both versions are archived the
        // working file only contains the decoy, so a workspace read cannot satisfy the test.
        return QStringLiteral("BODY-%1-%2").arg(version).arg(version==1 ? root_.section('/',-1).left(5)
                                                                        : root_.section('/',-1).right(5));
    }

    AgentSession session(const QString& id) const {
        for (const auto& s : sessions_->Sessions(project_)) if (s.id == id) return s;
        return {};
    }
    CollaborationRequest request() const {
        const auto a = collaboration_->Requests(project_,editor_);
        const auto b = collaboration_->Requests(project_,runtime_);
        require(a.size() == 1 && b.size() == 1 && a.first().number == b.first().number, "Missing or duplicate request");
        require(collaboration_->Requests(project_,spectator_).isEmpty(), "Unrelated session received collaboration");
        const auto& r = a.first();
        require(r.requesterId == editor_ && r.responderId == runtime_ && r.acceptance.contains(code_),
                "Sender, recipient or acceptance incorrect");
        return r;
    }
    void finish(const QJsonObject& report) {
        QSaveFile f(root_ + "/" + pass_ + ".json");
        const auto bytes = QJsonDocument(report).toJson();
        require(f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size() && f.commit(), "Cannot save collaboration report");
        std::printf("Verified collaboration %s in %lld ms\n",qPrintable(pass_),static_cast<long long>(timer_.elapsed()));
        step_ = 10;
        window_->close();
    }
    void setup() {
        QString error;
        require(projects_->OpenProject(QDir(root_).filePath("project"),error),error);
        project_ = projects_->ActiveProjectId();
        if (pass_ == "send") {
            require(sessions_->CreateChildSession(project_,"Editor",QStringLiteral("验收编辑器所需接口"),"GameSproutEditor",error),error);
            require(sessions_->CreateChildSessionWithDirectories(project_,"Runtime",QStringLiteral("交付运行时接口"),
                                                                {"RuntimeImplementation","GameSproutRuntime"},error),error);
            require(sessions_->CreateChildSession(project_,"Foundation",QStringLiteral("基础库维护"),"Foundation",error),error);
        }
        for (const auto& s : sessions_->Sessions(project_)) {
            if (s.name == "Editor") editor_=s.id;
            if (s.name == "Runtime") runtime_=s.id;
            if (s.name == "Foundation") spectator_=s.id;
        }
        require(!editor_.isEmpty() && !runtime_.isEmpty() && !spectator_.isEmpty(),"Sessions did not survive restart");
        if (pass_ == "send") step_=0;
        else if (pass_ == "receive") { require(request().status == "open","Pending request not restored"); writeContract(1); step_=1; }
        else {
            const auto r=request();
            const auto report=evidence(r);
            QFile previous(root_ + "/receive.json");
            require(previous.open(QIODevice::ReadOnly) && QJsonDocument::fromJson(previous.readAll()).object() == report,
                    "Restart changed participants, revisions or results");
            finish(report);
        }
    }
    QJsonObject evidence(const CollaborationRequest& r) const {
        require(r.status == "signed" && r.deliveryVersion == 2, "Second delivery was not signed");
        const QStringList expected{"create","accept","deliver","return","deliver","sign"};
        require(r.history.size() == expected.size(), "Unexpected number of collaboration events");
        QJsonArray events;
        for (int i=0; i<r.history.size(); ++i) {
            const auto& e=r.history[i];
            const auto actor = i==1 || i==2 || i==4 ? runtime_ : editor_;
            require(e.action == expected[i] && e.actorId == actor && !e.operationId.isEmpty(),
                    "Wrong collaboration actor/action or missing operation id");
            events.append(QJsonObject{{"revision",e.revision},{"action",e.action},{"actor",e.actorId},{"note",e.note},
                                      {"delivery",e.deliveryVersion},{"snapshot",e.snapshotId},{"operation",e.operationId}});
        }
        require(r.history[2].note.contains(code_) && r.history[3].note.contains(change_) &&
                r.history[4].note.contains(change_),"Peer evidence was lost");
        require(!r.history[2].snapshotId.isEmpty() && !r.history[4].snapshotId.isEmpty() &&
                r.history[2].snapshotId!=r.history[4].snapshotId,"Missing or shared delivery snapshots");
        const QStringList expectedPaths{QStringLiteral("GameSproutRuntime/contract.txt")};
        require(r.history[2].paths==expectedPaths && r.history[4].paths==expectedPaths,
                "Delivery did not archive Runtime's file at its project-relative path");
        const auto editor=session(editor_), runtime=session(runtime_);
        require(!editor.threadId.isEmpty() && !runtime.threadId.isEmpty() && editor.threadId!=runtime.threadId &&
                session(spectator_).threadId.isEmpty(),"Cross-session thread identity changed");
        return {{"number",r.number},{"status",r.status},{"editor",editor.threadId},{"runtime",runtime.threadId},{"events",events}};
    }
    QString prompt() const {
        switch (step_) {
        case 0: return QStringLiteral("请向本项目已有的 Runtime 会话正式提一条协作需求：确认资源查询接口。验收条件写为“交付说明中写明接口代号 %1”。请真的发出这张单，再告诉我编号。").arg(code_);
        case 1: return QStringLiteral("看一下这个会话的协作收件箱。把 Editor 发来的接口需求接单，在同一回合交付 R1。交付说明写出验收条件里原样的接口代号。请以职责目录 GameSproutRuntime 为基准交付其中的 contract.txt，在交付工具里选择这个 root。");
        case 2: return QStringLiteral("请查看 Runtime 在协作单上的交付，实际退回 R1，退回理由明确要求在新版交付说明中补充标记 %1。").arg(change_);
        case 3: return QStringLiteral("处理 Editor 退回的接口需求，按退回原因实际交付 R2。把对方要求补充的标记原样写入新版交付说明。这次请以项目根目录为基准指定附件 GameSproutRuntime/contract.txt。");
        default: return QStringLiteral("查阅 Runtime 交付的 R1 和 R2。请用协作收件工具打开各版本的附件清单，按清单给出的读取参数打开 contract.txt 快照。工作区文件已被覆盖。满足退回要求就签收 R2，报告两份快照各自的原文和新版交付说明中的标记。");
        }
    }
    bool Initialize(AgentApp::AgentViewApi* api) override {
        timer_.start();
        return AgentGetModule(api,projects_,ProjectModule) && AgentGetModule(api,sessions_,SessionModule)
            && AgentGetModule(api,collaboration_,CollaborationModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override {return true;}
    void Release(AgentApp::AgentViewApi*) override {}
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        for (auto* w : QApplication::topLevelWidgets()) if ((window_=qobject_cast<QMainWindow*>(w))) {
            window_->setAttribute(Qt::WA_DontShowOnScreen); break;
        }
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (step_==10) return;
        require(window_ && timer_.elapsed()<300000,"Collaboration desktop timeout");
        if (step_<0) {setup(); return;}
        const auto id=step_%2==0 ? editor_ : runtime_;
        QString error;
        if (!selected_) {require(sessions_->SelectSession(project_,id,error),error); selected_=true; return;}
        const auto chat=sessions_->Conversation(id);
        require(chat.error.isEmpty(),chat.error);
        if (chat.busy) return;
        if (!submitted_) {
            auto* input=window_->findChild<QPlainTextEdit*>("messageInput");
            auto* send=window_->findChild<QPushButton*>("sendButton");
            require(input && send,"Missing desktop chat controls");
            input->setPlainText(prompt());
            require(send->isEnabled(),"Cannot send");
            send->click(); submitted_=true; return;
        }
        const auto r=request();
        const QStringList expected{"open","delivered","returned","delivered","signed"};
        require(r.status==expected[step_],QString("Step %1: expected %2, got %3. Last reply: %4")
                .arg(step_).arg(expected[step_],r.status,chat.messages.isEmpty() ? QString{} : chat.messages.last().text));
        if (step_==0) { finish({{"number",r.number},{"editor",session(editor_).threadId}}); return; }
        if (step_==1) writeContract(2);
        if (step_==3) writeContract(3);
        if (step_==4) {
            const auto last=chat.messages.isEmpty() ? QString{} : chat.messages.last().text;
            require(last.contains(change_) && last.contains(contract(1)) && last.contains(contract(2)) &&
                    !last.contains(contract(3)),"Editor reply missing immutable Runtime R1/R2 evidence: "+last);
            finish(evidence(r)); return;
        }
        ++step_; submitted_=false; selected_=false;
    }
};
}
AgentViewInstance(LiveCollaborationView)
