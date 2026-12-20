#include "DispatchFixtureAdapter.h"
#include "ICollaborationModule.h"
#include "IProjectExecutionModule.h"
#include "IProjectModule.h"
#include "ISessionModule.h"

#include <QAbstractButton>
#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonObject>
#include <QLabel>
#include <QMainWindow>
#include <cstdio>
#include <stdexcept>

namespace {
void check(bool ok, const QString& error) {
    if (!ok) throw std::runtime_error(error.toStdString());
}

class ProjectModeView final : public AgentApp::IAgentView {
    IProjectModule* projects_ = nullptr;
    IProjectExecutionModule* execution_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    ICollaborationModule* collaboration_ = nullptr;
    DispatchFixtureAdapter* adapter_ = nullptr;
    QMainWindow* window_ = nullptr;
    QComboBox* selector_ = nullptr;
    QString main_, a_, b_, c_, otherProject_, otherMain_, otherOwner_;
    QDir workspace_;
    bool restoredDirectory_ = false, sawTransientFailure_ = false;
    bool holdingReviewTail_ = false, checkedReviewTail_ = false;
    QString disconnectedTurn_;
    const QString pass_ = qEnvironmentVariable("AGENT_DISPATCH_PASS");
    QElapsedTimer clock_, settle_;
    int step_ = 0;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        adapter_ = api->GetAgentModule<DispatchFixtureAdapter>("CodexAdapterModule");
        return adapter_ && AgentGetModule(api,projects_,ProjectModule) && AgentGetModule(api,sessions_,SessionModule) &&
               AgentGetModule(api,collaboration_,CollaborationModule) && AgentGetModule(api,execution_,ProjectExecutionModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        for (auto* top : QApplication::topLevelWidgets()) if ((window_ = qobject_cast<QMainWindow*>(top))) break;
        check(window_, "Missing window");
    }
    void BeginScenario() {
        selector_ = window_->findChild<QComboBox*>("globalExecutionMode");
        check(selector_ && selector_->isEnabled(), "Missing project mode selector");
        for (const auto& project : projects_->Projects()) if (project.id == "p") workspace_ = QDir(project.path);
        QString error;
        if (pass_ == "toggle") {
            check(projects_->ExecutionMode() == ProjectCollaborationMode::Serial && selector_->currentText() == QStringLiteral("串行"),
                  "Legacy project did not default to serial");
            check(workspace_.mkdir("worker-a"),"Could not create the isolated worker directory");
            check(workspace_.mkpath("Output/.agentapp-scratch/active"),"Could not create scratch fixture");
            for (const QString path : {"Output/.agentapp-scratch","Output/.agentapp-scratch/active"}) {
                const auto count = sessions_->Sessions("p").size();
                error.clear();
                check(!sessions_->CreateChildSession("p","Hidden","Private task",path,error) &&
                      !error.isEmpty() && sessions_->Sessions("p").size() == count,
                      "Scratch directory became a session assignment");
            }
            error.clear();
            for (const QString name : {"A","B","C"})
                check(sessions_->CreateChildSession("p",name,name,name == "A" ? "worker-a" : ".",error),error);
        }
        for (const auto& session : sessions_->Sessions("p")) {
            if (session.parentSessionId.isEmpty()) main_ = session.id;
            else if (session.name == "A") a_ = session.id;
            else if (session.name == "B") b_ = session.id;
            else if (session.name == "C") c_ = session.id;
        }
        check(!main_.isEmpty() && !a_.isEmpty() && !b_.isEmpty() && !c_.isEmpty(), "Missing sessions");
        if (pass_ == "toggle") checkManualRecheck();
        if (pass_ == "restore") adapter_->FailNextResume(a_);
        clock_.start();
        settle_.start();
    }
    void checkManualRecheck() {
        auto* button = window_->findChild<QAbstractButton*>("recheckExecution");
        auto* counts = window_->findChild<QLabel*>("globalExecutionCount");
        check(counts && button && !button->isVisible(), "Recheck should be hidden without recovering work");
        execution_->SetRecoveryHandler({});
        execution_->Remember("p",a_,a_,"old-thread","old-turn");
        int starts = 0;
        check(execution_->Acquire("p",b_,b_,"waiting-thread",[&]{ ++starts; },{}), "Cannot queue waiting owner");
        QCoreApplication::processEvents();
        check(button->isVisible() && !button->isEnabled() && !starts &&
              button->toolTip().contains(QStringLiteral("核对服务不可用")) &&
              execution_->Work("p").first().recovery == ProjectExecutionWork::Recovery::Unavailable,
              "Missing recovery service should prevent manual retries");
        check(counts->text().contains(QStringLiteral("待核对 1")) && counts->text().contains(QStringLiteral("排队 1")) &&
              button->toolTip().contains("old-thread") && button->toolTip().contains("old-turn"),
              "Recovery count or original thread and turn missing from the workbench");

        // Capture only synchronous requests from the click, never the periodic recovery poll.
        QList<ProjectExecutionWork> requests;
        execution_->SetRecoveryHandler([&](const auto& work){ requests.append(work); return true; });
        QCoreApplication::processEvents();
        check(button->isEnabled() && execution_->Work("p").first().recovery == ProjectExecutionWork::Recovery::Reconcile &&
              button->toolTip().contains(QStringLiteral("可重新核对")) && requests.isEmpty(),
              "Registering the recovery handler did not enable recheck");
        button->click();
        execution_->SetRecoveryHandler({});
        check(requests.size() == 1, "Recheck did not immediately query exactly one recovering owner");
        const auto& work = requests.first();
        check(work.projectId == "p" && work.actor == a_ && work.owner == a_ && work.threadId == "old-thread" &&
              work.turnId == "old-turn" && work.phase == "recovering", "Recheck queried the wrong submission");
        execution_->Reconcile(work.projectId,work.owner,work.actor,work.threadId,{},{"unrelated-turn"});
        QCoreApplication::processEvents();
        const auto held = execution_->Work("p");
        check(!starts && button->isVisible() && held.size() == 2 && held.first().phase == "recovering" &&
              held.last().phase == "queued", "Manual recheck released unconfirmed work");

        execution_->Reconcile(work.projectId,work.owner,work.actor,work.threadId,{},{work.turnId});
        QCoreApplication::processEvents();
        check(starts == 1 && !button->isVisible() && !counts->text().contains(QStringLiteral("待核对")),
              "Confirmed recovery did not hide recheck and admit the waiting owner");
        execution_->Release(b_,{});
        QCoreApplication::processEvents();
        check(starts == 1 && execution_->Work({}).isEmpty(), "Manual recovery left work in the queue");
    }
    void choose(ProjectCollaborationMode mode) {
        const int index = selector_->findText(mode == ProjectCollaborationMode::Parallel ? QStringLiteral("并行") : QStringLiteral("串行"));
        check(index >= 0, "Missing selector option");
        selector_->setCurrentIndex(index);
        check(QMetaObject::invokeMethod(selector_,"activated",Qt::DirectConnection,Q_ARG(int,index)), "Could not activate selector");
        check(projects_->ExecutionMode() == mode, "UI did not update project mode");
    }
    void create(const QString& owner, int number) {
        CollaborationRequest result;
        QString error;
        check(collaboration_->Create("p",main_,owner,QStringLiteral("Work %1").arg(number),"Deliver evidence",{},
                                     "create-" + QString::number(number),result,error),error);
        check(result.number == number,"Unexpected request ID");
    }
    CollaborationRequest request(qint64 number) const {
        for (const auto& r : collaboration_->Requests("p",main_)) if (r.number == number) return r;
        throw std::runtime_error("Missing request");
    }
    void transition(qint64 number, const QString& actor, const QString& action) {
        const auto r = request(number);
        const auto note = action == "deliver" ? QStringLiteral("Verified fixture artifact") : QString{};
        CollaborationRequest result;
        QString error;
        check(collaboration_->Apply("p",actor,number,r.revision,action,note,{},action + QString::number(number),result,error),error);
    }
    void finish() {
        step_ = -1;
        std::printf("Verified automatic collaboration %s\n",pass_.toUtf8().constData());
        window_->close();
    }
    void toggle() {
        QString error;
        if (step_ == 0) {
            create(a_,1);
            create(b_,2);
            ++step_;
        } else if (step_ == 1 && sessions_->Conversation(a_).canInterrupt) {
            if (settle_.elapsed() < 300) return;
            check(adapter_->Turns(b_).isEmpty() && request(2).status == "accepted","Serial project started both workers");
            if (disconnectedTurn_.isEmpty()) {
                disconnectedTurn_ = sessions_->Conversation(a_).lastTurnId;
                check(!disconnectedTurn_.isEmpty(),"Missing original turn");
                adapter_->FailNextResume(a_);
                adapter_->DisconnectActive(a_);
                const auto work = sessions_->CollaborationWork(a_);
                check(!work.isEmpty() && work.first().phase == "running" && work.first().turnId == disconnectedTurn_,
                      "Transport loss marked a live dispatch as failed");
                return;
            }
            check(adapter_->ResumeCount(a_) == 2 && adapter_->Turns(a_).size() == 1 &&
                  sessions_->Conversation(a_).lastTurnId == disconnectedTurn_,
                  "A temporary resume failure admitted a duplicate or lost the original turn");
            choose(ProjectCollaborationMode::Parallel);
            const QDir data(projects_->DataDirectory());
            auto parent = data;
            check(parent.cdUp(), "Cannot locate fixture parent");
            const auto other = parent.absoluteFilePath("other");
            check(parent.mkpath("other"), "Cannot create second project");
            const auto file = data.absoluteFilePath("projects.json");
            const auto count = projects_->Projects().size();
            check(QFileInfo(file).isFile(), "Expected a regular file in the test profile");
            for (const auto& invalid : {data.absoluteFilePath("../other"), file,
                                        workspace_.absoluteFilePath("Output/.agentapp-scratch"),
                                        workspace_.absoluteFilePath("Output/.agentapp-scratch/active")}) {
                check(QFileInfo::exists(invalid),"Expected an existing invalid target");
                error.clear();
                check(!projects_->OpenProject(invalid,error) && !error.isEmpty() &&
                      projects_->ActiveProjectId() == "p" && projects_->Projects().size() == count,
                      "Invalid project root changed the project list or selection");
            }
            error.clear();
            check(projects_->OpenProject(other,error),error);
            otherProject_ = projects_->ActiveProjectId();
            check(projects_->ExecutionMode() == ProjectCollaborationMode::Parallel &&
                  selector_->currentText() == QStringLiteral("并行"),"New project inherited a different project's setting");
            otherMain_ = sessions_->ActiveSessionId(otherProject_);
            check(sessions_->CreateChildSession(otherProject_,"Other owner","Test independent project",".",error),error);
            otherOwner_ = sessions_->ActiveSessionId(otherProject_);
            check(projects_->SelectProject("p",error) && selector_->currentText() == QStringLiteral("并行"),"Project preference lost on selection");
            ++step_;
        } else if (step_ == 2 && sessions_->Conversation(b_).canInterrupt) {
            check(sessions_->Conversation(a_).canInterrupt,"Switching to parallel interrupted A");
            choose(ProjectCollaborationMode::Serial);
            create(c_,3);
            CollaborationRequest independent;
            check(collaboration_->Create(otherProject_,otherMain_,otherOwner_,"Independent work","Report result",{},
                                         "independent",independent,error) && independent.number == 4,error);
            transition(1,a_,"deliver"); // A still owns its live model turn after persisting delivery R1.
            transition(2,b_,"deliver");
            adapter_->Complete(b_,"B finished");
            settle_.restart();
            ++step_;
        } else if (step_ == 3 && settle_.elapsed() >= 350) {
            check(!sessions_->Conversation(otherOwner_).canInterrupt, "Second project overlapped the draining first project");
            check(sessions_->Conversation(a_).canInterrupt && adapter_->Turns(c_).isEmpty() && adapter_->Turns(main_).isEmpty(),
                  "Serial scheduling overlapped the tail of an execution with a new execution/review");
            const auto independent = collaboration_->Requests(otherProject_,otherMain_).first();
            CollaborationRequest withdrawn;
            check(collaboration_->Apply(otherProject_,otherMain_,4,independent.revision,"withdraw",{},{},"end-test",withdrawn,error),error);

            check(workspace_.rmdir("worker-a"),"Could not simulate a temporarily unavailable empty directory");
            finish();
        }
    }
    void restore() {
        check(projects_->ExecutionMode() == ProjectCollaborationMode::Serial,"Serial mode was lost on restart");
        if (step_ == 0) {
            const auto state = sessions_->Conversation(a_);
            if (!restoredDirectory_) {
                if (state.error.isEmpty() || settle_.elapsed() < 300) return;
                check(adapter_->ResumeCount(a_) == 0 && adapter_->Turns(main_).isEmpty() && adapter_->Turns(c_).isEmpty(),
                      "Failed directory validation released the serial slot");
                check(workspace_.mkdir("worker-a"),"Could not restore the worker directory");
                restoredDirectory_ = true;
            }
            if (state.error.contains("Fixture temporarily refused")) {
                check(adapter_->ResumeCount(a_) == 1 && adapter_->Turns(main_).isEmpty() && adapter_->Turns(c_).isEmpty(),
                      "A transient resume failure released the serial slot or caused an immediate retry loop");
                sawTransientFailure_ = true;
            }
            if (!sessions_->Conversation(a_).canInterrupt || settle_.elapsed() < 300) return;
            check(sawTransientFailure_ && adapter_->ResumeCount(a_) == 2, "The serial worker was not retried after transient failures");
            check(adapter_->Turns(c_).isEmpty() && adapter_->Turns(main_).isEmpty(),"Restart replayed or overlapped the delivered worker");
            adapter_->Complete(a_,"A finished");
            ++step_;
            return;
        }
        int running = 0;
        for (const QString& owner : {main_,a_,b_,c_}) if (sessions_->Conversation(owner).canInterrupt) ++running;
        check(running <= 1,"Serial project overlapped an execution or review");
        if (holdingReviewTail_) {
            check(running == 1 && sessions_->Conversation(main_).canInterrupt, "Signing prematurely released the review turn");
            if (settle_.elapsed() < 250) return;
            adapter_->Complete(main_,"Signed review has now finished");
            holdingReviewTail_ = false;
            checkedReviewTail_ = true;
            return;
        }
        for (const QString& owner : {main_,c_}) {
            if (!sessions_->Conversation(owner).canInterrupt) continue;
            for (const auto& work : sessions_->CollaborationWork(owner)) {
                if (work.phase != "running") continue;
                transition(work.number,owner,work.kind == "review" ? "sign" : "deliver");
                if (work.kind == "review" && !checkedReviewTail_) {
                    holdingReviewTail_ = true;
                    settle_.restart();
                    return;
                }
                adapter_->Complete(owner,"Done");
                return;
            }
        }
        if (request(1).status == "signed" && request(2).status == "signed" && request(3).status == "signed") {
            check(adapter_->Turns(main_).size() == 3 && adapter_->Turns(c_).size() == 1,"Unexpected execution/review count");
            choose(ProjectCollaborationMode::Parallel);
            finish();
        }
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (!selector_) BeginScenario();
        if (step_ < 0) return;
        check(clock_.elapsed() < 15000, QStringLiteral("Mode test timed out in %1 step %2").arg(pass_).arg(step_));
        if (pass_ == "toggle") toggle();
        else if (pass_ == "restore") restore();
        else {
            check(projects_->ExecutionMode() == ProjectCollaborationMode::Parallel &&
                  selector_->currentText() == QStringLiteral("并行"),"Saved parallel preference missing");
            check(adapter_->Turns(main_).size() == 3 && adapter_->Turns(c_).size() == 1,"Completed work was replayed");
            finish();
        }
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(ProjectModeView)
