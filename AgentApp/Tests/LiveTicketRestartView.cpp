#include "ICollaborationModule.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include "IToolRunModule.h"
#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <stdexcept>

namespace {
void check(bool ok, const QString& detail) {
    if (!ok) throw std::runtime_error(detail.toStdString());
}

class LiveTicketRestartView final : public AgentApp::IAgentView {
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    ICollaborationModule* tickets_ = nullptr;
    IToolRunModule* tools_ = nullptr;
    const QDir lab_{qEnvironmentVariable("AGENT_RESTART_LAB")};
    const bool resume_ = qEnvironmentVariable("AGENT_RESTART_PHASE") == "resume";
    QString project_, lead_, worker_;
    QString lastStopReason_;
    QElapsedTimer stoppedSince_;
    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api, projects_, ProjectModule) && AgentGetModule(api, sessions_, SessionModule)
            && AgentGetModule(api, tickets_, CollaborationModule) && AgentGetModule(api, tools_, ToolRunModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {}
    void Release(AgentApp::AgentViewApi*) override {}

    void open() {
        QString error;
        check(!qEnvironmentVariableIsEmpty("AGENT_RESTART_LAB")
              && QFileInfo(projects_->DataDirectory()).canonicalFilePath() == QFileInfo(lab_.filePath("profile")).canonicalFilePath(),
              "Restart fixture requires its dedicated profile");
        check(projects_->OpenProject(lab_.filePath("ParcelCapacity"), error), error);
        project_ = projects_->ActiveProjectId();
        if (!resume_) {
            check(sessions_->Sessions(project_).size() == 1, "Expected a fresh project");
            check(sessions_->CreateChildSession(project_, "Packing", "Develop the Packing package", "Packing", error), error);
        }
        for (const auto& s : sessions_->Sessions(project_)) {
            if (s.parentSessionId.isEmpty()) lead_ = s.id;
            else if (s.name == "Packing" && s.relativeDirectories == QStringList{"Packing"}) worker_ = s.id;
        }
        check(!lead_.isEmpty() && !worker_.isEmpty() && projects_->CollaborationMode(project_) == ProjectCollaborationMode::Serial,
              "Missing the original serial project or its assignments");
        if (!resume_) {
            check(sessions_->SelectSession(project_, lead_, error), error);
            check(sessions_->Send(lead_, qEnvironmentVariable("AGENT_RESTART_GOAL"), error), error);
        }
    }

    void finish(const QString& filename, QJsonObject receipt) {
        receipt.insert("project", project_);
        receipt.insert("lead", lead_);
        receipt.insert("worker", worker_);
        QSaveFile file(lab_.filePath(filename));
        const auto bytes = QJsonDocument(receipt).toJson();
        check(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit(), file.errorString());
        QApplication::quit();
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (lab_.exists("stop")) { QApplication::quit(); return; }
        if (project_.isEmpty()) { open(); return; }
        const auto orders = tickets_->Requests(project_, lead_);
        check(orders.size() <= 1, "Duplicate dispatch");
        // Startup can briefly expose a saved pre-recovery error. Only an idle, stable
        // terminal state ends the trial, leaving the phase, owner and reason as evidence.
        QString reason, stoppedOwner;
        for (const auto& owner : {worker_, lead_}) {
            const auto chat = sessions_->Conversation(owner);
            if (chat.busy || !chat.executionPhase.isEmpty()) continue;
            for (const auto& job : sessions_->CollaborationWork(owner)) {
                if (job.phase != "blocked") continue;
                reason = QStringLiteral("Ticket #%1 (%2): %3").arg(job.number).arg(job.kind, job.detail);
                break;
            }
            if (reason.isEmpty() && !chat.error.isEmpty()) reason = chat.error;
            if (reason.isEmpty() && owner == lead_ && !resume_ && orders.isEmpty() && !chat.lastTurnId.isEmpty())
                reason = "Coordinator ended its turn without creating a work order";
            if (!reason.isEmpty()) { stoppedOwner = owner; break; }
        }
        if (!orders.isEmpty() && orders.first().status == "withdrawn") reason = "Work order was withdrawn";
        if (reason != lastStopReason_) { lastStopReason_ = reason; stoppedSince_.start(); }
        if (!reason.isEmpty() && stoppedSince_.elapsed() >= 2000) {
            finish(resume_ ? "blocked-resume.json" : "blocked-fresh.json", {{"owner", stoppedOwner}, {"detail", reason}});
            return;
        }
        if (orders.isEmpty()) return;
        const auto& order = orders.first();
        check(order.requesterId == lead_ && order.responderId == worker_, "Wrong ticket owner");
        if (resume_) {
            if (order.status == "signed" && !sessions_->Conversation(lead_).busy)
                finish("finished.json", {{"ticket", order.number}});
            return;
        }
        for (const auto& record : tools_->Records(worker_)) {
            const auto& c = record.call;
            if (c.name != "ticket_build" || record.status != "completed" || c.ticketNumber != order.number) continue;
            check(order.status == "accepted" && sessions_->Conversation(worker_).busy, "Build checkpoint missed its live execution turn");
            finish("checkpoint.json", {{"ticket", c.ticketNumber}, {"revision", c.ticketRevision}, {"workspace", record.workspaceId},
                                       {"thread", c.threadId}, {"turn", c.turnId}, {"call", c.callId}});
            return;
        }
    }
};
}
AgentViewInstance(LiveTicketRestartView)
