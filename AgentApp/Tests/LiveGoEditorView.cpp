#include "IApprovalModule.h"
#include "ICollaborationModule.h"
#include "IContextBudgetModule.h"
#include "IProjectExecutionModule.h"
#include "IProjectModule.h"
#include "ISessionModule.h"

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <stdexcept>

namespace {
void require(bool ok, const QString& detail) {
    if (!ok) throw std::runtime_error(detail.toStdString());
}

class LiveGoEditorView final : public AgentApp::IAgentView {
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    ICollaborationModule* tickets_ = nullptr;
    IProjectExecutionModule* execution_ = nullptr;
    IContextBudgetModule* budgets_ = nullptr;
    IApprovalModule* approvals_ = nullptr;
    const QDir lab_{qEnvironmentVariable("AGENT_GO_LAB")};
    const bool resumed_ = qEnvironmentVariable("AGENT_GO_PHASE") == "resume";
    QString project_, main_, core_, checks_;
    bool holding_ = false, acquiring_ = false, finished_ = false;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api, projects_, ProjectModule) && AgentGetModule(api, sessions_, SessionModule)
            && AgentGetModule(api, tickets_, CollaborationModule) && AgentGetModule(api, execution_, ProjectExecutionModule)
            && AgentGetModule(api, budgets_, ContextBudgetModule) && AgentGetModule(api, approvals_, ApprovalModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {}
    void Release(AgentApp::AgentViewApi*) noexcept override {}

    void createTicket(bool tests) {
        const auto contract = QStringLiteral("godesk/Core 中的 Directory.Lookup(string) *string 在输入 \"desk\" 时返回指向 \"%1\" 的指针，其他输入返回 nil。")
                                  .arg(qEnvironmentVariable("AGENT_GO_LABEL"));
        const QString task = tests
            ? QStringLiteral("你的目录是 Checks。编辑已存在的 lookup_test.go，使用 package checks_test、import godesk/Core，"
                             "写两个真实 Go 测试 TestKnown 与 TestUnknown，从公开方法验证成功值和未知输入。"
                             "运行本目录已有的 python3 -B verify.py，同一测试应在占位版 TestKnown 失败且 TestUnknown 通过，在实现版二者通过。"
                             "请把真实结果和 Checks/lookup_test.go 交付到本单。由主会话核对测试源码、两次执行的结果与交付快照。")
            : QStringLiteral("你的目录是 Core，目标文件 lookup.go。请读取文件后修改已有的占位方法。"
                             "本单只交付实现。运行 go build . 编译 Core，交付 Core/lookup.go 的真实快照和编译结果。"
                             "主会话验收时核对快照中的分支、常量和公开签名，以及本单实际编译结果。Checks 工单负责独立测试。");
        QString error;
        QString thread;
        for (const auto& s : sessions_->Sessions(project_)) if (s.id == main_) thread = s.threadId;
        require(!thread.isEmpty(), "The fixture coordinator has no thread");
        const CollaborationOrigin origin{thread, "fixture-lookup-contract", contract};
        CollaborationRequest ticket;
        require(tickets_->Create(project_, main_, tests ? checks_ : core_, tests ? "Lookup tests" : "Implement Lookup",
                                 contract + task, {}, tests ? "lab-checks" : "lab-core", ticket, error, 0, 0, origin), error);
    }

    void open() {
        QString error;
        require(projects_->OpenProject(lab_.filePath("GoDesk"), error), error);
        project_ = projects_->ActiveProjectId();
        require(projects_->CollaborationMode(project_) == ProjectCollaborationMode::Serial, "Expected serial project");
        if (!resumed_) {
            for (const auto& name : {QStringLiteral("Core"), QStringLiteral("Checks")}) {
                require(sessions_->CreateChildSession(project_, name, name == "Core" ? "Implement Lookup" : "Test Lookup",
                                                      name, error), error);
            }
        }
        for (const auto& s : sessions_->Sessions(project_)) {
            if (s.parentSessionId.isEmpty()) main_ = s.id;
            else if (s.name == "Core") core_ = s.id;
            else if (s.name == "Checks") checks_ = s.id;
        }
        require(!main_.isEmpty() && !core_.isEmpty() && !checks_.isEmpty(), "Missing original session identities");
        for (const auto& id : {main_, core_, checks_}) {
            const auto role = id == main_ ? AgentContextRole::ProjectLead : AgentContextRole::ComponentLead;
            if (!resumed_) require(budgets_->SetTarget(id, 32768, error, role), error);
            require(budgets_->Snapshot(id, role).targetTokens == 32768, "Expected 32K per Agent");
        }
        if (!resumed_) require(sessions_->SelectSession(project_, main_, error), error);
    }

    void done(const QString& file, const QJsonObject& evidence) {
        QFile receipt(lab_.filePath(file));
        require(receipt.open(QIODevice::WriteOnly), receipt.errorString());
        const auto bytes = QJsonDocument(evidence).toJson();
        require(receipt.write(bytes) == bytes.size() && receipt.flush(), receipt.errorString());
        finished_ = true;
        QApplication::quit();
    }

    void Update(AgentApp::AgentViewApi*) override {
        if (finished_) return;
        if (project_.isEmpty()) { open(); return; }
        for (const auto& owner : {core_, checks_, main_}) {
            for (const auto& pending : approvals_->Pending(owner)) {
                QString error;
                require(approvals_->Decide(owner, pending.requestId, false, error), error);
            }
            for (const auto& job : sessions_->CollaborationWork(owner))
                require(job.phase != "blocked", QStringLiteral("Ticket #%1 blocked: %2").arg(job.number).arg(job.detail));
        }
        CollaborationRequest dev, qa;
        for (const auto& t : tickets_->Requests(project_, main_)) {
            if (t.responderId == core_) dev = t;
            else if (t.responderId == checks_) qa = t;
        }
        if (!resumed_ && !dev.number) {
            for (const auto& s : sessions_->Sessions(project_)) if (s.id == main_ && !s.threadId.isEmpty()) createTicket(false);
            return;
        }
        if (dev.status != "signed") return;
        if (!resumed_ && !qa.number) {
            // A transient reservation keeps the real QA turn waiting until the desktop restarts.
            // Never submit this reservation to Codex or persist a fictitious model turn.
            if (!acquiring_ && execution_->Work(project_).isEmpty()) {
                acquiring_ = true;
                require(execution_->Acquire(project_, main_, "go-lab-restart-gate", {},
                                            [this] { holding_ = true; }, [] {}), "Cannot hold restart gate");
            }
            if (holding_) createTicket(true);
            return;
        }
        if (!qa.number) return;
        const QJsonObject identities{{"project", project_}, {"coordinator", main_}, {"developer", core_}, {"tester", checks_},
                                     {"developmentTicket", dev.number}, {"testTicket", qa.number}};
        if (!resumed_) {
            if (qa.status != "accepted") return;
            bool waiting = false;
            for (const auto& work : execution_->Work(project_))
                if (work.actor == checks_ && work.phase == "queued" && work.turnId.isEmpty()) waiting = true;
            for (const auto& s : sessions_->Sessions(project_)) {
                if (s.id != checks_ || s.threadId.isEmpty() || !waiting) continue;
                for (const auto& job : sessions_->CollaborationWork(checks_)) {
                    if (job.number == qa.number && job.phase == "queued" && job.turnId.isEmpty()) {
                        auto record = identities;
                        record["provisionalThread"] = s.threadId;
                        done("waiting.json", record);
                        return;
                    }
                }
            }
        } else if (qa.status == "signed" && !sessions_->Conversation(main_).busy) {
            done("finished.json", identities);
        }
    }
};
}
AgentViewInstance(LiveGoEditorView)
