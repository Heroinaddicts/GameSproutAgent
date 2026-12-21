#include "DispatchFixtureAdapter.h"
#include "DirectRequirementFixture.h"
#include "ICollaborationModule.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include "RequirementChecks.h"
#include "../Modules/Shared/TaskIntent.h"
#include <QApplication>
#include <QDialog>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFileInfo>
#include <QLabel>
#include <QListWidget>
#include <QMainWindow>
#include <QPlainTextEdit>
#include <QPointer>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QSet>
#include <QTabWidget>
#include <QTextBrowser>
#include <QTimer>
#include <algorithm>
#include <cstdio>
#ifdef Q_OS_MACOS
#include <libproc.h>
#include <cerrno>
#include <csignal>
#include <unistd.h>
#endif

namespace {
using namespace RequirementChecks;
const QString direct="direct", orders="orders";
constexpr int HistorySize=107;

#ifdef Q_OS_MACOS
pid_t probeChild(pid_t parent,const QString& name) {
    if (parent<=1) return 0;
    pid_t children[32]{};
    if (::proc_listchildpids(parent,children,sizeof(children))<=0) return 0;
    for (pid_t pid:children) {
        char path[PROC_PIDPATHINFO_MAXSIZE]{};
        if (pid>1 && ::proc_pidpath(pid,path,sizeof(path))>0 &&
            QFileInfo(QFile::decodeName(path)).fileName()==name) return pid;
    }
    return 0;
}

bool gone(pid_t pid) {
    return pid>1 && ::kill(pid,0)<0 && errno==ESRCH;
}

void waitForGuestCancellation(QPointer<QProcess> job,QTabWidget* tabs) {
    QElapsedTimer timer;
    timer.start();
    pid_t host=0,vm=0;
    auto pump=[] {
        QCoreApplication::processEvents(QEventLoop::AllEvents,10);
        QThread::msleep(10);
    };
    while (job && timer.elapsed()<15000 && !vm) {
        pump();
        if (!job) break;
        host=probeChild(job->processId(),"AgentIsolationHost");
        vm=probeChild(host,"vfkit");
    }
    require(vm>1 && host>1 && job,"Probe never reached the signed macOS guest");
    timer.restart();
    tabs->setCurrentIndex(1);
    require(timer.elapsed()<1000,"Switching pages blocked the event loop");
    while (timer.elapsed()<12000 && (!gone(vm) || !gone(host) ||
           (job && job->state()!=QProcess::NotRunning))) pump();
    require(gone(vm) && gone(host) && (!job || job->state()==QProcess::NotRunning),
            "Isolation guest or probe survived page change");
    std::printf("Verified guest %d and host %d reaped after page change in %lld ms\n",
                vm,host,static_cast<long long>(timer.elapsed()));
}
#endif

QJsonObject values(const QString& label,bool manual=true) {
    return {{"text",label},{"criteria",manual ? QJsonArray{label+" acceptance", "Keep line breaks"} : QJsonArray{}},
            {"plan",QJsonArray{label+" inventory", "Review the result"}}};
}

template<class T> T* control(QWidget* root,const char* name) {
    auto* widget=root->findChild<T*>(name);
    require(widget,QString("Missing control ")+name);
    return widget;
}

class ProjectRequirementsView final : public AgentApp::IAgentView {
    IProjectRequirements* requirements_=nullptr;
    IProjectModule* projects_=nullptr;
    ICollaborationModule* collaboration_=nullptr;
    ICollaborationFacts* facts_=nullptr;
    ISessionWorkflow* workflow_=nullptr;
    IRequirementResume* resume_=nullptr;
    ISessionModule* sessions_=nullptr;
    DispatchFixtureAdapter* adapter_=nullptr;
    QString lead_,owner_,thread_,error_;
    bool done_=false;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        requirements_=api->GetAgentModule<IProjectRequirements>("AgentTaskModule");
        facts_=api->GetAgentModule<ICollaborationFacts>("CollaborationModule");
        workflow_=api->GetAgentModule<ISessionWorkflow>("CollaborationModule");
        resume_=api->GetAgentModule<IRequirementResume>("SessionModule");
        adapter_=api->GetAgentModule<DispatchFixtureAdapter>("CodexAdapterModule");
        return requirements_ && facts_ && workflow_ && resume_ && adapter_ && AgentGetModule(api,projects_,ProjectModule) &&
               AgentGetModule(api,sessions_,SessionModule) && AgentGetModule(api,collaboration_,CollaborationModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void Release(AgentApp::AgentViewApi*) override {}

    QJsonObject spec(const QString& project) {
        QJsonObject result;
        require(requirements_->ProjectSpec(project,result,error_),error_);
        return result;
    }
    void save(const QString& project,int revision,const QString& label) {
        QJsonObject saved;
        const auto input=values(label,project==direct);
        require(requirements_->SaveProjectSpec(project,revision,input,saved,error_),error_);
        require(saved==spec(project) && saved.take("revision").toInt()==revision+1 && saved==input,
                "Specification did not round-trip");
    }
    QDialog* openRequirements() {
        for (auto* window:QApplication::topLevelWidgets()) {
            if (!qobject_cast<QMainWindow*>(window)) continue;
            auto* button=control<QPushButton>(window,"workbenchRequirements");
            require(button->isVisible() && button->isEnabled(),"Requirements entry unavailable");
            button->click();
            auto* dialog=control<QDialog>(window,"projectRequirementsDialog");
            require(dialog->isVisible(),"Cannot open requirements");
            return dialog;
        }
        throw std::runtime_error("Missing desktop window");
    }
    void close(QDialog* dialog) {
        dialog->close();
        QCoreApplication::sendPostedEvents(nullptr,QEvent::DeferredDelete);
    }
    void editSpec() {
        auto* dialog=openRequirements();
        auto* tabs=control<QTabWidget>(dialog,"requirementTabs");
        tabs->setCurrentIndex(1);
        auto* text=control<QPlainTextEdit>(dialog,"projectSpecText");
        auto* criteria=control<QPlainTextEdit>(dialog,"projectSpecCriteria");
        auto* plan=control<QPlainTextEdit>(dialog,"projectSpecPlan");
        auto* button=control<QPushButton>(dialog,"saveProjectSpec");
        text->setPlainText("First revision");
        criteria->setPlainText("First revision acceptance\nKeep line breaks");
        plan->setPlainText("First revision inventory\nReview the result");
        button->click();
        auto first=spec(direct);
        require(first.take("revision")==1 && first==values("First revision"),"Editor dropped criteria or plan");
        finish(begin("explore","first"),true);
        QJsonObject closed;
        require(!workflow_->BeginSessionWork(direct,lead_,thread_,"Inventory the public data first","standard",true,closed,error_,-1,"first")
                && closed.isEmpty() && !error_.isEmpty() && workflow_->SessionProgress(lead_)["completed"] == true,
                "Completed read-only work became an unrestricted continuation");
        text->setPlainText("Unsaved local draft");
        save(direct,1,"Second revision");
        require(button->isEnabled(),"Dirty specification could not be submitted");
        button->click();
        auto* notice=control<QLabel>(dialog,"projectSpecNotice");
        require(text->toPlainText()=="Unsaved local draft" && notice->isVisible() && !notice->text().isEmpty() &&
                spec(direct)["text"]=="Second revision","Conflicting draft was lost or became current");
        control<QPushButton>(dialog,"reloadProjectSpec")->click();
        require(text->toPlainText()=="Second revision" && !button->isEnabled(),"Explicit reload lost the new revision");
        tabs->setCurrentIndex(2);
        auto* platform=control<QTextBrowser>(dialog,"platformCapabilities");
        require(platform->isReadOnly() && !platform->toPlainText().isEmpty(),"Platform availability is hidden");
        dialog->resize(720,520);
        QCoreApplication::processEvents();
        auto* probe=control<QPushButton>(dialog,"probePlatformCapabilities");
        auto* refresh=control<QPushButton>(dialog,"refreshPlatformCapabilities");
        auto* dismiss=control<QPushButton>(dialog,"closeRequirements");
        auto* progress=control<QProgressBar>(dialog,"platformProbeProgress");
        for (auto* button:{probe,refresh,dismiss}) {
            const QRect area(button->mapTo(dialog,QPoint{}),button->size());
            require(button->isVisible() && button->isEnabled() && dialog->rect().contains(area) &&
                    dialog->width()<=720 && dialog->height()<=520,"Clipped platform control on a narrow screen");
        }
        QElapsedTimer timer;
        timer.start();
        probe->click();
        QPointer<QProcess> job;
        for (auto* child:qApp->findChildren<QProcess*>())
            if (QFileInfo(child->program()).completeBaseName()=="AgentPlatformProbe") job=child;
        require(job && job->state()!=QProcess::NotRunning && timer.elapsed()<5000 && progress->isVisible() &&
                !probe->isEnabled() && !refresh->isEnabled() && dismiss->isEnabled(),"Blocking or missing probe");
#ifdef Q_OS_MACOS
        waitForGuestCancellation(job,tabs);
        QCoreApplication::sendPostedEvents(nullptr,QEvent::DeferredDelete);
        tabs->setCurrentIndex(2);
        require(!progress->isVisible() && probe->isEnabled() && refresh->isEnabled(),"Cancelled probe still active");
        probe->click();
        job=nullptr;
        for (auto* child:qApp->findChildren<QProcess*>())
            if (QFileInfo(child->program()).completeBaseName()=="AgentPlatformProbe" &&
                child->state()!=QProcess::NotRunning) job=child;
        require(job && progress->isVisible(),"Probe cannot restart after cancellation");
#endif
        dismiss->click();
        require(!dialog->isVisible() && !progress->isVisible() && probe->isEnabled(),"Probe not cancelled on close");
        if (job && job->state()!=QProcess::NotRunning) {
            QEventLoop loop;
            QObject::connect(job.data(),&QProcess::finished,&loop,&QEventLoop::quit);
            QTimer::singleShot(5000,&loop,&QEventLoop::quit);
            loop.exec();
        }
        require(!job || job->state()==QProcess::NotRunning,"Detached platform probe survived close");
        QCoreApplication::sendPostedEvents(nullptr,QEvent::DeferredDelete);
    }
    void select(QDialog* dialog,const QJsonObject& row) {
        auto* list=control<QListWidget>(dialog,"requirementList");
        const auto id=row["id"].toString();
        for (int i=0;i<list->count();++i) {
            if (list->item(i)->data(Qt::UserRole)!=id) continue;
            list->setCurrentRow(i);
            auto* details=control<QTextBrowser>(dialog,"requirementDetails");
            const auto text=details->toPlainText();
            require(details->isReadOnly() && text.contains(id) && !text.contains("Separate project"),
                    "Selected row exposed another project or stale detail");
            for (const auto& item:row["criteria"].toArray())
                require(text.contains(item.toString()),"Hidden acceptance criterion");
            return;
        }
        throw std::runtime_error("Missing requirement in the current project");
    }
    void confirmFirst() {
        const auto item=directWork("first");
        workspace(*requirements_,direct,item,"not_applicable");
        const auto id=item["id"].toString(), candidate=item["candidateId"].toString();
        require(item["status"]=="verifying" && item["needsConfirmation"]==true && !candidate.isEmpty() &&
                item["criteria"].toArray().contains("First revision acceptance") &&
                !item["criteria"].toArray().contains("Second revision acceptance"),
                "Machine completion skipped the frozen acceptance criteria");
        const auto criteria=item["specCriteria"].toArray();
        require(criteria.size()>=3 && criteria.contains("First revision acceptance") &&
                criteria.contains("Keep line breaks") &&
                RequirementChecks::includes(criteria,"Inventory the public data first"),
                "Confirmation lost the original goal or frozen criteria");
        auto partial=criteria;
        partial.removeLast();
        auto reordered=criteria;
        reordered.prepend(reordered.takeAt(1));
        require(!requirements_->ConfirmCriteria(direct,id,candidate,partial,error_) && !error_.isEmpty() &&
                !requirements_->ConfirmCriteria(direct,id,candidate,reordered,error_) && !error_.isEmpty() &&
                !requirements_->ConfirmCriteria(direct,id,candidate+"-changed",criteria,error_) && !error_.isEmpty() &&
                !requirements_->ConfirmCriteria(orders,id,candidate,criteria,error_) && !error_.isEmpty() &&
                directWork("first")["needsConfirmation"]==true,"Wrong candidate or project confirmed");
        auto* dialog=openRequirements();
        select(dialog,item);
        auto* button=control<QPushButton>(dialog,"confirmRequirementCriteria");
        auto* checks=control<QListWidget>(dialog,"requirementCriteriaChecks");
        require(checks->count()==criteria.size() && button->isVisible(),
                "Confirmation did not present every acceptance criterion");
        for (int i=0;i<checks->count();++i) {
            auto* box=checks->item(i);
            require(!button->isEnabled() && box->checkState()==Qt::Unchecked && box->text()==criteria.at(i).toString(),
                    "Partial acceptance or substituted criterion");
            box->setCheckState(Qt::Checked);
        }
        require(button->isEnabled(),"Full acceptance did not enable confirmation");
        button->click();
        close(dialog);
        require(directWork("first")["status"]=="completed","Explicit confirmation did not persist");
    }
    qint64 begin(const QString& mode,const QString& turn) {
        QJsonObject binding;
        require(workflow_->BeginSessionWork(direct,lead_,thread_,"Inventory the public data "+turn,mode,false,binding,error_),error_);
        const auto number=binding["number"].toInteger();
        require(number>0 && facts_->BindSessionTurn(direct,lead_,thread_,number,turn,error_),error_);
        require(!facts_->BindSessionTurn(orders,lead_,thread_,number,turn,error_),"Foreign project rebound direct work");
        return number;
    }
    void finish(qint64 key,bool expected) {
        QEventLoop loop;
        bool done=false;
        QString failure;
        AgentProject project;
        require(projects_->CheckProjectRoot(direct,project,error_),error_);
        workflow_->FinishSessionWork(lead_,key,project.outputDirectory,project.driveIdentityFor(project.outputDirectory),
                                     []{ return true; },[&](const QString& reason) {
            failure=reason;
            done=true;
            loop.quit();
        });
        QTimer::singleShot(10000,&loop,&QEventLoop::quit);
        if (!done) loop.exec();
        require(done && failure.isEmpty()==expected,"Unexpected direct verification outcome "+failure);
    }
    void verifySourceDialog() {
        const auto row=directWork("source");
        require(row["needsConfirmation"]==true && row["workspaceRequired"]==true,"Missing source acceptance");
        const auto path=QDir(projects_->DataDirectory()).filePath("../direct/main.go");
        QFile file(path);
        require(file.open(QIODevice::ReadOnly),"Cannot read source");
        const auto original=file.readAll();
        file.close();
        auto* dialog=openRequirements();
        auto* status=control<QLabel>(dialog,"requirementWorkspaceStatus");
        auto* refresh=control<QPushButton>(dialog,"recheckRequirementWorkspace");
        auto* confirm=control<QPushButton>(dialog,"confirmRequirementCriteria");
        auto* checks=control<QListWidget>(dialog,"requirementCriteriaChecks");
        const auto wait=[&](const QString& expected) {
            require(refresh->isVisible() && !refresh->isEnabled() && !confirm->isEnabled() &&
                    status->text().contains(QStringLiteral("核对中")),"Workspace scan blocked or allowed early confirmation");
            QEventLoop loop;
            QTimer poll;
            QObject::connect(&poll,&QTimer::timeout,&loop,[&]{ if (refresh->isEnabled()) loop.quit(); });
            poll.start(5);
            QTimer::singleShot(10000,&loop,&QEventLoop::quit);
            loop.exec();
            require(refresh->isEnabled() && status->text().contains(expected),"Unexpected workspace label "+status->text());
        };
        const auto accept=[&] {
            const auto criteria=row["specCriteria"].toArray();
            require(checks->isEnabled() && checks->count()==criteria.size() && criteria.size()>=3 &&
                    criteria.contains("Second revision acceptance") && criteria.contains("Keep line breaks"),
                    "Current source did not expose the original goal and both criteria");
            for (int i=0;i<checks->count();++i) {
                require(checks->item(i)->text()==criteria.at(i).toString(),"Wrong criterion for selected source");
                checks->item(i)->setCheckState(Qt::Checked);
            }
            require(confirm->isEnabled(),"Cannot confirm current source");
        };
        select(dialog,row);
        wait(QStringLiteral("一致"));
        accept();
        writeSource(path,original+"// edit after initial scan\n");
        confirm->click();
        wait(QStringLiteral("已变化"));
        require(!confirm->isEnabled() && directWork("source")["needsConfirmation"]==true,
                "Stale green result bypassed confirmation recheck");
        writeSource(path,original);
        refresh->click();
        select(dialog,directWork("first"));
        workspace(*requirements_,direct,row,"current");
        require(!refresh->isVisible() && status->text().contains(QStringLiteral("不适用")),
                "Late workspace callback replaced another selection");
        select(dialog,row);
        wait(QStringLiteral("一致"));
        accept();
        confirm->click();
        // Re-select the same row before the confirmation callback can run. A stale
        // scan must not resurrect the checkboxes after acceptance was persisted.
        select(dialog,directWork("first"));
        select(dialog,row);
        wait(QStringLiteral("一致"));
        const auto confirmed=directWork("source");
        const auto detail=control<QTextBrowser>(dialog,"requirementDetails")->toPlainText();
        require(confirmed["status"]=="completed" && confirmed["needsConfirmation"]==false &&
                detail.contains(row["id"].toString()) && detail.contains(QStringLiteral("用户已确认")) &&
                !checks->isVisible() && !confirm->isVisible(),"Returning to a confirmed row allowed repeat acceptance");
        refresh->click();
        close(dialog);
        workspace(*requirements_,direct,row,"current");
    }
    void history() {
        for (int i=0;i<HistorySize;++i) {
            // The same title and request are distinct when they originate in different native turns.
            const auto turn="inventory-"+QString::number(i);
            CollaborationOrigin origin{"thread-"+owner_,turn,"Report the inventory"};
            CollaborationRequest ticket;
            require(collaboration_->Create(orders,owner_,"reviewer","Inventory","Return the count",{},
                    turn+"-create",ticket,error_,0,0,origin,1),error_);
            for (const auto& action:QStringList{"accept","deliver","sign"}) {
                const auto actor=action=="sign" ? owner_ : QStringLiteral("reviewer");
                require(collaboration_->Apply(orders,actor,ticket.number,ticket.revision,action,"Inventory confirmed",{},
                        turn+"-"+action,ticket,error_),error_);
            }
        }
    }
    void checkHistory() {
        const auto records=collaboration_->Requests(orders,owner_);
        QSet<qint64> expected;
        for (const auto& ticket:records) {
            require(ticket.status=="signed" && ticket.workflow["specRevision"]==1,"Order changed specification or status");
            expected.insert(ticket.number);
        }
        require(expected.size()==HistorySize,"History input count changed");
        QSet<QString> ids;
        QStringList ordered;
        for (int offset=0;offset<HistorySize;offset+=13) {
            const auto result=page(*requirements_,orders,offset,13);
            require(result["total"]==HistorySize,"Project page omitted or borrowed requirements");
            for (const auto& value:result["items"].toArray()) {
                const auto row=value.toObject();
                const auto tickets=row["tickets"].toArray();
                const auto id=row["id"].toString();
                require(!ids.contains(id) && row["sessionId"]==owner_ && row["specRevision"]==1 &&
                        row["status"]=="verifying" && row["needsConfirmation"]==true && row["canResume"]==false &&
                        row["specCriteria"].toArray().contains("Report the inventory") &&
                        RequirementChecks::includes(row["specCriteria"].toArray(),"Return the count") &&
                        tickets.size()==1 && expected.remove(tickets.first().toInteger()),"Duplicate or foreign ticket");
                ids.insert(id);
                ordered.append(id);
            }
        }
        require(expected.isEmpty() && page(*requirements_,orders,HistorySize,1)["items"].toArray().isEmpty(),
                "History page had a gap or wrapped at the end");
        const auto overlap=page(*requirements_,orders,12,2)["items"].toArray();
        require(overlap.at(0).toObject()["id"]==ordered[12] && overlap.at(1).toObject()["id"]==ordered[13],
                "History ordering changed across page sizes");
        QJsonObject rejected;
        require(!requirements_->RequirementPage(orders,-1,1,rejected,error_) &&
                !requirements_->RequirementPage(orders,0,0,rejected,error_) &&
                !requirements_->RequirementPage(orders,0,101,rejected,error_),"Invalid page bounds accepted");
        require(!resume_->ResumeRequirement(orders,ordered.first(),error_) && !error_.isEmpty(),
                "Direct resume started a signed order");
        if (qEnvironmentVariable("AGENT_REQUIREMENTS_PASS")=="restore") {
            require(projects_->SelectProject(orders,error_),error_);
            auto* dialog=openRequirements();
            auto* list=control<QListWidget>(dialog,"requirementList");
            auto* next=control<QPushButton>(dialog,"nextRequirements");
            auto* previous=control<QPushButton>(dialog,"previousRequirements");
            require(!previous->isEnabled() && next->isEnabled(),"Missing first page boundary");
            QStringList visible;
            while (true) {
                require(list->count()>0 && visible.size()<HistorySize,"Empty or looping requirement page");
                for (int i=0;i<list->count();++i) visible.append(list->item(i)->data(Qt::UserRole).toString());
                if (!next->isEnabled()) break;
                next->click();
            }
            require(visible==ordered && previous->isEnabled(),"UI skipped, repeated or borrowed requirements");
            previous->click();
            require(next->isEnabled(),"Cannot navigate back from last page");
            close(dialog);
            require(projects_->SelectProject(direct,error_),error_);
        }
    }
    QJsonObject directWork(const QString& turn) {
        const auto result=page(*requirements_,direct);
        for (const auto& value:result["items"].toArray()) {
            const auto row=value.toObject();
            if (row["turnId"]!=turn) continue;
            QJsonObject lookup;
            const auto id=row["id"].toString();
            require(row["sessionId"]==lead_ && row["threadId"]==thread_ && row["number"].toInteger()>0 &&
                    row["tickets"].toArray().isEmpty() && requirements_->Requirement(direct,id,lookup,error_) &&
                    lookup["number"]==row["number"] && lookup["id"]==id,"Direct work lost its identity");
            require(!requirements_->Requirement(orders,id,lookup,error_) && !error_.isEmpty(),
                    "Another project could resolve the same work");
            return row;
        }
        throw std::runtime_error(("Missing direct work "+turn).toStdString());
    }
    void redirectedDebug() {
        auto* journal=dynamic_cast<IWorkflowJournal*>(collaboration_);
        require(journal,"Missing direct journal");
        const auto number=begin("debug","paused");
        const auto original=QStringLiteral("Inventory the public data paused");
        QJsonObject binding;
        require(workflow_->BeginSessionWork(direct,lead_,thread_,original,"debug",true,binding,error_,1,"paused")
                && facts_->BindSessionTurn(direct,lead_,thread_,number,"attempt",error_),error_);
        for (int i=0;i<=3;++i) {
            const auto id=QString::number(i);
            if (i) {
                require(workflow_->AdvanceSessionWork(lead_,number,"compare",
                    {{"reference","expected"},{"difference","actual"}},error_),error_);
                require(workflow_->AdvanceSessionWork(lead_,number,"hypothesize",
                    {{"cause","range"},{"experiment","adjust bound"}},error_),error_);
                require(journal->ObserveWorkflow(direct,lead_,number,1,"ticket_apply_patch","edit"+id,true,
                    {{"status","modified"}},error_),error_);
            }
            const QJsonObject proof{{"kind","build"},{"system","go"},{"mode","test"},{"cwd","."},
                {"ok",false},{"exit_code",1},{"candidate_version",QString(64,id.front())},
                {"original_call_id",id},{"reused",false},{"evidence_kind","executed"}};
            require(journal->ObserveWorkflow(direct,lead_,number,1,"ticket_build",id,false,proof,error_),error_);
        }
        require(workflow_->SessionProgress(lead_)["stage"]=="escalated" &&
                !workflow_->BeginSessionWork(direct,lead_,thread_,original,"debug",true,binding,error_,1,"paused"),
                "A bare continuation bypassed the debug pause");
        const auto paused=directWork("paused");
        const auto debugRecord=[&] {
            QList<CollaborationRequest> tickets;
            QList<QJsonObject> work;
            require(facts_->RequirementFacts(direct,tickets,work,error_),error_);
            const auto found=std::find_if(work.cbegin(),work.cend(),[&](const auto& row) {
                return row["number"].toInteger()==number && row["turnId"]=="paused";
            });
            require(found!=work.cend() && found->value("current").toBool(),"Paused work left the active slot");
            return *found;
        };
        const auto before=debugRecord();
        const auto budget=before["workflow"].toObject();
        require(budget["stage"]=="escalated" && budget["attempts"]==3 &&
                budget["failedAttempts"].toArray().size()==3 && !budget.contains("resumeReason"),
                "Expected a paused three-attempt investigation");
        for (const QString& request:{"继续讨论接口 B 的命名。","继续修复另一个任务 B 的崩溃。",
                                    "继续排查\n另一个任务的配置","继续修复“另一个任务 B”的崩溃。",
                                    "继续排查配置。\n切换至 B 项目"}) {
            const auto intent=TaskIntent::decide(request);
            require(intent.resumeReason.isEmpty() && !intent.continuation,"Misclassified direction "+request);
            require(workflow_->BeginSessionWork(direct,lead_,thread_,request,intent.mode,false,binding,error_,1,"attempt"),error_);
            require(binding.isEmpty() || (binding["number"].toInteger()>0 && binding["number"].toInteger()!=number &&
                    binding["userRequest"]==request && binding["sourceTurn"]==""),
                    "A different task redirected paused debugging "+request);
            require(debugRecord()==before,"A separate request changed the retry count, reason or history "+request);
            const auto unchanged=directWork("paused");
            for (auto field:{"number","id","turnId","specRevision","status","reason","candidateId","canResume"})
                require(paused[field]==unchanged[field],"Topic switch changed paused evidence "+request);
            require(!workflow_->BeginSessionWork(direct,lead_,thread_,original,"debug",true,binding,error_,1,"paused"),
                    "Topic switch cleared the debug retry limit "+request);
        }
        const auto direction=QStringLiteral("继续排查配置");
        require(TaskIntent::decide(direction).resumeReason=="排查配置","Missing explicit resume reason");
        require(workflow_->BeginSessionWork(direct,lead_,thread_,direction,"standard",false,binding,error_,1,"other")
                && binding.isEmpty(),"An unrelated topic resumed the paused task");
        require(workflow_->BeginSessionWork(direct,lead_,thread_,direction,"standard",false,binding,error_,1,"attempt"),error_);
        require(binding["number"].toInteger()==number && binding["sourceTurn"]=="paused" &&
                binding["userRequest"]==original,"A new direction replaced the original objective");
        require(facts_->BindSessionTurn(direct,lead_,thread_,number,"redirect",error_) &&
                facts_->BindSessionTurn(direct,lead_,thread_,number,"redirect",error_),error_);
        const auto resumed=debugRecord()["workflow"].toObject();
        require(resumed["resumeReason"]=="排查配置" && resumed["attempts"]==0 &&
                !resumed.contains("failedAttempts"),"A genuine direction did not reset the retry counter once");
        require(workflow_->BeginSessionWork(direct,lead_,thread_,original,"debug",true,binding,error_,1,"paused"),error_);
        const auto progress=workflow_->SessionProgress(lead_);
        require(progress["mode"]=="debug" && progress["stage"]=="compare" && progress["specRevision"]==2 &&
                binding["number"].toInteger()==number,"Follow-up escaped the original debug task");
        require(facts_->BindSessionTurn(direct,lead_,thread_,number,"after-redirect",error_),error_);
    }
    void create() {
        require(spec(direct)["revision"]==0 && spec(orders)["revision"]==0,"Non-empty initial specification");
        save(orders,0,"Separate project");
        editSpec();
        for (const auto& mode:QStringList{"debug","spec","change"}) {
            const auto turn=mode=="change" ? QStringLiteral("source") : mode;
            const auto number=begin(mode,turn);
            buildDirect(*collaboration_,*workflow_,lead_,number,mode);
            finish(number,true);
            require(directWork(turn)["needsConfirmation"]==true,"Valid direct proof not eligible for review");
        }
        redirectedDebug();
        const auto pending = begin("change","pending");
        finish(pending,false);
        for (const auto& turn : QStringList{"continued-1","continued-2"}) {
            QJsonObject continued;
            require(workflow_->BeginSessionWork(direct,lead_,thread_,"Inventory the public data pending","change",
                                                true,continued,error_,1,"pending"),error_);
            require(continued["number"].toInteger()==pending && workflow_->SessionProgress(lead_)["specRevision"]==2,
                    "A warm continuation lost its direct work or accepted a different specification");
            require(facts_->BindSessionTurn(direct,lead_,thread_,pending,turn,error_),error_);
            finish(pending,false);
        }
        confirmFirst();
        verifySourceDialog();
        history();
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (done_) return;
        done_=true;
        lead_=sessions_->ActiveSessionId(direct);
        owner_=sessions_->ActiveSessionId(orders);
        thread_="thread-"+lead_;
        const auto stage=qEnvironmentVariable("AGENT_REQUIREMENTS_PASS");
        if (stage=="create") create();
        QList<CollaborationRequest> tickets;
        QList<QJsonObject> tasks;
        require(facts_->RequirementFacts(direct,tickets,tasks,error_),error_);
        const QJsonArray attempts{"attempt","redirect","after-redirect"};
        require(std::any_of(tasks.cbegin(),tasks.cend(),[&](const auto& row) {
            return row["turnId"]=="paused" && row["continuationTurns"].toArray()==attempts &&
                   row["workflow"].toObject()["mode"]=="debug" && row["workflow"].toObject()["specRevision"]==2 &&
                   row["workflow"].toObject()["resumeReason"]=="排查配置" && row["workflow"].toObject()["attempts"]==0;
        }),"Redirected turns were duplicated or lost their original task");
        const auto saved=spec(direct);
        QJsonObject rejected;
        require(saved["revision"]==2 && saved["text"]=="Second revision" && spec(orders)["text"]=="Separate project" &&
                !requirements_->SaveProjectSpec(direct,1,values("Overwritten"),rejected,error_) &&
                !error_.isEmpty() && spec(direct)==saved,"Stale revision overwrote saved work");
        checkHistory();
        const auto source=directWork("source");
        require(source["status"]=="completed" && source["needsConfirmation"]==false,
                "Lost historical source confirmation");
        workspace(*requirements_,direct,source,stage=="restore" ? "unknown" : "current");
        if (stage!="create") {
            for (const auto& turn:QStringList{"debug","spec"}) {
                const auto damaged=directWork(turn);
                require(damaged["status"]!="completed" && damaged["needsConfirmation"]==false &&
                        damaged["candidateId"].toString().isEmpty(),"Incomplete workflow proof eligible for acceptance: "+turn);
            }
        }
        const auto first=directWork("first"), pending=directWork("pending");
        require(first["number"]!=pending["number"] && first["specRevision"]==1 && first["status"]=="completed" &&
                first["canResume"]==false && pending["specRevision"]==2 && pending["status"]!="completed",
                "Same-thread work lost a frozen revision or claimed unsupported completion");
        const auto id=pending["id"].toString();
        require(first["needsConfirmation"]==false && pending["needsConfirmation"]==false &&
                !requirements_->ConfirmCriteria(direct,id,pending["candidateId"].toString(),
                                                pending["specCriteria"].toArray(),error_) && !error_.isEmpty(),
                "Manual confirmation bypassed missing build evidence");
        require(!resume_->ResumeRequirement(direct,first["id"].toString(),error_) &&
                !resume_->ResumeRequirement(orders,id,error_),"Completed or foreign requirement resumed");
        if (stage=="resume") {
            require(pending["canResume"]==true && adapter_->Turns(lead_).isEmpty(),"Restart lost or restarted current work");
            QJsonObject binding;
            for (const auto& source : QStringList{QString{},"first","not-bound"})
                require(!workflow_->BeginSessionWork(direct,lead_,thread_,"Inventory the public data pending","change",true,binding,error_,1,source)
                        && binding.isEmpty() && !error_.isEmpty(),"Continuation took another turn's direct work");
            require(!workflow_->BeginSessionWork(direct,lead_,thread_,"Different goal","change",true,binding,error_,1,"pending")
                    && binding.isEmpty() && !error_.isEmpty(),"Continuation silently replaced the original goal");
            require(workflow_->BeginSessionWork(direct,lead_,thread_,"Ordinary message","standard",true,binding,error_,1,"ordinary")
                    && binding.isEmpty() && workflow_->SessionProgress(lead_).isEmpty(),
                    "An unrelated ordinary turn inherited the pending direct task");
            auto* dialog=openRequirements();
            select(dialog,pending);
            auto* resume=control<QPushButton>(dialog,"resumeRequirement");
            require(resume->isEnabled(),"Current work lost its resume control");
            resume->click();
            close(dialog);
            require(!resume_->ResumeRequirement(direct,id,error_),"Overlapping resume accepted");
            QEventLoop loop;
            QTimer poll;
            QObject::connect(&poll,&QTimer::timeout,&loop,[&]{ if (!adapter_->Turns(lead_).isEmpty()) loop.quit(); });
            poll.start(10);
            QTimer::singleShot(5000,&loop,&QEventLoop::quit);
            if (adapter_->Turns(lead_).isEmpty()) loop.exec();
            const auto turns=adapter_->Turns(lead_);
            require(turns.size()==1 && turns.first().toObject()["requirementId"]==id &&
                    turns.first().toObject()["number"]==pending["number"],"Resume lost its selected ID or work key");
            adapter_->Complete(lead_,"More work needed");
            require(directWork("pending")["id"]==id,"Continuation changed the first native turn");
            require(workflow_->BeginSessionWork(direct,lead_,thread_,"Inventory the public data pending","change",true,binding,error_,1,"pending")
                    && binding["number"]==pending["number"] && workflow_->SessionProgress(lead_)["specRevision"]==2,
                    "Repeated continuation changed the work key or frozen specification");
            begin("change","replacement");
        }
        if (stage!="create") {
            require(!resume_->ResumeRequirement(direct,id,error_) && !error_.isEmpty() &&
                    directWork("pending")["canResume"]==false && directWork("replacement")["canResume"]==true,
                    "Stale selection could resume a different task on the same thread");
        }
        std::puts("Verified project requirements");
        QApplication::quit();
    }
};
}
AgentViewInstance(ProjectRequirementsView)
