#include "IProjectModule.h"
#include "ISessionModule.h"
#include "IToolRunModule.h"
#include "SessionTreeDriver.h"

#include <QApplication>
#include <QDir>
#include <QDockWidget>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QLabel>
#include <QMainWindow>
#include <QPlainTextEdit>
#include <QSaveFile>
#include <cstdio>

namespace {
void check(bool ok, const QString& why) {
    if (!ok) throw std::runtime_error(why.toStdString());
}

class ProjectSessionView final : public AgentApp::IAgentView {
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    IToolRunModule* tools_ = nullptr;
    QMainWindow* window_ = nullptr;
    QElapsedTimer timer_;
    const QDir run_{qEnvironmentVariable("AGENT_ASSIGN_ROOT")};
    const QString workspace_ = run_.filePath("GameSprout");
    const bool restore_ = qEnvironmentVariable("AGENT_ASSIGN_PASS") == "restore";
    const bool live_ = qEnvironmentVariableIntValue("AGENT_ASSIGN_LIVE") == 1;
    const QString runtimeDuty_ = live_ ? "ENGINE-DUTY-" + run_.dirName() : QStringLiteral("维护运行时资源接口与生命周期");
    QString project_, main_, runtime_, initialThread_;
    enum class Step { Setup, Roster, Runtime, Rebound, Finish, Done } step_ = Step::Setup;
    bool sent_ = false;

