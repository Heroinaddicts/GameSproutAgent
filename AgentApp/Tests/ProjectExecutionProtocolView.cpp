#include "IAgentRunModule.h"
#include "IAgentHistory.h"
#include "IAgentTaskModule.h"
#include "IApprovalModule.h"
#include "IChangeSetModule.h"
#include "ICodexAdapterModule.h"
#include "ICollaborationModule.h"
#include "IProjectExecutionModule.h"
#include "IProjectModule.h"
#include "IProjectSetup.h"
#include "ISessionModule.h"
#include "IToolRunModule.h"
#include "RequirementChecks.h"
#include "SkillSlotRecovery.h"
#include "SessionTreeDriver.h"
#include <QComboBox>
#include <QAction>
#include <QKeyEvent>
#include <QPlainTextEdit>
#include <QListWidget>
#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QMainWindow>
#include <QPushButton>
#include <QSaveFile>
#include <QScrollBar>
#include <QSlider>
#include <QTextBlock>
#include <QTextBrowser>
#include <QUrl>
#include <algorithm>
#include <cstdio>
#include <stdexcept>

namespace {
void check(bool ok, const QString& why) { if (!ok) throw std::runtime_error(why.toStdString()); }

class ProjectExecutionProtocolView final : public AgentApp::IAgentView {
    ISessionModule* sessions_ = nullptr;
    ISessionDispatchReceipts* receipts_ = nullptr;
    IProjectModule* projects_ = nullptr;
    IProjectExecutionModule* execution_ = nullptr;
    ICollaborationModule* collaboration_ = nullptr;
    IAgentTaskModule* tasks_ = nullptr;
    IAgentRunModule* runs_ = nullptr;
    ICodexAdapterModule* adapter_ = nullptr;
    IToolRunModule* tools_ = nullptr;
    IApprovalModule* approvals_ = nullptr;
    IChangeSetModule* changes_ = nullptr;
    QByteArray mappedPhase_;
    QDir run_{qEnvironmentVariable("AGENT_PROTOCOL_DIR")};
    QElapsedTimer clock_;
    QString main_, firstChild_, secondChild_, phaseError_;
    QString coordinatorThread_;
    QSet<QString> observed_;
    QString firstApproval_;
    quint64 subscription_ = 0, verificationSubscription_ = 0;
    int step_ = 0;
    qsizetype outputStep_ = 0;
    bool resumedExportSent_ = false;
    bool reopenedDirect_ = false;
    bool interruptSent_ = false;
    bool updatingRoots_ = false;
    bool Initialize(AgentApp::AgentViewApi* api) override {
        QFile phase(run_.filePath("mapped-phase"));
        if (phase.exists()) {
            if (!phase.open(QIODevice::ReadOnly) || !AgentGetModule(api,changes_,ChangeSetModule)) return false;
            mappedPhase_ = phase.readAll();
        }
        receipts_ = api->GetAgentModule<ISessionDispatchReceipts>("SessionModule");
        return receipts_ && AgentGetModule(api,projects_,ProjectModule) && AgentGetModule(api,sessions_,SessionModule) &&
               AgentGetModule(api,execution_,ProjectExecutionModule) &&
               AgentGetModule(api,collaboration_,CollaborationModule) && AgentGetModule(api,tasks_,AgentTaskModule) &&
               AgentGetModule(api,runs_,AgentRunModule) && AgentGetModule(api,adapter_,CodexAdapterModule) &&
               AgentGetModule(api,tools_,ToolRunModule) && AgentGetModule(api,approvals_,ApprovalModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        for (const auto& s : sessions_->Sessions("p")) if (s.parentSessionId.isEmpty()) main_ = s.id;
        check(!main_.isEmpty(), "No project coordinator");
        if (changes_ || qEnvironmentVariableIsSet("AGENT_SPEC_PHASE") || qEnvironmentVariableIsSet("AGENT_TICKET_INTEGRITY") ||
            qEnvironmentVariable("AGENT_PROTOCOL_CASE")=="native-skills") {
            clock_.start();
            return;
        }
        if (qEnvironmentVariableIsSet("AGENT_DIRECT_WORKFLOW")) {
            if (qEnvironmentVariable("AGENT_DIRECT_WORKFLOW") == "coordinator-output") {
                QString error;
                if (sessions_->Sessions("p").size() == 1)
                    check(sessions_->CreateChildSession("p","Service","Maintain parcel rules","Service",error),error);
                const auto members = sessions_->Sessions("p");
                check(std::any_of(members.cbegin(),members.cend(),[this](const AgentSession& member) {
                    return member.parentSessionId == main_ && !member.responsibility.isEmpty() &&
                           !member.relativeDirectories.isEmpty();
                }),"Missing configured coordinator peer");
                check(sessions_->SelectSession("p",main_,error),error);
            } else if (qEnvironmentVariable("AGENT_ACCEPTANCE_PHASE")=="handoff-restart") {
                check(sessions_->Sessions("p").size()==2,"Lost the assigned verifier");
            } else check(sessions_->Sessions("p").size() == 1,"Unexpected peer");
            clock_.start();
            return;
        }
        QString error;
        check(sessions_->ConfigureChildSessionWithDirectories("a", "Session a", "Maintain parcel rules",
                                                              {"Service","Common"}, error), error);
        subscription_ = execution_->Subscribe([this](const QString& project) {
            int holders = 0;
            for (const auto& w : execution_->Work({})) {
                observed_.insert(w.actor + "/" + w.phase);
                if (w.phase == "starting" || w.phase == "running" || w.phase == "recovering") ++holders;
            }
            if (holders > 1 && projects_->ExecutionMode() == ProjectCollaborationMode::Serial)
                phaseError_ = "Multiple holders in serial project " + project;
        });
        clock_.start();
        if (qEnvironmentVariable("AGENT_PROTOCOL_CASE") == "output-routing")
            check(sessions_->SelectSession("p","b",error),error);
    }
    bool file(const QString& name) const { return run_.exists(name); }
    QString outputFile(const QString& path) const {
        const auto prefix = QStringLiteral("@output/");
        check(path.startsWith(prefix), "Missing output prefix on tool receipt");
        return "p/Output/" + path.sliced(prefix.size());
    }
    bool published(const QString& callId) const {
        for (const auto& record : tools_->Records("b")) {
            const auto& call = record.call;
            if (call.callId != callId || call.name != "create_file" || record.status != "completed") continue;
            return call.outputDirectory == run_.filePath("p/Output") &&
                   file(outputFile(call.arguments.value("path").toString()));
        }
        return false;
    }
    void allow(const QString& name) {
        QFile f(run_.filePath(name)); check(f.open(QIODevice::WriteOnly), "Cannot signal "+ name);
    }
    void send(const QString& agent, const QString& input) {
        QString err;
        check(sessions_->Send(agent,input,err),err);
    }
    QString phase(const QString& agent, const QString& project = "p") const {
        for (const auto& w : execution_->Work(project)) if (w.actor == agent) return w.phase;
        return {};
    }
    QString task(const QString& name) const {
        for (const auto& t : tasks_->Records("a")) if (t.spec.title == name) return t.id;
        return {};
    }
    QString status(const QString& id) const {
        for (const auto& r : runs_->Records("a")) if (r.taskId == id) return r.status;
        return {};
    }
    QString reviewStatus(const QString& thread, const QString& turn, const QString& id) const {
        for (const auto& r : approvals_->Records("a"))
            if (r.threadId == thread && r.turnId == turn && r.callId == id && r.kind == "autoReview") return r.status;
        return {};
    }
    void nativeReview() {
        const auto turn = sessions_->Conversation("a").lastTurnId;
        const auto first = reviewStatus("thread-a",turn,"shared-review");
        const auto second = reviewStatus("thread-a",turn,"second-review");
        const auto human = approvals_->Pending("a");
        const auto child = task("nativeChild");
        QString error;
        if (step_ == 0) {
            send("a","nativeGate");
        } else if (step_ == 1 && first == "inProgress" && second == "inProgress" && file("approval-ready")) {
            if (firstApproval_.isEmpty()) {
                check(human.size()==1,"Resolving one RPC withdrew or duplicated the shared approval");
                firstApproval_ = human.first().requestId;
                check(approvals_->Decide("a",firstApproval_,true,error),error);
                return;
            }
            if (human.isEmpty()) return;
            check(human.size()==1 && file("human-accepted") && human.first().requestId != firstApproval_ &&
                  !approvals_->Decide("a",firstApproval_,true,error) && approvals_->Pending("a").size() == 1,
                  "An expired approval authorized a retry of the same native item");
            send("b","reviewHolder");
            allow("dispatch-nativeGate");
        } else if (step_ == 2 && !child.isEmpty() && phase("b") == "queued") {
            check(phase("a") == "running" && phase(child) == "queued","Parent yielded during native review");
            allow("deny-parent-review");
        } else if (step_ == 3 && first == "denied") {
            check(second == "inProgress" && human.size() == 1 && phase("a") == "running" && !file("started-reviewHolder"),
                  "Finishing the first review woke another actor");
            check(approvals_->Decide("a",human.first().requestId,false,error),error);
        } else if (step_ == 4 && human.isEmpty() && file("human-declined")) {
            check(phase("a") == "running" && second == "inProgress" && !file("started-reviewHolder"),
                  "The parent yielded while an automatic review was still active");
            allow("timeout-parent-review");
        } else if (step_ == 5 && file("started-reviewHolder")) {
            check(second == "timedOut" && phase("a") == "yielded" && phase(child) == "queued",
                  "Last approval did not release the position");
            allow("allow-reviewHolder");
        } else if (step_ == 6 && file("review-child-read")) {
            const auto work=execution_->Work("p");
            check(status(child)=="running" && phase(child)=="running" && phase("a")=="yielded" &&
                  std::any_of(work.cbegin(),work.cend(),[&](const auto& w){
                      return w.actor==child && w.owner=="a" && w.ephemeral && !w.turnId.isEmpty();
                  }),"Dynamic child lacks its own ephemeral execution identity");
            check(approvals_->Records(child).isEmpty() && approvals_->Pending("a").isEmpty() &&
                  !file("returned-nativeChild"),"Restricted thread acquired a review or resumed its parent");
            for (const auto& r : approvals_->Records("a"))
                check(r.callId!="shared-review" || r.threadId=="thread-a","Child spoofed a parent approval");
            allow("allow-nativeChild");
        } else if (step_ == 7 && file("review-closed") && file("returned-nativeChild")) {
            check(status(child)=="interrupted" && phase(child).isEmpty(),
                  "Closed child retained a slot or reported a successful review");
        } else if (step_ == 8 && execution_->Work("p").isEmpty()) {
            send("a","nativeCancel");
        } else if (step_ == 9 && first == "inProgress") {
            allow("dispatch-nativeCancel");
        } else if (step_ == 10 && phase(task("discardedChild")) == "queued") {
            check(phase("a") == "running","An interrupted reviewer had already yielded");
            check(sessions_->Interrupt("a",error),error);
        } else if (step_ == 11 && execution_->Work("p").isEmpty() && status(task("discardedChild")) == "cancelled") {
            check(!file("started-discardedChild"),"An interrupted review started its pending delegate");
            send("a","nativeDisconnect");
        } else if (step_ == 12 && first == "inProgress") {
            allow("dispatch-nativeDisconnect");
        } else if (step_ == 13 && phase(task("detachedChild")) == "queued") {
            check(phase("a") == "running","The reviewer yielded before transport loss");
            allow("lose-fixture-transport");
        } else if (step_ == 14 && phase("a") == "recovering" && !sessions_->Conversation("a").busy) {
            check(first == "unknown" && status(task("detachedChild")) == "queued" &&
                  !file("started-detachedChild") && !file("returned-detachedChild"),
                  "Losing a review connection guessed a terminal result or executed its pending child");
            std::puts("Verified project execution protocol");
            step_ = -1;
            QApplication::quit();
            return;
        } else return;
        ++step_;
    }
    void requirementRecovery() {
        const auto stage = qEnvironmentVariable("AGENT_SPEC_PHASE");
        QString error;
        auto* requirements = dynamic_cast<IProjectRequirements*>(tasks_);
        check(requirements,"Missing project requirements");
        if (!step_) {
            ++step_;
            check(sessions_->SelectSession("p",main_,error),error);
            if (stage == "seed") {
                QJsonObject saved;
                check(requirements->SaveProjectSpec("p",0,{{"text","original-spec"},{"criteria",QJsonArray{}},
                      {"plan",QJsonArray{}}},saved,error),error);
                send(main_,"Inspect the public version before dispatch");
            }
            return;
        }
        if (stage == "seed") {
            if (!file("seed-in-progress") || phase(main_)!="running") return;
            QJsonObject saved;
            check(requirements->SaveProjectSpec("p",1,{{"text","replacement-spec"},{"criteria",QJsonArray{}},
                  {"plan",QJsonArray{}}},saved,error),error);
            check(collaboration_->Requests("p",main_).isEmpty(),"Seed dispatched before process restart");
        } else {
            if (phase(main_)=="running" && !file("owner-ready-"+stage)) allow("owner-ready-"+stage);
            if (!file("resumed-"+stage)) return;
            const auto tickets = collaboration_->Requests("p",main_);
            if (stage=="missing") check(tickets.isEmpty(),"Missing turn proof granted first dispatch");
            else check(tickets.size()==1 && tickets.first().workflow["specRevision"]==1 &&
                       tickets.first().origin.turnId=="frozen-turn" &&
                       tickets.first().origin.userRequest=="Inspect the public version before dispatch",
                       "Resumed first dispatch lost its original turn or revision");
        }
        std::puts("Verified project execution protocol");
        step_ = -1;
        QApplication::quit();
    }
    void mappedProject() {
        QString error;
        if (mappedPhase_ == "extra-setup" || mappedPhase_ == "extra-mismatch") {
            const auto chat = sessions_->Conversation(main_);
            if (updatingRoots_ || chat.busy || !execution_->Work({}).isEmpty()) return;
            const auto project = projects_->Projects().first();
            if (mappedPhase_ == "extra-setup") {
                check(chat.error.isEmpty(),chat.error);
                if (step_ == 0) {
                    auto* setup = dynamic_cast<IProjectSetup*>(projects_);
                    QFile path(run_.filePath("mapped-extra"));
                    check(setup && path.open(QIODevice::ReadOnly),"Missing additional directory");
                    ProjectSetup edit{project.path,project.name,{}, {},project.outputDirectory};
                    edit.additionalDirectories.append(QString::fromUtf8(path.readAll()));
                    updatingRoots_ = true;
                    setup->SubmitProject("p",edit,qApp,[this](const QString& reason) {
                        updatingRoots_ = false;
                        phaseError_ = reason;
                        if (reason.isEmpty()) ++step_;
                    });
                    return;
                }
                if (step_ == 1) {
                    send(main_,"mapped-extra");
                    ++step_;
                    return;
                }
                if (!file("done-mapped-extra")) return;
            } else {
                AgentProject checked;
                check(project.additionalDirectories.size()==1 && projects_->CheckProjectRoot("p",checked,error),
                      "The local project itself must remain accessible");
                const auto extra = project.additionalDirectories.first();
                check(!project.driveIdentityFor(extra).isEmpty() && QDir::fromNativeSeparators(chat.error).contains(extra),
                      "Restoring an additional directory on a changed share did not report the rejected path");
            }
        } else if (mappedPhase_ == "mismatch") {
            AgentProject ignored;
            check(!projects_->CheckProjectRoot("p",ignored,error) && !error.isEmpty(),"Accepted a changed share");
            QString snapshot;
            error.clear();
            check(!changes_->Capture("p",{"Service/parcel.txt"},snapshot,error) && snapshot.isEmpty() && !error.isEmpty(),
                  "Captured a snapshot on the wrong share");
            for (const auto& id : QStringList{main_,"a"}) {
                error.clear();
                check(!sessions_->Send(id,"wrong-share",error) && !error.isEmpty(),"Submitted on a changed share");
            }
            check(execution_->Work({}).isEmpty(),"Changed share acquired execution");
        } else {
            const bool first = mappedPhase_ == "first";
            check(first || mappedPhase_ == "restart","Invalid mapped project phase");
            const QStringList actors = first ? QStringList{"a","b",main_} : QStringList{"a",main_};
            const QStringList prompts = first ? QStringList{"mapped-component","mapped-output","mapped-assign"}
                                              : QStringList{"mapped-reopen","mapped-history"};
            for (const auto& id : actors) {
                const auto chat = sessions_->Conversation(id);
                check(chat.error.isEmpty(),chat.error);
                if (chat.busy) return;
            }
            if (!execution_->Work({}).isEmpty()) return;
            if (step_ && !file("done-" + prompts.at(step_-1))) return;
            if (step_ < actors.size()) {
                send(actors.at(step_),prompts.at(step_));
                ++step_;
                return;
            }
            if (first && !file("done-review")) return;
            const auto orders = collaboration_->Requests("p",main_);
            check(orders.size()==1 && orders.first().status=="signed" && orders.first().history.size()==4,
                  "Mapped delivery was lost or replayed");
            const auto files = changes_->Files("p",orders.first().history.at(2).snapshotId,error);
            check(error.isEmpty() && files.size()==1 && files.first().path=="Service/parcel.txt" &&
                  files.first().content=="parcel approved\n","Signed snapshot does not match the mapped edit");
            QString snapshot;
            check(!changes_->Capture("p",{"../outside.txt"},snapshot,error) && snapshot.isEmpty() && !error.isEmpty(),
                  "Snapshot escaped the project");
            check(changes_->Capture("p",{files.first().path},snapshot,error) &&
                  snapshot==orders.first().history.at(2).snapshotId,"Live project differs from the signed snapshot");
            const auto project = projects_->Projects().first();
            const auto unc = project.rootDriveIdentity + project.path.mid(2);
            check(unc.startsWith("//") && !projects_->OpenProject(unc,error) && !error.isEmpty() &&
                  projects_->Projects().size()==1,"Raw share path opened as a project");
        }
        std::puts("Verified mapped project");
        step_ = -1;
        QApplication::quit();
    }
    void requirementDispatch() {
        auto* requirements = dynamic_cast<IProjectRequirements*>(tasks_);
        check(requirements,"Missing project requirements");
        const int revision = step_ / 4;
        const auto suffix = QString::number(revision);
        const auto holder = "spec-holder-" + suffix;
        const auto prompt = "spec-request-" + suffix;
        if (step_ == 8) {
            const auto rows = RequirementChecks::page(*requirements,"p")["items"].toArray();
            check(rows.size() == 2,"Two coordinator submissions did not yield two requirements");
            QSet<int> revisions;
            for (const auto& value : rows) {
                const auto row = value.toObject();
                const auto criteria = row["specCriteria"].toArray();
                const auto frozen = row["specRevision"].toInt(-1);
                check(row["status"] == "verifying" && row["needsConfirmation"] == true &&
                      row["tickets"].toArray().size() == 1 && criteria.contains("spec-request-"+QString::number(frozen)) &&
                      RequirementChecks::includes(criteria,"Report the first line"),
                      "Signed report lost its original requirement");
                const auto id = row["id"].toString();
                QString error;
                QJsonObject confirmed;
                check(requirements->ConfirmCriteria("p",id,row["candidateId"].toString(),criteria,error) &&
                      requirements->Requirement("p",id,confirmed,error) && confirmed["status"] == "completed" &&
                      confirmed["needsConfirmation"] == false && confirmed["specRevision"] == frozen,
                      "Confirmed report lost its frozen revision: "+error);
                revisions.insert(frozen);
            }
            check(revisions == QSet<int>{0,1},"First dispatch adopted the new specification");
            std::puts("Verified project execution protocol");
            step_ = -1;
            QApplication::quit();
            return;
        }
        switch (step_ % 4) {
        case 0:
            send("q-worker",holder);
            break;
        case 1:
            if (!file("started-"+holder)) return;
            send(main_,prompt);
            break;
        case 2: {
            if (phase(main_) != "queued") return;
            check(!file("started-"+prompt),"Coordinator bypassed the active serial holder");
            QJsonObject saved;
            QString error;
            const QJsonObject input{{"text","spec-rev-"+QString::number(revision+1)},
                                    {"criteria",QJsonArray{}},{"plan",QJsonArray{}}};
            check(requirements->SaveProjectSpec("p",revision,input,saved,error),error);
            allow("allow-"+holder);
            break;
        }
        case 3:
            if (!file("signed-spec-"+suffix) || !execution_->Work({}).isEmpty() ||
                sessions_->Conversation(main_).busy) return;
            break;
        }
        ++step_;
    }
    void requirementContext() {
        auto* requirements = dynamic_cast<IProjectRequirements*>(tasks_);
        auto* resume = dynamic_cast<IRequirementResume*>(sessions_);
        check(requirements && resume, "Missing requirements interfaces");
        QString error;
        const auto save = [&](const QString& project,int revision,const QString& marker) {
            const QJsonObject values{{"text",marker + QString(3000,QChar('x'))},
                {"criteria",QJsonArray{marker + " acceptance"}},{"plan",QJsonArray{marker + " plan"}}};
            QJsonObject saved;
            check(requirements->SaveProjectSpec(project,revision,values,saved,error),error);
            check(saved["text"] == values["text"], "Saved specification was clipped");
        };
        switch (step_++) {
        case 0:
            save("q",0,"QA_FOREIGN");
            send(main_,QStringLiteral("修复 Service/parcel.go 编译失败，先复现再修复并运行单元测试"));
            save("p",0,"QA_FIRST"); // The cold thread is still opening.
            break;
        case 1:
            send(main_,QStringLiteral("接着做"));
            break;
        case 2:
            send(main_,QStringLiteral("在 Service/extension 里新增一个 Go 函数并构建"));
            save("p",1,"QA_SECOND");
            break;
        case 3:
            send(main_,QStringLiteral("接着做"));
            break;
        case 4:
            send(main_,QStringLiteral("我们讨论一下接口 B 的命名。"));
            break;
        case 5:
            send(main_,QStringLiteral("继续"));
            break;
        case 6: {
            const auto rows = RequirementChecks::page(*requirements,"p")["items"].toArray();
            check(rows.size()==2, "Continuation split or replaced previous work");
            QString selected;
            for (const auto& value : rows) {
                const auto row = value.toObject();
                check(row["status"] != "completed" && !row["needsConfirmation"].toBool(),
                      "Read receipt was accepted as a successful build");
                if (row["canResume"].toBool()) {
                    check(selected.isEmpty() && row["specRevision"]==1, "Non-current work can resume");
                    selected = row["id"].toString();
                }
            }
            check(!selected.isEmpty() && resume->ResumeRequirement("p",selected,error),error);
            break;
        }
        case 7:
            send(main_,QStringLiteral("只分析 Service 目录，不修改文件。"));
            break;
        default:
            check(RequirementChecks::page(*requirements,"p")["total"]==3,"Manual resume created unrelated work");
            std::puts("Verified project execution protocol");
            step_ = -1;
            QApplication::quit();
        }
    }
    void nativeSkills() {
        QMainWindow* window=nullptr;
        for (auto* top : QApplication::topLevelWidgets())
            if ((window=qobject_cast<QMainWindow*>(top))) break;
        check(window && sessions_->ActiveSessionId("p")==main_,"Missing skill owner");
        auto* input=window->findChild<QPlainTextEdit*>("messageInput");
        auto* list=window->findChild<QListWidget*>("nativeSkillSuggestions");
        check(input && list,"Missing native skills UI");
        const auto chat=sessions_->Conversation(main_);
        if (step_==2 && !qEnvironmentVariableIsEmpty("AGENT_SKILL_MUTATION")) {
            if (chat.busy || chat.error.isEmpty()) return;
            QFile state(run_.filePath("peer-queue.json"));
            if (!state.open(QIODevice::ReadOnly) || state.readAll().trimmed()!="{}") return;
            check(file("skill-mutated") && chat.error.contains(QStringLiteral("重新选择技能")) &&
                  execution_->Work("p").isEmpty() && chat.drafts.size()==1 &&
                  chat.drafts.first().text=="Explain $guide " && chat.drafts.first().skills.size()==1,
                  "Expired native skill submitted a turn or lost the original draft");
            std::puts("Verified project execution protocol");
            step_=-1;
            QApplication::quit();
            return;
        }
        if (step_<4) check(chat.error.isEmpty(),chat.error);
        if (step_==0) {
            if (!input->isVisible() || !input->isEnabled()) return;
            ++step_;
            input->setFocus();
            input->insertPlainText("Explain $");
        } else if (step_==1) {
            if (!list->isVisible() || !list->count()) return;
            check(list->count()==1 && list->item(0)->data(Qt::UserRole)=="guide","Disabled or ambiguous skills exposed");
            QKeyEvent tab(QEvent::KeyPress,Qt::Key_Tab,Qt::NoModifier);
            QApplication::sendEvent(input,&tab);
            check(!list->isVisible() && input->toPlainText()=="Explain $guide " &&
                  chat.messages.isEmpty() && !chat.busy && !file("peer-queue.json"),"Skill selection submitted a turn");
            ++step_;
            for (auto* action : input->actions())
                if (action->shortcuts().contains(QKeySequence(Qt::CTRL | Qt::Key_Return))) {
                    action->trigger();
                    return;
                }
            check(false,"Missing Ctrl+Enter action");
        } else if (step_==2 || step_==3) {
            if (chat.busy || chat.messages.isEmpty() ||
                chat.messages.last().text!=(step_==2 ? "answer-picked" : "answer-plain")) return;
            const bool tamper=step_==3;
            const auto* history=dynamic_cast<IAgentHistory*>(runs_);
            check(history && history->Turns(main_).size()==step_-1 && chat.messages.size()==2*(step_-1),
                  "Out-of-order queue acknowledgement inserted a foreign or duplicate turn");
            for (int i=0;i<step_-1;++i) {
                const auto& question=chat.messages.at(2*i);
                const auto& answer=chat.messages.at(2*i+1);
                check(question.role=="user" && question.text=="Explain $guide " &&
                      answer.role=="assistant" && answer.text==(i ? "answer-plain" : "answer-picked") &&
                      question.turnId==answer.turnId && answer.turnId!="unrelated-start" &&
                      history->Turns(main_).at(i).root.parentTurnId==answer.turnId,
                      "Native grant bound a reply to the wrong user message");
            }
            const auto root = history->Turns(main_).first().root;
            QList<AgentTraceEvent> plans;
            for (const auto& event : history->Timeline(root))
                if (event.kind=="plan") plans.append(event);
            check(plans.size()==2 && plans[0].text.contains("plan-first") && plans[1].text.contains("plan-next") &&
                  !plans[0].itemId.isEmpty() && !plans[1].itemId.isEmpty() && plans[0].itemId!=plans[1].itemId,
                  "Native plan updates lost identity or accepted an invalid/foreign event");
            if (tamper) allow("peer-tamper");
            ++step_;
            send(main_,tamper ? "Do not replace this text" : "Explain $guide ");
        } else if (step_==4 && !chat.busy && !chat.error.isEmpty()) {
            QFile state(run_.filePath("peer-queue.json"));
            if (!state.open(QIODevice::ReadOnly) || state.readAll()!="{}") return;
            check(execution_->Work("p").isEmpty(),"Tampered queued input retained its execution slot");
            check(QFile::remove(run_.filePath("peer-tamper")),"Cannot clear isolated tamper marker");
            ++step_;
            send(main_,"Contradict this grant");
        } else if (step_==5 && file("grant-conflict-interrupted") && !chat.busy) {
            check(execution_->Work("p").isEmpty() && chat.lastTurnId!="late-conflict",
                  "A conflicting submission acquired the execution slot");
            std::puts("Verified project execution protocol");
            step_=-1;
            QApplication::quit();
        }
    }
    void nativePages() {
        const QString actor="b", thread="thread-b";
        const auto chat=sessions_->Conversation(actor);
        if (file("peer-auto-start")) {
            if (chat.busy || chat.error.isEmpty()) return;
            check(chat.messages.isEmpty() && execution_->Work("p").isEmpty(),"Unverified queue resumed a turn");
            std::puts("Verified blocked queue");
            step_=-1;
            QApplication::quit();
            return;
        }
        const auto variant=qEnvironmentVariable("AGENT_HISTORY_VARIANT");
        if (variant=="changed-head") {
            if (chat.busy || chat.error.isEmpty()) return;
            check(chat.messages.isEmpty() && chat.drafts.size()==1 &&
                  chat.drafts.first().submissionId=="grant-page-51" && execution_->Work("p").isEmpty(),
                  "A changed header consumed a pending submission");
            step_=-1;
            std::puts("Verified project execution protocol");
            QApplication::quit();
            return;
        }
        check(chat.error.isEmpty(),chat.error);
        if (chat.busy || chat.messages.isEmpty()) return;
        QMainWindow* window=nullptr;
        for (auto* top : QApplication::topLevelWidgets())
            if ((window=qobject_cast<QMainWindow*>(top))) break;
        check(window && sessions_->ActiveSessionId("p")==actor,"Missing restored conversation");
        if (variant=="older" || variant=="take" || variant=="discard") {
            const auto* codec=dynamic_cast<const INativeSkills*>(adapter_);
            check(codec && chat.drafts.size()==2 && chat.drafts.first().id!=chat.drafts.last().id &&
                  sessions_->PendingSubmissionIds(actor,thread).isEmpty() &&
                  !sessions_->TaskIdentity(actor,thread,"page-1").isEmpty(),"Incorrect selective draft confirmation");
            for (int i=0;i<2;++i) {
                const auto& draft=chat.drafts.at(i);
                check(draft.threadId==thread && draft.text=="question-1 $alpha $beta $alpha" && draft.submissionId.isEmpty() &&
                      draft.skillSpans.size()==2 && draft.skillSpans.first().start==(i ? 18 : 11) &&
                      draft.skillSpans.last().start==(i ? 24 : 18) &&
                      draft.skills.size()==2 && codec->SkillName(draft.skills.first())==(i?"beta":"alpha") &&
                      codec->SkillName(draft.skills.last())==(i?"alpha":"beta"),"Draft text or skill order changed");
            }
            if (variant!="older") {
                auto* box=window->findChild<QComboBox*>("unsentSelector");
                auto* button=window->findChild<QPushButton*>("recoverUnsentButton");
                auto* discard=window->findChild<QPushButton*>("discardDraftButton");
                auto* input=window->findChild<QPlainTextEdit*>("messageInput");
                check(box && button && discard && input,"Missing draft controls");
                if (!box->isVisible()) return;
                check(box->count()==2 && box->itemData(0)==chat.drafts.first().id &&
                      box->itemData(1)==chat.drafts.last().id,"Delivered draft appeared in the selector");
                for (int i=1;i>=0;--i) {
                    box->setCurrentIndex(i);
                    const auto& expected=chat.drafts.at(i);
                    check(input->toPlainText().isEmpty() && box->currentData()==expected.id &&
                          button->isVisible() && button->isEnabled(),"Wrong draft selection");
                    button->click();
                    check(input->toPlainText()==expected.text && discard->isVisible() && box->count()==i &&
                          (!i || box->currentData()==chat.drafts.first().id),"Recovery removed the wrong draft");
                    AgentDraft selected;
                    QString error;
                    check(sessions_->TakeDraft(actor,expected.id,selected,error) && selected.id==expected.id &&
                          codec->EncodeSkills(selected.skills)==codec->EncodeSkills(expected.skills) &&
                          sessions_->Conversation(actor).drafts.size()==i+1,"Loading text consumed the original");
                    if (variant=="take") break; // Close without sending. Both must return at next cold launch.
                    if (i==1) {
                        const auto path=run_.filePath("profile/sessions.json");
                        check(QFile::rename(path,path+".held") && QDir().mkdir(path),"Cannot block draft save");
                        discard->click();
                        check(QDir().rmdir(path) && QFile::rename(path+".held",path),"Cannot restore session store");
                        check(input->toPlainText()==expected.text && discard->isVisible() &&
                              sessions_->Conversation(actor).drafts.size()==2,"Failed discard lost a draft");
                    }
                    discard->click();
                    check(input->toPlainText().isEmpty() && !discard->isVisible() &&
                          !sessions_->TakeDraft(actor,expected.id,selected,error) && !error.isEmpty() &&
                          sessions_->Conversation(actor).drafts.size()==i,"Explicit discard not durable");
                }
                step_=-1;
                std::puts("Verified selective draft recovery");
                QApplication::quit();
                return;
            }
        } else if (variant=="conflict") {
            check(chat.drafts.size()==1 && chat.drafts.first().submissionId=="grant-page-51" &&
                  chat.drafts.first().text=="question-51" && sessions_->PendingSubmissionIds(actor,thread)==
                  QStringList{"grant-page-51"},"A conflicting cross-page claim consumed its draft");
        } else {
            check(chat.drafts.isEmpty() && sessions_->PendingSubmissionIds(actor,thread).isEmpty() &&
                  !sessions_->TaskIdentity(actor,thread,variant=="older" ? "page-1" : "page-51").isEmpty(),
                  "A confirmed earlier submission became unsent or lost its task identity");
        }
        check(chat.lastTurnId=="page-52","Cross-page confirmation displaced the latest turn");
        const auto browser=window->findChild<QTextBrowser*>("messageHistory");
        const auto older=window->findChild<QPushButton*>("conversationOlder");
        const auto newer=window->findChild<QPushButton*>("conversationNewer");
        const auto latest=window->findChild<QPushButton*>("conversationLatest");
        check(browser && older && newer && latest,"Missing conversation paging controls");
        auto* scroll=browser->verticalScrollBar();
        auto* pages=dynamic_cast<ICodexHistoryPages*>(adapter_);
        auto* history=dynamic_cast<IAgentHistory*>(runs_);
        check(pages && history && !pages->HasEarlierTurns("a",thread),"Wrong native history owner");
        check(chat.lastTurnId=="page-52" && chat.messages.last().text=="answer-52" &&
              execution_->Work("p").isEmpty(),"Older history affected the active session");
        QStringList users, failures;
        for (const auto& m : chat.messages) {
            if (m.role=="user") users << m.text;
            if (m.role=="turn_failure") {
                check(!m.text.trimmed().isEmpty(),"Empty failure reason on a restored turn");
                failures << m.turnId;
            }
        }
        const auto checkFailureCard=[&](const QString& id) {
            const auto message=std::find_if(chat.messages.cbegin(),chat.messages.cend(),[&](const auto& m){
                return m.turnId==id && m.role=="turn_failure";
            });
            const auto text=browser->toPlainText();
            check(message!=chat.messages.cend() && text.count(QStringLiteral("本轮执行失败"))==1 &&
                  text.contains(message->text) && text.contains(QStringLiteral("助手 · 部分回复")),
                  "Previous failure or partial reply not displayed on its own page: "+id);
        };
        const auto geometry=[&](const QString& label) {
            const auto viewport=browser->viewport()->rect();
            const auto answer=browser->cursorRect(browser->document()->find("answer-52"));
            return QString("%1 scroll=%2/%3 viewport=(%4,%5 %6x%7) answer-52=(%8,%9 %10x%11) latestVisible=%12 enabled=%13")
                .arg(label).arg(scroll->value()).arg(scroll->maximum())
                .arg(viewport.x()).arg(viewport.y()).arg(viewport.width()).arg(viewport.height())
                .arg(answer.x()).arg(answer.y()).arg(answer.width()).arg(answer.height())
                .arg(latest->isVisibleTo(window)).arg(latest->isEnabled());
        };
        if (!step_) {
            if (!browser->toPlainText().contains("answer-52")) return;
            check(users.size()==50 && users.first()=="question-3" && pages->HasEarlierTurns(actor,thread) &&
                  !browser->toPlainText().contains("early-report.md"),"Cold start did not stop at the native page");
            check(failures==QStringList{"page-51"},"Cold restore lost or duplicated the recent failure");
            checkFailureCard("page-51");
            ++step_;
        }
        if (step_==1) {
            if (!browser->toPlainText().contains("early-report.md")) {
                if (older->isVisibleTo(window) && older->isEnabled()) older->click();
                return;
            }
            int cards=0;
            for (auto block=browser->document()->begin(); block.isValid(); block=block.next())
                for (auto it=block.begin(); !it.atEnd(); ++it) {
                    const auto f=it.fragment();
                    if (f.text().trimmed()=="early-report.md" && f.charFormat().anchorHref().startsWith("replydoc:")) ++cards;
                }
            check(cards==1 && latest->isVisibleTo(window) && latest->isEnabled() &&
                  !pages->HasEarlierTurns(actor,thread),"Missing or duplicate earlier report card");
            check(users.size()==53 && history->Turns(actor).size()==53 && history->Turns("a").isEmpty(),
                  "Duplicate or missing turns across native pages");
            check(failures==QStringList{"page-1","page-51"},"Earlier failures lost, repeated or reordered");
            checkFailureCard("page-1");
            check(newer->isVisibleTo(window) && scroll->value()==scroll->maximum(),
                  "Earlier conversation did not open at its newest edge");
            newer->click();
            check(scroll->maximum()>0 && scroll->value()==0 && !browser->toPlainText().contains("early-report.md") &&
                  older->isVisibleTo(window) && latest->isVisibleTo(window),geometry("Newer page skipped its first message"));
            older->click();
            check(browser->toPlainText().contains("early-report.md") && scroll->value()==scroll->maximum(),
                  "Local backtracking missed the oldest report page");
            for (int n=0;n<53;++n) {
                check(users[n]==(n==1 && variant=="older" ? QStringLiteral("question-1 $alpha $beta $alpha")
                             : QString("question-%1").arg(n)),"User message duplicated or out of order");
                const AgentTraceRef ref{actor,thread,QString("page-%1").arg(n),{}};
                QStringList answers;
                for (const auto& event : history->Timeline(ref))
                    if (event.kind=="answer") answers << event.text;
                check(answers.size()==1 && (n ? answers.first()==QString("answer-%1").arg(n) :
                      answers.first().contains("early-report.md")),"Repeated native item id crossed turns");
            }
            ++step_;
            latest->click();
            return;
        }
        if (step_==2) {
            const auto visible=browser->toPlainText();
            if (!visible.contains("answer-52")) return;
            check(visible.count("question-52")==1 && !visible.contains("early-report.md"),"Older page leaked into recent replies");
            check(scroll->maximum()>0 && scroll->value()==scroll->maximum() && !latest->isVisibleTo(window) &&
                  browser->viewport()->rect().contains(browser->cursorRect(browser->document()->find("answer-52")).center()),
                  geometry("Returning to latest did not reveal the final restored reply"));
            checkFailureCard("page-51");
            const auto question=browser->document()->find("question-51");
            const auto link=browser->document()->find(QStringLiteral("查看执行过程"),question,QTextDocument::FindBackward);
            const auto href=link.charFormat().anchorHref();
            check(question.currentTable() && question.currentTable()==link.currentTable() && href.startsWith("trace:"),
                  "Missing trace link on the restored earlier request");
            ++step_;
            browser->anchorClicked(QUrl(href));
            return;
        }
        auto* picker=window->findChild<QComboBox*>("workbenchTurn");
        auto* previous=window->findChild<QPushButton*>("traceEarlierTurns");
        auto* timeline=window->findChild<QTextBrowser*>("agentTimeline");
        auto* running=window->findChild<QWidget*>("traceRunningCommands");
        check(picker && previous && timeline && running,"Missing native replay controls");
        if (step_==3) {
            if (!timeline->isVisibleTo(window)) return;
            check(picker->currentData()=="page-51" && timeline->toPlainText().contains("answer-51") &&
                  !timeline->toPlainText().contains("answer-52") && !running->isVisible(),
                  "Restored user link selected the latest turn or reported a running command");
            auto* tree=window->findChild<QTreeWidget*>("sessionTree");
            check(tree,"Missing session navigation");
            auto* primary=SessionTreeDriver::row(tree,actor)->child(0);
            check(primary,"Missing primary agent");
            ++step_;
            tree->setCurrentItem(primary);
            tree->itemClicked(primary,0);
            return;
        }
        if (step_==4) {
            if (!picker->isVisibleTo(window)) return;
            if (picker->findData("page-0")<0) {
                if (previous->isVisibleTo(window) && previous->isEnabled()) previous->click();
                return;
            }
            const int i=picker->findData("page-0");
            ++step_;
            picker->setCurrentIndex(i);
            check(QMetaObject::invokeMethod(picker,"activated",Qt::DirectConnection,Q_ARG(int,i)),
                  "Cannot activate earlier replay");
            return;
        }
        if (!timeline->toPlainText().contains("early-report.md")) return;
        check(picker->currentData()=="page-0" && !timeline->toPlainText().contains("answer-52") &&
              users.size()==53 && chat.lastTurnId=="page-52" && !chat.busy,"Earlier replay changed the active conversation");
        const auto events=history->Timeline({actor,thread,"page-0",{}});
        int start=-1, result=-1;
        for (int i=0; i<events.size(); ++i) {
            if (events[i].itemId!="early-command") continue;
            if (events[i].kind=="tool-start") start=i;
            if (events[i].kind=="tool-result") result=i;
        }
        const QString command="git diff --exit-code -- sample.txt", output="-old <line>\n+new & final";
        const auto code=QStringLiteral("退出码 1");
        check(start>=0 && result>start && events[start].toolTarget["command"]==command &&
              events[result].text==output && events[result].toolTarget["status"]=="failed" &&
              events[result].toolTarget["exitCode"].toInt(-1)==1,"Missing structured native command on earlier page");
        for (const auto& r : approvals_->Records(actor))
            check(r.turnId!="page-0","Viewing earlier history created a live command");
        auto* replay=window->findChild<QSlider*>("traceReplay");
        check(replay && replay->maximum()==events.size()-1,"Missing command replay cursor");
        const auto disclose=[&](const QString& label) {
            const auto action=timeline->document()->find(label);
            const auto href=action.charFormat().anchorHref();
            check(!action.isNull() && href=="command:"+QString::number(events[start].sequence),
                  "History command disclosure bound to another event");
            timeline->anchorClicked(QUrl(href));
        };
        const auto complete=timeline->toPlainText();
        check(complete.count("git diff")==1 && complete.count(output)==1 && complete.contains(code),
              "Missing historical summary or result");
        disclose(QStringLiteral("展开命令"));
        const auto full=timeline->toPlainText();
        check(full.count(command)==1 && full.count(output)==1 && full.indexOf(command)<full.indexOf(output)
              && full.contains(code),"Earlier command, multiline output or exit code missing");
        disclose(QStringLiteral("收起命令"));
        check(timeline->toPlainText()==complete,"Folding earlier command changed the output");
        replay->setValue(start);
        disclose(QStringLiteral("展开命令"));
        const auto before=timeline->toPlainText();
        check(!running->isVisible() && before.contains(command) && !before.contains("old <line>") && !before.contains("new & final") &&
              !before.contains(code) && !before.contains("early-report.md"),"Replay revealed a later result at command start");
        replay->setValue(result);
        check(timeline->toPlainText().contains(output) && timeline->toPlainText().contains(code) &&
              !timeline->toPlainText().contains("early-report.md"),"Command result not visible at the receipt");
        replay->setValue(replay->maximum());
        check(timeline->toPlainText()==complete,"Returning to latest changed earlier command evidence");
        std::puts("Verified project execution protocol");
        step_=-1;
        QApplication::quit();
    }
    void verification(bool ticket) {
        QString error;
        const auto actor = ticket ? QStringLiteral("a") : main_;
        if (step_ == 0) {
            if (sessions_->Conversation(actor).busy) return;
            ++step_;
            const bool resume=qEnvironmentVariableIsSet("AGENT_VERIFY_RESUME");
            if (resume) {
                check(sessions_->Sessions("p").first().approvalMode==AgentApprovalMode::FullAccess,
                      "Verification lost the selected approval mode on restart");
            } else check(sessions_->SetApprovalMode(actor,AgentApprovalMode::FullAccess,error),error);
            const auto request = qEnvironmentVariableIsSet("AGENT_VERIFY_REFERENCE")
                ? QStringLiteral("只运行本项目的单元测试，详见 README.md") : QStringLiteral("运行已有测试，禁止修改代码");
            if (ticket) {
                CollaborationRequest order;
                check(collaboration_->Create("p",main_,actor,request,"Report test results",{},
                                             "verify-ticket",order,error),error);
                check(order.workflow["mode"]=="standard" && order.workflow["verificationOnly"]==true,
                      "Verification permission lost on assignment");
            } else send(actor,resume ? QStringLiteral("继续") : request);
            return;
        }
        if (!execution_->Work("p").isEmpty() || sessions_->Conversation(actor).busy) return;
        if (ticket) {
            const auto orders = collaboration_->Requests("p",main_);
            if (!file("started-review")) return;
            check(orders.size()==1 && orders.first().status=="signed" &&
                  orders.first().workflow["verificationOnly"]==true,"Verification-only delivery was not signed");
        } else {
            if (!file(qEnvironmentVariableIsSet("AGENT_VERIFY_RESUME") ? "started-recheck" : "started-verify")) return;
            auto* workflow = dynamic_cast<ISessionWorkflow*>(collaboration_);
            check(workflow && workflow->SessionProgress(actor)["verificationOnly"]==true,
                  "Lost verification restriction in direct progress");
        }
        const auto* history = dynamic_cast<IAgentHistory*>(runs_);
        check(history && !history->Turns(actor).isEmpty(),"Missing verification timeline");
        for (const auto& turn : history->Turns(actor))
            for (const auto& event : history->Timeline(turn.root))
                check(event.kind!="plan","A verification-only turn accepted a native plan");
        std::puts("Verified project execution protocol");
        step_ = -1;
        QApplication::quit();
    }
    void checkHandoff(bool restarted) {
        QString error;
        const auto chat=sessions_->Conversation(main_);
        if (!restarted && !step_) {
            if (chat.busy || chat.lastTurnId.isEmpty()) return;
            check(sessions_->CreateChildSession("p","Service","Verify the parcel service","Service",error),error);
            check(sessions_->SelectSession("p",main_,error),error);
            ++step_;
            return;
        }
        if (!restarted && step_==1) {
            if (chat.busy || chat.lastTurnId.isEmpty()) return;
            ++step_;
            send(main_,QStringLiteral("继续"));
            return;
        }
        if (!file("verified-handoff-worker") || chat.busy || !execution_->Work("p").isEmpty()) return;
        const auto* ledger=dynamic_cast<ICollaborationFacts*>(collaboration_);
        QList<CollaborationRequest> tickets;
        QList<QJsonObject> work;
        check(ledger && ledger->RequirementFacts("p",tickets,work,error),error);
        check(tickets.size()==1 && work.size()==1 && work.first()["handedOff"]==true,
              "Orphaned or duplicated original task after changing coordinator role");
        const auto& ticket=tickets.first();
        const auto source=work.first();
        const auto handoff=ticket.workflow["handoff"].toObject();
        check(ticket.requesterId==main_ && ticket.responderId!=main_ && ticket.workflow["verificationOnly"]==true &&
              handoff["number"]==source["number"] && handoff["sourceTurn"]==source["turnId"] &&
              !handoff["dispatchTurn"].toString().isEmpty() && handoff["dispatchTurn"]!=source["turnId"] &&
              ticket.origin.userRequest==QStringLiteral("运行已有测试，禁止修改代码") &&
              ticket.origin.turnId==source["turnId"].toString(),"Handoff changed authority, turn or goal");
        const auto original=sessions_->TaskIdentity(main_,ticket.origin.threadId,ticket.origin.turnId);
        check(!original.isEmpty() && original==sessions_->TaskIdentity(main_,ticket.origin.threadId,handoff["dispatchTurn"].toString()),
              "Handoff lost persisted task identity");
        std::puts("Verified direct acceptance and handoff");
        step_=-1;
        QApplication::quit();
    }

    void mixedQuestion() {
        static const QStringList prompts{
            QStringLiteral("为什么失败：请修改 main.cpp"), QStringLiteral("为什么失败？请再查看日志"),
            QStringLiteral("为什么失败：请再解释一下"), QStringLiteral("为什么失败：只运行已有的测试"),
            QStringLiteral("为什么失败: 请导出报告到 result.md"),
            QStringLiteral("为什么失败：请把报告导出到 second.md"),
            QStringLiteral("为什么失败？请将报告导出到 third.md"),
            QStringLiteral("为什么失败\n请查看日志"), QStringLiteral("严禁修改代码，分析项目"),
            QStringLiteral("为什么失败？请把 `main.cpp` 修改成新版本"),
            QStringLiteral("只运行本项目的单元测试，详见 README.md"),
            QStringLiteral("不得修改代码，分析项目"), QStringLiteral("为什么失败？请查看日志"),
            QStringLiteral("严禁做任何代码修改。"),
            QStringLiteral("禁止以任何方式修改代码。"),
            QStringLiteral("禁止直接或间接修改代码。"),
            QStringLiteral("只运行本项目的所有单元测试，详见 README.md"),
            QStringLiteral("为什么失败？把 `a.py` 修改好"),
            QStringLiteral("为什么失败？把 `src/User.cpp` 改为 2。"),
            QStringLiteral("为什么失败\n把 `a.js` 修改好"),
            QStringLiteral("为什么失败？请说明“请修改 main.cpp”这句话是什么意思")
        };
        const auto chat = sessions_->Conversation(main_);
        if (chat.busy || !execution_->Work("p").isEmpty()) return;
        if (step_ && !file("checked-intent-"+QString::number(step_))) return;
        if (step_ < prompts.size()) {
            send(main_,prompts.at(step_++));
            return;
        }
        check(chat.error.isEmpty(),chat.error);
        std::puts("Verified mixed question authority");
        step_=-1;
        QApplication::quit();
    }
    void readOnlyContinuation() {
        const auto chat = sessions_->Conversation(main_);
        const bool cold = qEnvironmentVariable("AGENT_READ_ONLY_PHASE")=="cold";
        if (chat.busy) return;
        if (!cold && step_==2 && file("offline-disconnect")) {
            if (chat.error.isEmpty()) return;
            QString error;
            check(sessions_->SelectSession("p",main_,error),error);
            ++step_;
            return;
        }
        if (!execution_->Work("p").isEmpty()) return;
        if (!cold && !step_) {
            ++step_;
            send(main_,qEnvironmentVariableIsSet("AGENT_READ_RESTRICTED")
                ? QStringLiteral("不得修改代码，分析项目") : QStringLiteral("只读（分析项目），请核对 Service/parcel.go。"));
            return;
        }
        const auto expected = cold ? (step_ ? 4 : 3) : (step_==1 ? 1 : step_==3 ? 2 : 3);
        if (chat.lastTurnId!="explore-"+QString::number(expected)) return;
        if (expected==2 && !file("restored-explore-2")) return;
        auto* workflow = dynamic_cast<ISessionWorkflow*>(collaboration_);
        if (cold && !step_) {
            // Before the first new submission only persisted facts exist. A
            // history snapshot alone must not install executable permissions.
            auto* facts = dynamic_cast<ICollaborationFacts*>(collaboration_);
            QList<CollaborationRequest> tickets;
            QList<QJsonObject> work;
            QString error;
            check(facts && facts->RequirementFacts("p",tickets,work,error),error);
            check(workflow && workflow->SessionProgress(main_).isEmpty() && tickets.isEmpty() && work.size()==1 &&
                  work.first()["workflow"].toObject()["mode"]=="explore" && work.first()["completed"]==false,
                  "Cold restore lost read-only history or activated dormant permissions");
        } else {
            check(workflow && workflow->SessionProgress(main_)["mode"]=="explore",
                  "Continuation lost read-only workflow");
        }
        if ((cold && !step_) || (!cold && (step_==1 || step_==3))) {
            ++step_;
            send(main_,QStringLiteral("继续"));
            return;
        }
        if (!cold && step_!=4) return;
        check(workflow->SessionProgress(main_)["completed"]==cold,"Incorrect read-only completion");
        std::puts("Verified read-only continuation");
        step_=-1;
        QApplication::quit();
    }
    void directAcceptance() {
        const auto phase=qEnvironmentVariable("AGENT_ACCEPTANCE_PHASE");
        if (qEnvironmentVariable("AGENT_MISSING_FACT")=="slot") {
            if (!SkillSlotRecovery::drive(phase,step_,main_,*sessions_,*tasks_,*collaboration_,run_)) return;
            std::puts("Verified managed skill slot");
            step_=-1;
            QApplication::quit();
            return;
        }
        if (phase.startsWith("handoff")) return checkHandoff(phase=="handoff-restart");
        const auto chat = sessions_->Conversation(main_);
        if (chat.busy || !execution_->Work("p").isEmpty()) return;
        const auto fact = qEnvironmentVariable("AGENT_MISSING_FACT");
        const bool restore = qEnvironmentVariable("AGENT_ACCEPTANCE_PHASE")=="restore";
        if (!restore && step_==0) {
            if (fact=="interruption" || fact=="interruption-live") {
                // Observe the durable state synchronously, before the verification
                // worker can deliver a callback. No polling race or fabricated verdict.
                verificationSubscription_=collaboration_->Subscribe([this](const QString& project,qint64 number) {
                    if (project!="p" || number || file("verification.in-progress")) return;
                    const QDir dir(run_.filePath("profile/session-work"));
                    for (const auto& name:dir.entryList({"*.json"},QDir::Files)) {
                        QFile work(dir.filePath(name));
                        check(work.open(QIODevice::ReadOnly),"Cannot read published verification");
                        const auto record=QJsonDocument::fromJson(work.readAll()).object();
                        if (record["verifyingTurn"].toString().isEmpty()) continue;
                        check(record["actor"]==main_ && record["turnId"]==record["verifyingTurn"] &&
                              work.copy(run_.filePath("verification.in-progress")),"Invalid verifying ownership");
                        if (qEnvironmentVariable("AGENT_MISSING_FACT")=="interruption-live") {
                            QString error;
                            check(sessions_->Conversation(main_).canInterrupt,"Verification cannot be stopped");
                            check(sessions_->Interrupt(main_,error),error);
                            const auto stopped=QFileInfo(work).filePath();
                            QFile persisted(stopped);
                            check(persisted.open(QIODevice::ReadOnly),"Missing interrupted verification record");
                            const auto after=QJsonDocument::fromJson(persisted.readAll()).object();
                            const auto failed=after["acceptanceFailures"].toObject();
                            check(!after.contains("verifyingTurn") && after["completed"]==false &&
                                  failed.size()==1 && failed[record["turnId"].toString()].toString()
                                    .contains(QStringLiteral("核验中断")),"Wrong interrupted verification");
                        }
                    }
                });
            }
            ++step_;
            send(main_,fact=="edits" ? QStringLiteral("在 Service/extension 里新增一个 Go 函数并构建")
                                     : QStringLiteral("运行已有测试，禁止修改代码"));
            return;
        }
        auto* workflow = dynamic_cast<ISessionWorkflow*>(collaboration_);
        const auto thread = sessions_->Sessions("p").first().threadId;
        if (!workflow || thread.isEmpty() || chat.lastTurnId.isEmpty()) return;
        const auto reason = workflow->AcceptanceFailure("p",main_,thread,chat.lastTurnId);
        if (reason.isEmpty()) return;
        if ((restore && fact=="interruption") || fact=="interruption-live") {
            check(reason.contains(QStringLiteral("核验中断")),reason);
            auto* requirements=dynamic_cast<IProjectRequirements*>(tasks_);
            check(requirements,"Missing acceptance projection");
            const auto rows=RequirementChecks::page(*requirements,"p")["items"].toArray();
            const auto row=rows.isEmpty() ? QJsonObject{} : rows.first().toObject();
            check(rows.size()==1 && row["needsConfirmation"]==false && row["status"]=="active" &&
                  row["turnId"]==chat.lastTurnId && row["reason"]==reason && row["candidateId"]=="" &&
                  row["canResume"]==true,"Interrupted verification lost its turn, reason or recovery action");
        } else check(fact=="edits" ? reason.contains(QStringLiteral("实际文件改动")) :
                     reason.contains("mode=test"),reason);
        check(workflow->SessionProgress(main_)["next"]==reason &&
              workflow->AcceptanceFailure("p",main_,thread,"unrelated-turn").isEmpty(),
              "Host verdict lost its original turn "+chat.lastTurnId+" reason="+reason+" progress="+
              QString::fromUtf8(QJsonDocument(workflow->SessionProgress(main_)).toJson(QJsonDocument::Compact)));
        if (restore) {
            int failures = 0, answers = 0;
            for (const auto& row : chat.messages) {
                if (row.role=="turn_failure") {
                    ++failures;
                    check(row.turnId==chat.lastTurnId &&
                          row.text==QStringLiteral("原生执行已完成，任务尚未通过验收。")+reason,row.text);
                }
                if (row.role=="assistant" && row.turnId==chat.lastTurnId &&
                    row.text=="Checked missing-"+fact) ++answers;
            }
            check(failures==1 && answers==1,"Missing or duplicate host verdict after cold replay");
        }
        std::puts("Verified direct acceptance");
        step_ = -1;
        QApplication::quit();
    }
    void directWork() {
        const auto conversation = sessions_->Conversation(main_);
        const bool resume = qEnvironmentVariable("AGENT_DIRECT_WORKFLOW") == "resume";
        if (resume && !reopenedDirect_ && conversation.busy && file("resume-direct-turn")) {
            const auto session = sessions_->Sessions("p").first();
            check(!session.threadId.isEmpty(), "Missing direct thread");
            reopenedDirect_ = true;
            adapter_->Open(main_, run_.absoluteFilePath("p"), session.threadId, session.approvalMode);
            return;
        }
        if (conversation.busy || !execution_->Work("p").isEmpty()) return;
        if (qEnvironmentVariable("AGENT_DIRECT_WORKFLOW") == "coordinator-output") {
            static const QStringList prompts{QStringLiteral("你好"),QStringLiteral("请导出摘要到 brief.md。")};
            check(conversation.error.isEmpty(),conversation.error);
            check(collaboration_->Requests("p",main_).isEmpty(),"Direct publication dispatched a ticket");
            const auto* history = dynamic_cast<const IAgentHistory*>(runs_);
            check(history,"Missing coordinator history");
            const auto turns = history->Turns(main_);
            const auto owner = sessions_->Sessions("p").first();
            QList<AgentChatMessage> inputs;
            for (const auto& message : conversation.messages) {
                check(message.role != "turn_failure","Coordinator turn failed");
                if (message.role == "user") inputs.append(message);
            }
            const auto counts = QStringLiteral("step=%1 turns=%2 userMessages=%3 messages=%4 lastTurn=%5")
                .arg(step_).arg(turns.size()).arg(inputs.size()).arg(conversation.messages.size())
                .arg(!conversation.lastTurnId.isEmpty());
            check(turns.size() == step_,"Unexpected coordinator execution count: " + counts);
            check(inputs.size() == step_,"Missing or duplicated native userMessage: " + counts);
            QSet<QString> ids;
            for (int i = 0; i < step_; ++i) {
                const auto& ref = turns.at(i).root;
                const auto row = counts + QStringLiteral(" input=%1").arg(i+1);
                check(inputs.at(i).text == prompts.at(i),"Wrong coordinator input text: " + row);
                check(ref.sessionId == main_ && ref.parentThreadId == owner.threadId &&
                      !ref.parentTurnId.isEmpty() && !ids.contains(ref.parentTurnId),
                      "Foreign or duplicate coordinator turn: " + row);
                check(inputs.at(i).turnId == ref.parentTurnId,"Input bound to the wrong coordinator turn: " + row);
                ids.insert(ref.parentTurnId);
            }
            if (step_) {
                check(owner.id == main_ && !owner.threadId.isEmpty() &&
                      turns.last().root.parentTurnId == conversation.lastTurnId,
                      "Coordinator lost its native turn: " + counts);
                if (step_ == 1) coordinatorThread_ = owner.threadId;
                else check(owner.threadId == coordinatorThread_,"Publication switched the coordinator thread");
            }
            if (step_ < prompts.size()) return send(main_,prompts.at(step_++));
            std::puts("Verified project execution protocol");
            step_ = -1;
            QApplication::quit();
            return;
        }
        if (qEnvironmentVariable("AGENT_DIRECT_WORKFLOW") == "requirements") return requirementContext();
        if (qEnvironmentVariable("AGENT_DIRECT_WORKFLOW") == "additional-directories") {
            check(conversation.error.isEmpty(), conversation.error);
            if (updatingRoots_) return;
            if (step_ % 2 == 0 && step_ < 8) {
                ++step_;
                send(main_, QStringLiteral("你好"));
            } else if (step_ < 7) {
                auto* setup = dynamic_cast<IProjectSetup*>(projects_);
                check(setup, "Missing project setup");
                const auto project = projects_->Projects().first();
                ProjectSetup edit{project.path, project.name, {}, {}, project.outputDirectory};
                if (step_ == 1) edit.additionalDirectories.append(run_.filePath("extra"));
                if (step_ <= 3) edit.additionalDirectories.append(QDir::fromNativeSeparators(qEnvironmentVariable("AGENT_SECOND_ROOT")));
                updatingRoots_ = true;
                setup->SubmitProject(project.id, edit, qApp, [this](const QString& error) {
                    updatingRoots_ = false;
                    phaseError_ = error;
                    if (error.isEmpty()) ++step_;
                });
                return;
            } else {
                std::puts("Verified project execution protocol");
                step_ = -1;
                QApplication::quit();
            }
            return;
        }
        if (qEnvironmentVariable("AGENT_DIRECT_WORKFLOW") == "managed-command") {
            static const QStringList requests{
                QStringLiteral("请用终端执行 python 脚本。"),
                QStringLiteral("你好"),
                QStringLiteral("请导出摘要。")
            };
            check(conversation.error.isEmpty(),conversation.error);
            if (step_ < requests.size()) {
                send(main_,requests.at(step_++));
                return;
            }
            std::puts("Verified project execution protocol");
            step_ = -1;
            QApplication::quit();
            return;
        }
        auto* workflow = dynamic_cast<ISessionWorkflow*>(collaboration_);
        check(workflow && collaboration_->Requests("p",main_).isEmpty(),"Unexpected self-assignment");
        const auto progress = workflow->SessionProgress(main_);
        const bool rea = qEnvironmentVariable("AGENT_DIRECT_WORKFLOW").startsWith("rea");
        if (step_ == 0) {
            send(main_,rea ? QStringLiteral("只读分析 Service/sample data.bin，使用 REA，禁止修改文件。")
                           : QStringLiteral("只分析 Service 目录，不修改文件。"));
        } else if (step_ == 1 && file("started-directRead")) {
            check(conversation.error.isEmpty(),conversation.error);
            check(progress["mode"] == "explore" && progress["completed"].toBool(),"Read-only task not complete");
            if (rea || resume) {
                check(!resume || reopenedDirect_, "Direct turn was not reopened");
                std::puts("Verified project execution protocol");
                step_ = -1;
                QApplication::quit();
                return;
            }
            send(main_,QStringLiteral("在 Service/extension 里新增一个 Go 函数并构建"));
        } else if (step_ == 2 && file("started-directChange")) {
            check(!conversation.error.isEmpty() && progress["mode"] == "change" &&
                  progress["stage"] == "build" && !progress.contains("build") &&
                  !progress["completed"].toBool(),"Stale direct proof survived an external file edit");
            send(main_,QStringLiteral("接着做"));
        } else if (step_ == 3 && file("started-directRebuild")) {
            check(conversation.error.isEmpty(),conversation.error);
            check(progress["mode"] == "change" && progress["completed"].toBool(),"Direct feature was not verified");
            send(main_,QStringLiteral("修复 Service/parcel.go 编译失败，先复现再修复并运行单元测试"));
        } else if (step_ == 4 && file("started-directFalseClaim")) {
            check(!conversation.error.isEmpty() && progress["mode"] == "debug" &&
                  !progress["completed"].toBool(),"Accepted a success claim without evidence");
            send(main_,QStringLiteral("继续"));
        } else if (step_ == 5 && file("started-directFix")) {
            check(conversation.error.isEmpty(),conversation.error);
            check(progress["mode"] == "debug" && progress["completed"].toBool(),"Unverified direct fix");
            send(main_,QStringLiteral("你好"));
        } else if (step_ == 6 && file("started-directChat")) {
            check(conversation.error.isEmpty() && progress.isEmpty(),"Chat retained the previous task");
            std::puts("Verified project execution protocol");
            step_ = -1;
            QApplication::quit();
            return;
        } else return;
        ++step_;
    }
    void captureDelivery() {
        const auto phase=qEnvironmentVariable("AGENT_INTEGRITY_PHASE");
        if (!file(phase=="initial" ? "done-initial-review" : "ready-replayed")) return;
        const auto* history=dynamic_cast<IAgentHistory*>(runs_);
        check(history,"Missing native history projection");
        QJsonArray entries;
        for (const auto& turn : history->Turns("worker1")) {
            for (const auto& e : history->Timeline(turn.root)) {
                if ((e.kind!="tool-start" && e.kind!="tool-result") || e.action.isEmpty()) continue;
                check(turn.root.parentThreadId=="thread-worker1","Wrong delivery thread");
                const auto number=e.toolTarget.value("number");
                entries.append(QJsonArray{e.kind,e.itemId,e.ticket,e.action,e.outcome,
                    number.isUndefined() ? QJsonValue(QJsonValue::Null) : number});
            }
        }
        if (entries.isEmpty()) return;
        QSaveFile fileOut(run_.filePath(phase+"-projection.json"));
        const auto bytes=QJsonDocument(entries).toJson();
        check(fileOut.open(QIODevice::WriteOnly) && fileOut.write(bytes)==bytes.size() && fileOut.commit(),
              "Could not export delivery assertions");
        step_=-1;
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (step_ < 0) return;
        check(phaseError_.isEmpty(),phaseError_);
        QFile failed(run_.filePath("protocol-failure"));
        if (failed.open(QIODevice::ReadOnly)) check(false,QString::fromUtf8(failed.readAll()));
        // The official REA suite starts a restricted process for each uncached request.
        int timeoutMs = qEnvironmentVariable("AGENT_REA_OFFICIAL")=="1" ? 240000 : 65000;
#ifdef Q_OS_MACOS
        // Individual tool replies retain their 45 s peer deadline. Each isolated
        // action boots its own signed guest and the complete protocol runs many.
        if (qEnvironmentVariable("AGENT_VERIFY_ISOLATED_EXEC")=="1" ||
            QStringList{"1","resume","managed-command"}.contains(qEnvironmentVariable("AGENT_DIRECT_WORKFLOW")) ||
            qEnvironmentVariableIsSet("AGENT_NATIVE_WORKFLOW")) timeoutMs=285000;
#endif
        const auto elapsed = clock_.elapsed();
        if (elapsed >= timeoutMs) {
            const auto workflow = qEnvironmentVariable("AGENT_DIRECT_WORKFLOW");
            if (workflow == "managed-command" || workflow == "rea-runtime" || workflow == "rea") {
                const auto state = phase(main_);
                const auto stage = workflow != "managed-command" ? "rea" :
                    step_ == 1 ? "command" : step_ == 2 ? "chat" : step_ == 3 ? "export" : "setup";
                check(false,QStringLiteral("Execution protocol timed out at step %1 stage=%2 elapsed_ms=%3 "
                                           "budget_ms=%4 execution=%5 busy=%6")
                    .arg(step_).arg(QString::fromLatin1(stage)).arg(elapsed).arg(timeoutMs)
                    .arg(state.isEmpty() ? QStringLiteral("idle") : state).arg(sessions_->Conversation(main_).busy));
            }
            QFile stages(run_.filePath("isolation-stages.jsonl"));
            const auto recent=stages.open(QIODevice::ReadOnly) ? QString::fromUtf8(stages.readAll().right(800)) : QString{};
            check(false,QStringLiteral("Execution protocol timed out at step %1 elapsed_ms=%2 budget_ms=%3 %4 %5")
                  .arg(step_).arg(elapsed).arg(timeoutMs).arg(run_.path(),recent));
        }
        if (changes_) { mappedProject(); return; }
        if (qEnvironmentVariableIsSet("AGENT_TICKET_INTEGRITY")) { captureDelivery(); return; }
        if (qEnvironmentVariable("AGENT_PROTOCOL_CASE") == "native-review") { nativeReview(); return; }
        if (qEnvironmentVariable("AGENT_PROTOCOL_CASE") == "native-skills") { nativeSkills(); return; }
        if (qEnvironmentVariable("AGENT_PROTOCOL_CASE") == "history-pages") { nativePages(); return; }
        if (qEnvironmentVariable("AGENT_PROTOCOL_CASE") == "verification-ticket") { verification(true); return; }
        if (qEnvironmentVariable("AGENT_DIRECT_WORKFLOW")=="mixed-question") return mixedQuestion();
        if (qEnvironmentVariable("AGENT_DIRECT_WORKFLOW")=="read-only") return readOnlyContinuation();
        if (qEnvironmentVariable("AGENT_DIRECT_WORKFLOW") == "acceptance") { directAcceptance(); return; }
        if (qEnvironmentVariable("AGENT_DIRECT_WORKFLOW") == "verify") { verification(false); return; }
        if (qEnvironmentVariableIsSet("AGENT_SPEC_PHASE")) { requirementRecovery(); return; }
        if (qEnvironmentVariable("AGENT_PROTOCOL_CASE") == "requirement-dispatch") { requirementDispatch(); return; }
        if (qEnvironmentVariableIsSet("AGENT_DIRECT_WORKFLOW")) { directWork(); return; }
        QString error;
        if (step_ == 0) {
            if (qEnvironmentVariable("AGENT_PROTOCOL_CASE") == "output-routing") {
                const auto conversation = sessions_->Conversation("b");
                const bool seed = qEnvironmentVariableIsSet("AGENT_OUTPUT_SEED");
                const bool replayTopology = qEnvironmentVariableIsSet("AGENT_OUTPUT_TOPOLOGY_RECOVERY");
                const auto layoutCase = qEnvironmentVariable("AGENT_OUTPUT_LAYOUT_CASE");
                const auto refusal = qEnvironmentVariable("AGENT_OUTPUT_REFUSAL");
                if (seed && resumedExportSent_ && !interruptSent_ && conversation.canInterrupt && file("seed-staged")) {
                    check(sessions_->Interrupt("b",error),error);
                    interruptSent_ = true;
                    return;
                }
                if (conversation.busy) return;
                if (!resumedExportSent_) {
                    QStringList users, failed;
                    for (const auto& m : conversation.messages) {
                        if (m.role=="user") users << m.text.trimmed();
                        else if (m.role=="turn_failure") {
                            check(!m.text.trimmed().isEmpty(),"Missing native turn failure reason");
                            failed << m.turnId;
                        }
                    }
                    const auto layout = QStringLiteral("调整一下，拓扑图在屏幕左边，点击具体的，在右边显示策划案 \n"
                                                       "还有你这个策划案逆向的也太简单了吧，不够系统不够精细\n");
                    if (layoutCase == "retry")
                        check(conversation.lastTurnId == "old-layout-2" && !conversation.error.isEmpty() &&
                              users.sliced(qMax(0,int(users.size())-2))==QStringList{layout.trimmed(),layout.trimmed()} &&
                              failed==QStringList{"unauthorized-topology","old-topology","old-layout-1","old-layout-2"} &&
                              conversation.messages.last().role=="turn_failure" &&
                              conversation.messages.last().turnId=="old-layout-2",
                              "Expected both failed layout requests after the topology publication");
                    else if (layoutCase == "direct")
                        check(conversation.lastTurnId == "recovered-topology-turn" && conversation.error.isEmpty(),
                              "Expected the published topology before the direct layout request");
                    else if (qEnvironmentVariable("AGENT_OUTPUT_TOPOLOGY_RECOVERY")=="title") {
                        int requests=0;
                        for (const auto& message : conversation.messages)
                            if (message.role=="user") {
                                ++requests;
                                check(message.text.contains(QStringLiteral("模块总览")),
                                      "An earlier document request leaked into the visible page");
                            }
                        check(requests==1 && conversation.lastTurnId=="auto-48" && failed==QStringList{"title-change"},
                              "Automatic turns or earlier publication became user requests");
                    } else if (replayTopology)
                        check(conversation.lastTurnId == "old-topology" && !conversation.error.isEmpty() &&
                              !users.isEmpty() && users.last().contains(QStringLiteral("关系拓扑图")) &&
                              failed==QStringList{"unauthorized-topology","old-topology"} &&
                              conversation.messages.last().role=="turn_failure" &&
                              conversation.messages.last().turnId=="old-topology",
                              "Expected the failed topology correction after the published map");
                    else if (seed)
                        check(conversation.lastTurnId == "prior-1" && !conversation.error.isEmpty() &&
                              conversation.messages.size()==4 && users.size()==2 &&
                              users.last()==QStringLiteral("刚出错了，你继续") &&
                              failed==QStringList{"prior-0","prior-1"} &&
                              conversation.messages.last().role=="turn_failure",
                              "Expected both failed turns from the saved thread");
                    else if (!refusal.isEmpty())
                        check(conversation.lastTurnId == "rejected-final" &&
                              conversation.error.contains(QStringLiteral("分段输出未完成")),
                              "An interrupted prefix and rejected final became a completed document");
                    else
                        check(conversation.interrupted && conversation.messages.size()==5 && users.size()==3 &&
                              failed==QStringList{"prior-0","prior-1"} && conversation.messages.last().role=="user" &&
                              conversation.messages.last().text == QStringLiteral("继续"),
                              "Expected the interrupted turn after restarting the host");
                    resumedExportSent_ = true;
                    send("b", layoutCase == "direct" ? layout : QStringLiteral("继续"));
                    return;
                }
                if (!layoutCase.isEmpty()) {
                    check(conversation.error.isEmpty(), conversation.error);
                    check(published("layout-" + layoutCase),
                          "Missing layout revision after a published topology");
                    std::puts("Verified topology layout revision after restart");
                    step_ = -1;
                    QApplication::quit();
                    return;
                }
                if (replayTopology) {
                    check(conversation.error.isEmpty(), conversation.error);
                    check(published("topologyRecovered"), "Missing corrected map after restart");
                    std::puts("Verified topology correction after restart");
                    step_ = -1;
                    QApplication::quit();
                    return;
                }
                if (!refusal.isEmpty()) {
                    check(conversation.error.contains(QStringLiteral("原稿已保留，未请求模型")) &&
                          conversation.error.contains(refusal=="occupied" ? QStringLiteral("已存在")
                                                                         : QStringLiteral("不符")),
                          QStringLiteral("Expected a local draft refusal: ") + refusal + " " + conversation.error);
                    std::puts("Verified local draft refusal");
                    step_ = -1;
                    QApplication::quit();
                    return;
                }
                if (seed) {
                    check(interruptSent_ && conversation.interrupted && !file("p/Output/restored.html"),
                          "Expected an interrupted draft without a published document");
                    std::puts("Verified interrupted document checkpoint");
                    step_ = -1;
                    QApplication::quit();
                    return;
                }
                check(conversation.error.isEmpty(),conversation.error);
                check(file("p/Output/restored.html"), "Failed to recover output routing from the saved thread");
            }
            send("a","holdA");
            ++step_;
        } else if (step_ == 1 && file("started-holdA")) {
            check(sessions_->ConfigureChildSession("b","Session b","Verify component deliveries",".",error),error);
            QFile budget(QDir(projects_->DataDirectory()).filePath("budget/sessions.json"));
            check(budget.open(QIODevice::ReadOnly),"Could not read the project session directory");
            const auto directory = QJsonDocument::fromJson(budget.readAll()).object()["projectSessions"].toObject()["p"].toArray();
            check(std::any_of(directory.cbegin(), directory.cend(), [](const QJsonValue& v) {
                const auto member = v.toObject();
                return member["id"] == "b" && member["responsibility"] == "Verify component deliveries";
            }),"Active project agent cannot see a peer assignment change until another turn");
            send("b","holdB");
            send("q-worker","otherProject");
            ++step_;
        } else if (step_ == 2 && phase("b") == "queued" &&
                   phase("a") == "running" && phase("q-worker","q") == "queued") {
            check(!file("started-holdB"),"Queued foreground chat overlapped its project holder");
            allow("allow-holdA");
            ++step_;
        } else if (step_ == 3 && file("started-holdB")) {
            CollaborationRequest created;
            const auto mode = qEnvironmentVariable("AGENT_NATIVE_WORKFLOW",QStringLiteral("standard"));
            const bool native = mode != "standard";
            const QString title = mode == "spec" ? "Implement the specification for Capacity" :
                                  native ? "Fix Capacity" : "Inspect two fixtures";
            check(collaboration_->Create("p",main_,"a",title,
                native ? "Test that Capacity returns seven" : "Read proof.txt",{},"protocol-order",created,error),error);
            if (native) check(created.workflow.value("mode") == mode,"Incorrect automatic workflow");
            ++step_;
        } else if (step_ == 4 && phase("a") == "queued" && phase("b") == "running") {
            check(!file("started-order"),"Ticket preempted a foreground chat");
            const auto pending = sessions_->CollaborationWork("a");
            check(pending.size() == 1 && pending.first().number == 1 && pending.first().phase == "queued",
                  "Tree and collaboration panel presented a waiting ticket as already starting");
            check(!file("started-otherProject"),"Other project started before FIFO holder finished");
            allow("allow-otherProject");
            allow("allow-holdB");
            ++step_;
        } else if (step_ == 5 && file("started-review") && execution_->Work("p").isEmpty()) {
            const auto orders = collaboration_->Requests("p",main_);
            check(orders.size() == 1 && orders.first().status == "signed","Isolated order was not signed");
            if (orders.first().workflow.value("mode") == "spec") {
                CollaborationRequest row;
                const auto advance = [&](const QString& actor,const QString& action) {
                    return collaboration_->AdvanceWorkflow("p",actor,1,4,action,{},row,error);
                };
                check(!advance("a","sync") && !advance(main_,"archive"),"Premature publication");
                check(advance(main_,"sync") && advance(main_,"sync") && advance(main_,"archive"),error);
                check(row.publishedSpecs.size() == 1 && row.publishedSpecs.first().value("archivedMs").toInteger() > 0 &&
                      row.publishedSpecs.first().value("snapshotId") == row.history.at(2).snapshotId,"Wrong spec snapshot");
            }
            send("a","ordinaryDelegation");
            ++step_;
        } else if (step_ == 6 && file("started-ordinaryDelegation")) {
            send("b","during");
            allow("delegate-ordinaryDelegation");
            ++step_;
        } else if (step_ == 7 && file("holder-read") && phase("b") == "running" &&
                   !task("child1").isEmpty() && !task("child2").isEmpty()) {
            check(phase("a") == "yielded","Waiting parent still held the project");
            check(!file("returned-child1") && !file("returned-child2") && !file("started-child1") && !file("started-child2"),
                  "A delegate escaped the foreground holder");
            for (const auto& record : tools_->Records("a"))
                check(record.call.callId != "parent-proof","The yielded parent executed an ordinary tool");
            check(!file("returned-parent-proof"),"The yielded parent received an ordinary tool result");
            allow("allow-during");
            ++step_;
        } else if (step_ == 8 && (file("started-child1") || file("started-child2"))) {
            firstChild_ = file("started-child1") ? "child1" : "child2";
            secondChild_ = firstChild_ == "child1" ? "child2" : "child1";
            check(!file("started-"+secondChild_) && phase("a") == "yielded","Children overlapped");
            send("b","tail");
            ++step_;
        } else if (step_ == 9 && phase("b") == "queued") {
            allow("allow-"+firstChild_);
            ++step_;
        } else if (step_ == 10 && (file("started-"+secondChild_) || file("started-tail"))) {
            // Whichever was already enqueued first may hold the lane here.
            allow("allow-"+secondChild_);
            ++step_;
        } else if (step_ == 11 && file("started-tail")) {
            check(!file("returned-child1") && !file("returned-child2") && !file("returned-parent-proof"),
                  "Parent received a tool result while B had the project");
            allow("allow-tail");
            ++step_;
        } else if (step_ == 12 && !sessions_->Conversation("a").busy && execution_->Work("p").isEmpty()) {
            check(file("returned-child1") && file("returned-child2") && observed_.contains("a/reacquiring"),
                  "Parent did not reacquire the slot after delegation");
            send("a","cancelParent");
            ++step_;
        } else if (step_ == 13 && file("started-cancelParent")) {
            send("b","cancelHolder");
            ++step_;
        } else if (step_ == 14 && phase("b") == "queued") {
            allow("delegate-cancelParent");
            ++step_;
        } else if (step_ == 15 && file("started-cancelHolder") && !task("stop1").isEmpty() && !task("stop2").isEmpty()) {
            adapter_->InterruptTask("a",task("stop1"));
            ++step_;
        } else if (step_ == 16 && status(task("stop1")) == "cancelled") {
            check(!file("returned-stop1"),"A cancelled batch returned to a yielded parent without acquiring a slot");
            check(sessions_->Interrupt("a",error),error);
            ++step_;
        } else if (step_ == 17 && !sessions_->Conversation("a").busy && status(task("stop2")) == "cancelled") {
            allow("allow-cancelHolder");
            allow("allow-otherProject");
            ++step_;
        } else if (step_ == 18 && execution_->Work("p").isEmpty() && execution_->Work("q").isEmpty()) {
            check(!file("started-stop1") && !file("started-stop2"),"Cancelled children reached the server");
            check(observed_.contains("b/queued") && observed_.contains("a/yielded"),"Expected transfer was not observed");
            check(projects_->SetExecutionMode(ProjectCollaborationMode::Parallel,error),error);
            send("a","parallelA");
            send("q-worker","parallelB");
            ++step_;
        } else if (step_ == 19 && file("started-parallelA") && file("started-parallelB") &&
                   phase("a") == "running" && phase("q-worker","q") == "running") {
            allow("allow-parallelA");
            allow("allow-parallelB");
            ++step_;
        } else if (step_ == 20 && !interruptSent_ && file("map-staged") && sessions_->Conversation("b").canInterrupt) {
            check(sessions_->Interrupt("b",error),error);
            interruptSent_ = true;
        } else if (step_ == 20 && execution_->Work("p").isEmpty() && execution_->Work("q").isEmpty()) {
            if (qEnvironmentVariable("AGENT_PROTOCOL_CASE") == "output-routing") {
                // Reuse a writable thread so both the destination and the native policy have to change in place.
                static const auto unfinishedPlan = QStringLiteral("我要你出完整的策划案，用html格式，方便我能看懂你逆向出来成果，你可以把我当作一个策划");
                static const auto moduleMap = QStringLiteral("能否给我一个设计图（连连看那种），我能看到各个模块之间的关联，然后点进去就是具体的策划案");
                static const QStringList requests{
                    QStringLiteral("请用命令把项目文件列表导出为 清单.txt。"),
                    QStringLiteral("请把报告保存到 Common/报告.md。"),
                    QStringLiteral("请导出摘要。"),
                    moduleMap, moduleMap, // A fresh request must leave the first published map intact.
                    QStringLiteral("继续"),
                    // Correct the completed map without repeating the HTML format, destination or part protocol.
                    QStringLiteral("我要的是你这种连连看吗？？ 我要的是关系拓扑图"),
                    QStringLiteral("你还是没明白我的意思，我需要你重塑整个策划案，方便我们完整的使用我们的引擎，全部重新开发一遍，你这杨的案子  我们怎么重新开发"),
                    unfinishedPlan, unfinishedPlan, // Repeating the whole task starts a new document.
                    QStringLiteral("刚出错了，你继续"),
                    QStringLiteral("帮我整理一下这次的工作成果。")
                };
                const auto conversation = sessions_->Conversation("b");
                if (conversation.busy) return;
                if (requests.value(outputStep_) == QStringLiteral("继续")) {
                    QFile staged(run_.filePath("map-staged"));
                    check(staged.open(QIODevice::ReadOnly), "Missing staged document receipt");
                    const auto path = QString::fromUtf8(staged.readAll());
                    check(interruptSent_ && conversation.interrupted && published("outputMap") &&
                          !file(outputFile(path)),
                          "Expected only the first map before resuming");
                } else if (outputStep_ > 0 && requests.at(outputStep_ - 1) == unfinishedPlan) {
                    check(conversation.error.contains(QStringLiteral("分段输出未完成")) && conversation.error.contains("plan.html"),
                          QStringLiteral("Missing incomplete draft diagnostic: ") + conversation.error);
                    check(!file("p/Output/plan.html"), "An unfinished HTML plan was published");
                } else check(conversation.error.isEmpty(), conversation.error);
                if (outputStep_ < requests.size()) {
                    send("b", requests.at(outputStep_++));
                    return;
                }
                check(published("ordinary-document") && file("p/Service/ordinary.txt"),
                      "An ordinary writable turn could not publish a document and write a project file");
            }
            send(main_,"receiptProbe");
            ++step_;
        } else if (step_ == 21 && file("started-receiptProbe") && !sessions_->Conversation(main_).busy) {
            const auto receipts = receipts_->DispatchReceipts(main_,0,sessions_->Conversation(main_).messages.size());
            check(receipts.size() == 1 && receipts.first().tickets.isEmpty() &&
                  receipts.first().unconfirmedRecipients == QStringList{"Session b"},
                  "Native dynamic tool rejection, unrelated tools or an earlier review counted as a dispatch");
            check(projects_->SetExecutionMode(ProjectCollaborationMode::Serial,error),error);
            send(main_,"repairProbe");
            ++step_;
        } else if (step_ == 22 && file("started-repairProbe")) {
            QString thread;
            for (const auto& session : sessions_->Sessions("p")) if (session.id == main_) thread = session.threadId;
            const CollaborationOrigin original{thread,"prior-human-turn","Share the interface contract and its independent results."};
            CollaborationRequest row;
            // Seed a historic text-only handoff for the repair protocol.
            check(collaboration_->Create("p",main_,"a","Provide interface","Verify the contract",{},"seed-impl",row,error,0,0,original,0),error);
            const auto impl = row.number;
            check(collaboration_->Apply("p","a",impl,1,"accept",{},{},"seed-accept",row,error),error);
            check(collaboration_->Apply("p","a",impl,2,"deliver","R1",{},"seed-deliver",row,error),error);
            check(collaboration_->Apply("p",main_,impl,3,"sign","Reviewed R1",{},"seed-sign",row,error),error);
            check(collaboration_->Create("p",main_,"b","Verify","Run the independent suite",{},"seed-tests",row,error,0,0,original,0),error);
            QSaveFile ids(run_.filePath("seeded-repair-ids"));
            check(ids.open(QIODevice::WriteOnly),ids.errorString());
            ids.write(QJsonDocument(QJsonArray{impl,row.number}).toJson());
            check(ids.commit(),ids.errorString());
            ++step_;
        } else if (step_ == 23 && file("verified-native-repair-reuse")) {
            check(collaboration_->Requests("p",main_).size() == 3,"dynamic tool repair follow-up created a duplicate ticket");
            std::puts("Verified project execution protocol");
            step_ = -1;
            QApplication::quit();
        }
    }
    void Release(AgentApp::AgentViewApi*) override {
        if (subscription_) execution_->Unsubscribe(subscription_);
        if (verificationSubscription_) collaboration_->Unsubscribe(verificationSubscription_);
    }
};
}
AgentViewInstance(ProjectExecutionProtocolView)
