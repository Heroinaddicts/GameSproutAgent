#include "ICollaborationModule.h"
#include "IChangeSetModule.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMainWindow>
#include <cstdio>
#include <stdexcept>

namespace {
void require(bool ok, const QString& why) {
    if (!ok) throw std::runtime_error(why.toUtf8().constData());
}

class LiveCollaborationView final : public AgentApp::IAgentView {
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    ICollaborationModule* tickets_ = nullptr;
    IChangeSetModule* changes_ = nullptr;
    QMainWindow* window_ = nullptr;
    const QDir lab_{qEnvironmentVariable("AGENT_C_RUN")};
    const bool restoring_ = qEnvironmentVariable("AGENT_C_PASS") == "restore";
    QElapsedTimer timer_;
    QString project_, caller_, runtime_, spectator_;
    bool started_ = false;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api, projects_, ProjectModule) && AgentGetModule(api, sessions_, SessionModule)
            && AgentGetModule(api, tickets_, CollaborationModule) && AgentGetModule(api, changes_, ChangeSetModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { timer_.start(); return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        for (auto* w : QApplication::topLevelWidgets()) if ((window_ = qobject_cast<QMainWindow*>(w))) {
            window_->setAttribute(Qt::WA_DontShowOnScreen);
            break;
        }
    }
    void Release(AgentApp::AgentViewApi*) override {}
    QString userRequest() const {
        return QStringLiteral("把正式发布的资源查询接口版本更新为 %1，版本文件 contract.txt 只保留新版本号，验收时附上该文件。")
               .arg(qEnvironmentVariable("AGENT_C_TOKEN"));
    }
    void setup() {
        QString error;
        require(projects_->OpenProject(lab_.filePath("project"),error), error);
        project_ = projects_->ActiveProjectId();
        if (!restoring_) {
            require(sessions_->CreateChildSession(project_,"Editor",QStringLiteral("维护编辑器和资源面板"),"GameSproutEditor",error), error);
            require(sessions_->CreateChildSessionWithDirectories(project_,"Runtime",
                        QStringLiteral("维护运行时与对外发布的资源查询接口；正式版本文件在 GameSproutRuntime"),
                        {"RuntimeImplementation","GameSproutRuntime"},error), error);
            require(sessions_->CreateChildSession(project_,"Foundation",QStringLiteral("维护基础库"),"Foundation",error), error);
        }
        const bool projectLead = qEnvironmentVariableIsSet("AGENT_C_PROJECT_LEAD");
        for (const auto& s : sessions_->Sessions(project_)) {
            if (projectLead ? s.parentSessionId.isEmpty() : s.name == "Editor") caller_ = s.id;
            if (s.name == "Runtime") runtime_ = s.id;
            if (s.name == "Foundation") spectator_ = s.id;
        }
        require(!caller_.isEmpty() && !runtime_.isEmpty() && !spectator_.isEmpty(),"Missing configured sessions");
        if (!restoring_) {
            require(sessions_->Send(caller_,userRequest(),error), error);
        }
        started_ = true;
    }
    void Update(AgentApp::AgentViewApi*) override {
        require(window_ && timer_.elapsed() < 550000, "Collaboration desktop timeout");
        if (!started_) { setup(); return; }
        const auto requests = tickets_->Requests(project_,caller_);
        if (requests.isEmpty()) {
            const auto chat = sessions_->Conversation(caller_);
            require(!restoring_ && (chat.busy || chat.lastTurnId.isEmpty()),
                    "Caller ended the business request without dispatching to the owner: " + chat.error);
            return;
        }
        require(requests.size() == 1, "Duplicate collaboration ticket");
        const auto& r = requests.first();
        require(r.requesterId == caller_ && r.responderId == runtime_, "Result routing lost its actual caller or selected the wrong owner");
        if (qEnvironmentVariableIsSet("AGENT_C_PROJECT_LEAD"))
            require(r.origin.userRequest == userRequest() && !r.origin.turnId.isEmpty() && !r.origin.threadId.isEmpty(),
                    "Ticket did not preserve the original business request and issuing turn");
        else require(r.origin.userRequest.isEmpty(), "Peer ticket exposed an unrelated user request");
        for (const auto& id : {caller_, runtime_})
            for (const auto& w : sessions_->CollaborationWork(id))
                require(w.phase != "blocked", w.detail);
        if (r.status != "signed") return;
        // The signature is durable before the model finishes its response.
        // Leave the native turn running until the caller receives its final reply.
        if (!restoring_) {
            const auto chat = sessions_->Conversation(caller_);
            if (chat.busy) return;
            require(!chat.interrupted && chat.error.isEmpty(), "Interrupted or failed review turn");
        }
        require(tickets_->Requests(project_,spectator_).isEmpty(),"Unrelated session received the ticket");
        QStringList operations;
        for (const auto& e : r.history) {
            operations << e.action;
            require(e.operationId.startsWith(e.action == "accept" ? "scheduler:" : "dynamic:"), "Missing scheduler/tool receipt");
        }
        require(operations == QStringList{"create","accept","deliver","sign"}, "Unexpected ticket transitions");
        require(r.history[2].paths == QStringList{"GameSproutRuntime/contract.txt"} && !r.history[2].snapshotId.isEmpty(),
                "Delivery lacks the public file snapshot");
        QFile output(lab_.filePath("project/GameSproutRuntime/contract.txt"));
        require(output.open(QIODevice::ReadOnly) && output.readAll() == "OLD\n", "The automatic order wrote to the host project");
        QString error;
        const auto files = changes_->Files(project_, r.history[2].snapshotId, error);
        require(error.isEmpty() && files.size() == 1 && files.first().path == r.history[2].paths.first()
                && files.first().content.trimmed() == qgetenv("AGENT_C_TOKEN"), "Wrong candidate release file in delivery");
        QJsonObject report{{"number",r.number},{"requester",caller_},{"responder",runtime_},{"snapshot",r.history[2].snapshotId}};
        for (const auto& s : sessions_->Sessions(project_)) {
            if (s.id == caller_) report["callerThread"] = s.threadId;
            else if (s.id == runtime_) report["runtime"] = s.threadId;
            else require(s.threadId.isEmpty(), "Unrelated session acquired a thread");
        }
        require(!report["callerThread"].toString().isEmpty() && !report["runtime"].toString().isEmpty(),"Missing native threads");
        QFile evidence(lab_.filePath("receipt.json"));
        if (restoring_) require(evidence.open(QIODevice::ReadOnly) && QJsonDocument::fromJson(evidence.readAll()).object() == report,
                                "Restart changed the signed receipt");
        else require(evidence.open(QIODevice::WriteOnly) && evidence.write(QJsonDocument(report).toJson()) > 0, "Cannot save evidence");
        std::puts("Verified collaboration");
        window_->close();
    }
};
}
AgentViewInstance(LiveCollaborationView)
