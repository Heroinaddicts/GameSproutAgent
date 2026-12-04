#include "ICollaborationModule.h"
#include "IAgentRunModule.h"
#include "IProjectModule.h"
#include "IProjectExecutionModule.h"
#include "ISessionModule.h"

#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <algorithm>
#include <cstdio>
#include <stdexcept>

namespace {
void check(bool ok, const QString& message) {
    if (!ok) throw std::runtime_error(message.toStdString());
}

class LiveParcelLabView final : public AgentApp::IAgentView {
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    ICollaborationModule* requests_ = nullptr;
    IAgentRunModule* runs_ = nullptr;
    IProjectExecutionModule* execution_ = nullptr;
    const QString directory_ = qEnvironmentVariable("AGENT_LAB_DIRECTORY");
    const bool parallel_ = qEnvironmentVariable("AGENT_LAB_MODE") == "parallel";
    QString project_, main_, manualOwner_;
    QElapsedTimer elapsed_;
    int peak_ = 0, childPeak_ = 0, projectPeak_ = 0;
    quint64 subscription_ = 0;
    bool started_ = false, delegated_ = false, manualSent_ = false, manualQueued_ = false;
    bool parentYielded_ = false, finished_ = false;

    void observe(const QString& project) {
        if (project != project_) return;
        int occupied = 0;
        for (const auto& entry : execution_->Work(project)) {
            if (entry.phase == "starting" || entry.phase == "running" || entry.phase == "recovering") ++occupied;
            if (delegated_ && entry.actor == main_ && entry.phase == "yielded") parentYielded_ = true;
            if (manualSent_ && entry.actor == manualOwner_ && entry.phase == "queued") manualQueued_ = true;
        }
        projectPeak_ = std::max(projectPeak_, occupied);
    }

    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api, projects_, ProjectModule) && AgentGetModule(api, sessions_, SessionModule)
            && AgentGetModule(api, requests_, CollaborationModule) && AgentGetModule(api, runs_, AgentRunModule)
            && AgentGetModule(api, execution_, ProjectExecutionModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void Update(AgentApp::AgentViewApi*) override {
        if (finished_) return;
        if (!started_) {
            started_ = true;
            elapsed_.start();
            QString error;
            check(projects_->OpenProject(QDir(directory_).filePath("ParcelLab"), error), error);
            project_ = projects_->ActiveProjectId();
            subscription_ = execution_->Subscribe([this](const QString& id) { observe(id); });
            main_ = sessions_->ActiveSessionId(project_);
            check(!main_.isEmpty() && projects_->CollaborationMode(project_) == ProjectCollaborationMode::Serial,
                  "Expected a new project with a main session in serial mode");
            if (parallel_) check(projects_->SetCollaborationMode(project_, ProjectCollaborationMode::Parallel, error), error);
            for (const QString component : {QStringLiteral("Packing"), QStringLiteral("Shipping")}) {
                check(sessions_->CreateChildSession(project_, component, "Parcel rules", component, error), error);
                const auto owner = sessions_->ActiveSessionId(project_);
                if (component == "Packing") manualOwner_ = owner;
                CollaborationRequest ticket;
                const auto acceptance = QStringLiteral("这是独立的 ParcelLab 小项目。只在 %1 目录工作。读取 specification.txt 并把 rule.py 中 "
                    "amount(n) 的占位实现改为规范给出的算式。无需安装依赖。交付请附上已修改的 %1/rule.py 快照，"
                    "说明 amount(7) 的结果。主会话请打开该版本，核对算式再签收。").arg(component);
                check(requests_->Create(project_, main_, owner, component + " amount", acceptance, {},
                                       "parcel-" + component, ticket, error), error);
            }
            check(sessions_->SelectSession(project_, main_, error), error);
            return;
        }
        int active = 0;
        for (const auto& session : sessions_->Sessions(project_)) {
            const auto chat = sessions_->Conversation(session.id);
            if (chat.canInterrupt && sessions_->CollaborationTurn(session.id, chat.lastTurnId).number) ++active;
            for (const auto& work : sessions_->CollaborationWork(session.id))
                check(work.phase != "blocked", QStringLiteral("#%1 %2").arg(work.number).arg(work.detail));
        }
        peak_ = std::max(peak_, active);
        check(parallel_ || projectPeak_ <= 1, "Two agents held the serial project at once");
        check(parallel_ || peak_ <= 1, "Serial collaboration overlapped turns");
        check(elapsed_.elapsed() < 1800000, "Timed out waiting for two signed deliveries");
        const auto tickets = requests_->Requests(project_, main_);
        if (tickets.size() != 2) return;
        for (const auto& ticket : tickets) {
            if (ticket.status != "signed") return;
            check(ticket.deliveryVersion > 0 && ticket.history.last().actorId == main_, "Missing coordinator receipt");
        }
        check(parallel_ ? peak_ >= 2 : peak_ == 1, "Expected execution overlap was not observed");
        if (!delegated_) {
            if (sessions_->Conversation(main_).busy) return;
            QString error;
            check(sessions_->Send(main_, QStringLiteral("请在一次 delegate_tasks 调用中创建两个只读子 Agent。"
                "第一个读取 Packing/specification.txt，第二个读取 Shipping/specification.txt。kind 都填 read，"
                "budget 留空使用职责默认值。要求各自回报实际读到的算式和源文件路径。主 Agent 收到两个回执就结束。"), error), error);
            delegated_ = true;
            return;
        }
        const auto children = runs_->Records(main_);
        int childActive = 0, completed = 0;
        for (const auto& run : children) {
            if (!run.threadId.isEmpty() && (run.status == "running" || run.status == "starting")) ++childActive;
            if (run.status == "completed") ++completed;
            check(run.status != "failed" && run.status != "cancelled" && run.status != "interrupted",
                  "Child agent failed: " + run.result.left(300));
        }
        childPeak_ = std::max(childActive, childPeak_);
        check(parallel_ || childPeak_ <= 1, "Serial child agents overlapped");
        if (childActive && !manualSent_) {
            manualSent_ = true;
            QString error;
            check(sessions_->Send(manualOwner_, QStringLiteral("本轮只回复 PARCEL-CHECKED。"), error), error);
        }
        if (sessions_->Conversation(main_).busy || sessions_->Conversation(manualOwner_).busy) return;
        check(children.size() == 2 && completed == 2, "Coordinator did not delegate and collect both real results");
        check(childPeak_ == (parallel_ ? 2 : 1), "Unexpected real child-agent concurrency");
        check(manualSent_ && (parallel_ || (manualQueued_ && parentYielded_)), "Missing cross-session queue or parent yield");
        const auto manual = sessions_->Conversation(manualOwner_).messages;
        check(!manual.isEmpty() && manual.last().role == "assistant" && manual.last().text.contains("PARCEL-CHECKED"),
              "Queued manual request did not finish on its own session");
        QFile evidence(QDir(directory_).filePath("execution.json"));
        check(evidence.open(QIODevice::WriteOnly), "Cannot open execution evidence");
        evidence.write(QJsonDocument(QJsonObject{{"peakActiveTurns", peak_},{"peakActiveChildren", childPeak_},
                                                {"peakProjectAgents", projectPeak_},{"manualQueued", manualQueued_},
                                                {"parentYielded", parentYielded_},
                                                {"elapsedMs", elapsed_.elapsed()}}).toJson());
        evidence.close();
        finished_ = true;
        std::puts("Verified live ParcelLab collaboration");
        QApplication::quit();
    }
    void LaunchFinished(AgentApp::AgentViewApi*) override {}
    void Release(AgentApp::AgentViewApi*) override {
        if (subscription_) execution_->Unsubscribe(subscription_);
    }
};
}
AgentViewInstance(LiveParcelLabView)