    AgentSession find(const QString& id) const {
        for (const auto& s : sessions_->Sessions(project_)) if (s.id == id) return s;
        throw std::runtime_error("Missing persistent session");
    }
    template<class T> T* widget(const char* name) const {
        auto* w = window_->findChild<T*>(name);
        check(w, name);
        return w;
    }
    void select(const QString& id) {
        auto* tree = widget<QTreeWidget>("sessionTree");
        tree->setCurrentItem(SessionTreeDriver::row(tree,id), 0);
        check(sessions_->ActiveSessionId(project_) == id, "Tree selected wrong conversation");
    }
    QJsonObject graph() const {
        QJsonObject rows;
        for (const auto& s : sessions_->Sessions(project_)) {
            rows[s.name] = QJsonObject{{"id",s.id},{"parent",s.parentSessionId},{"directory",s.relativeDirectory},
                                       {"duty",s.responsibility},{"thread",s.threadId}};
        }
        return rows;
    }
    void configure() {
        auto* form = SessionTreeDriver::openForm(window_,"editSessionButton");
        SessionTreeDriver::fill(form,"Runtime",runtimeDuty_,"GameSproutRuntime/Api");
        check(!form->isVisible() && find(runtime_).relativeDirectory == "GameSproutRuntime/Api", "Configuration was not applied");
    }
    void screenshot(const QString& filename) {
        auto* tree=widget<QTreeWidget>("sessionTree");
        for (const auto& s : sessions_->Sessions(project_)) if (s.id!=main_) SessionTreeDriver::row(tree,s.id)->setExpanded(false);
        SessionTreeDriver::row(tree,main_)->setExpanded(true);
        window_->resize(1250,780);
        window_->resizeDocks({widget<QDockWidget>("HierarchyUI")},{400},Qt::Horizontal);
        check(window_->grab().save(run_.filePath(filename)),"Cannot save screenshot");
    }
    void setup() {
        widget<QLineEdit>("projectPathEdit")->setText(workspace_);
        widget<QPushButton>("openProjectButton")->click();
        project_ = projects_->ActiveProjectId();
        auto rows = sessions_->Sessions(project_);
        check(!rows.isEmpty() && rows.first().parentSessionId.isEmpty() && rows.first().relativeDirectory == ".", "Missing project coordinator");
        main_ = rows.first().id;
        if (!restore_) {
            check(rows.size()==1 && sessions_->ActiveSessionId(project_)==main_ && rows.first().threadId.isEmpty(),
                  "A new project must select one cold coordinator");
            auto* form=SessionTreeDriver::openForm(window_,"createSessionButton");
            SessionTreeDriver::fill(form,"Runtime",runtimeDuty_,"GameSproutRuntime","addAnotherSessionButton");
            check(form->isVisible() && form->findChild<QLineEdit*>("sessionNameEdit")->text().isEmpty(),"Cannot add the next assignment");
            SessionTreeDriver::fill(form,"GRHI",QStringLiteral("图形硬件抽象"),"GRHI","addAnotherSessionButton");
            SessionTreeDriver::fill(form,"Editor",QStringLiteral("编辑器窗口和工具"),"GameSproutEditor");
            check(!form->isVisible(), "Assignment form did not save");
        }
        rows = sessions_->Sessions(project_);
        auto* tree = widget<QTreeWidget>("sessionTree");
        auto* mainRow = SessionTreeDriver::row(tree,main_);
        check(rows.size()==4 && mainRow->parent()==tree->topLevelItem(0), "Invalid project hierarchy");
        for (const auto& s : rows) {
            if (s.id==main_) continue;
            auto* child = SessionTreeDriver::row(tree,s.id);
            check(s.parentSessionId==main_ && child->parent()==mainRow && child->childCount()>0, "Component lost its coordinator or agent subtree");
            if (s.name=="Runtime") runtime_ = s.id;
        }
        check(!runtime_.isEmpty(), "Missing Runtime");
        if (restore_) {
            QFile f(run_.filePath("identities.json"));
            check(f.open(QIODevice::ReadOnly) && QJsonDocument::fromJson(f.readAll()).object()==graph(),
                  "A restart changed project topology, assignments or threads");
            check(sessions_->ActiveSessionId(project_)==runtime_, "Restart lost the current session");
            initialThread_=find(runtime_).threadId;
            step_=live_ ? Step::Rebound : Step::Finish;
            return;
        }
        QString error;
        check(!sessions_->ConfigureChildSession(main_,"X","Y","GRHI",error), "Coordinator was reassigned");
        check(!sessions_->ConfigureChildSession(runtime_,"Editor","bad","GRHI",error), "Duplicate name accepted");
        check(!sessions_->ConfigureChildSession(runtime_,"Runtime","bad","../other",error), "External assignment accepted");
        check(!sessions_->ConfigureChildSession(runtime_,"Runtime","bad","missing-dir",error), "Missing directory accepted");
        check(find(runtime_).relativeDirectory=="GameSproutRuntime" && find(runtime_).responsibility==runtimeDuty_, "Invalid edit damaged assignment");
        if (live_) { select(main_); step_=Step::Roster; }
        else {
            select(runtime_);
            screenshot("team.png");
            check(QDir(workspace_).rename("GameSproutRuntime","MovedRuntime"),"Cannot simulate a moved directory");
            check(!sessions_->Send(runtime_,"cwd probe",error) && !error.isEmpty(), "Missing directory silently fell back to root");
            check(QDir(workspace_).rename("MovedRuntime","GameSproutRuntime"),"Cannot restore fixture");
            configure();
            check(projects_->OpenProject(run_.filePath("other"),error),error);
            const auto other = sessions_->Sessions(projects_->ActiveProjectId());
            check(other.size()==1 && other.first().parentSessionId.isEmpty() && other.first().id!=main_,"Projects shared a coordinator");
            check(projects_->SelectProject(project_,error) && sessions_->ActiveSessionId(project_)==runtime_,"Switching project lost selection");
            step_=Step::Finish;
        }
    }
    void finish() {
        check(find(runtime_).relativeDirectory=="GameSproutRuntime/Api" && find(runtime_).responsibility==runtimeDuty_, "Lost configured assignment");
        if (!restore_) {
            QSaveFile f(run_.filePath("identities.json"));
            const auto bytes=QJsonDocument(graph()).toJson();
            check(f.open(QIODevice::WriteOnly) && f.write(bytes)==bytes.size() && f.commit(),"Cannot save verification state");
        } else {
            auto* scope=widget<QLabel>("sessionScope");
            check(scope->text().contains(runtimeDuty_) && QDir::fromNativeSeparators(scope->text()).contains("GameSproutRuntime/Api"),"Central view omits assignment");
            screenshot("project-sessions.png");
        }
        std::puts("Verified project session assignments");
        step_=Step::Done;
        window_->close();
    }
    void runTurn() {
        const bool roster=step_==Step::Roster;
        const QString id=roster ? main_ : runtime_;
        auto chat=sessions_->Conversation(id);
        check(chat.error.isEmpty(),chat.error);
        if (chat.busy) return;
        if (!sent_) {
            widget<QPlainTextEdit>("messageInput")->setPlainText(roster
                ? QStringLiteral("请查项目的协作收件工具，把 Runtime、GRHI、Editor 三个子会话的名称及其相对目录原样列出，并抄录 Runtime 的完整职责编号。")
                : QStringLiteral("请在自己当前绑定的工作目录通过 read_file 实际重新读取相对路径 scope.txt，原样回答文件的这一行。"));
            auto* send=widget<QPushButton>("sendButton");
            check(send->isEnabled(),"Send disabled");
            send->click();
            sent_=true;
            return;
        }
        check(!chat.messages.isEmpty() && chat.messages.last().role=="assistant","No assistant answer");
        const auto answer=chat.messages.last().text;
        sent_=false;
        if (roster) {
            check(answer.contains(runtimeDuty_) && answer.contains("GameSproutRuntime") && answer.contains("GameSproutEditor") &&
                  answer.contains("GRHI"),"Coordinator did not obtain configured team: "+answer);
            select(runtime_); step_=Step::Runtime;
            return;
        }
        const QString directory=find(runtime_).relativeDirectory;
        const QString prefix=restore_ ? "RESTORED-" : step_==Step::Runtime ? "ENGINE-" : "API-";
        check(answer.contains(prefix+run_.dirName()) && !answer.contains("DECOY"),"Wrong workspace evidence: "+answer);
        bool read=false;
        for (const auto& r : tools_->Records(runtime_))
            if (r.status=="completed" && r.call.name=="read_file" && r.call.turnId==chat.lastTurnId &&
                QDir(r.call.cwd)==QDir(QDir(workspace_).filePath(directory))) read=true;
        check(read,"Actual project tool did not read from the assigned cwd");
        if (step_==Step::Runtime) {
            initialThread_=find(runtime_).threadId;
            check(!initialThread_.isEmpty(),"Runtime has no thread");
            configure(); step_=Step::Rebound;
        } else {
            check(find(runtime_).threadId==initialThread_,"Editing the directory replaced Runtime's thread");
            step_=Step::Finish;
        }
    }
    bool Initialize(AgentApp::AgentViewApi* api) override {
        timer_.start();
        return AgentGetModule(api,projects_,ProjectModule) && AgentGetModule(api,sessions_,SessionModule) && AgentGetModule(api,tools_,ToolRunModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        for (auto* w : QApplication::topLevelWidgets()) if ((window_=qobject_cast<QMainWindow*>(w))) {
            window_->setAttribute(Qt::WA_DontShowOnScreen); break;
        }
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (step_==Step::Done) return;
        check(window_ && timer_.elapsed()<215000, "Project session acceptance timed out");
        if (step_==Step::Setup) setup();
        else if (step_==Step::Finish) finish();
        else runTurn();
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(ProjectSessionView)
