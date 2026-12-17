#include "IProjectModule.h"
#include "ISessionModule.h"
#include "IToolRunModule.h"
#include "SessionTreeDriver.h"
#include "../Modules/Shared/SessionDirectories.h"

#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QDockWidget>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QLabel>
#include <QListWidget>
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
    const QDir run_{QFileInfo(qApp->property("agentapp.dataDirectory").toString()).absolutePath()};
    const QDir base_{qEnvironmentVariable("AGENT_ASSIGN_ROOT")};
    const QString workspace_ = base_.filePath("GameSprout");
    const QString pass_ = qEnvironmentVariable("AGENT_ASSIGN_PASS");
    const bool restore_ = pass_ == "restore" || pass_ == "defaults";
    const bool live_ = qEnvironmentVariableIntValue("AGENT_ASSIGN_LIVE") == 1;
    const QString runtimeDuty_ = live_ ? "ENGINE-DUTY-" + run_.dirName() : QStringLiteral("维护运行时资源接口与生命周期");
    const QStringList foundationRoots_{"GFoundation","GFoundationApi","GFoundationTests"};
    QString project_, main_, runtime_, foundation_, initialThread_;
    enum class Step { Setup, Roster, Foundation, Runtime, Rebound, Finish, Done } step_ = Step::Setup;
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
    void selectModel(const QString& session, const QString& expected, const QString& target) {
        select(session);
        auto* combo = widget<QComboBox>("sessionModelProfile");
        const int first = combo->findData(QStringLiteral("service-a"));
        const int second = combo->findData(QStringLiteral("service-b"));
        check(combo->isVisibleTo(window_) && combo->isEnabled() && first >= 0 && second >= 0 &&
              combo->findData(QStringLiteral("")) >= 0 && combo->itemText(first) != combo->itemText(second),
              "The model selector must distinguish the startup default and both saved services");
        check(combo->currentIndex() >= 0 && combo->currentData().toString() == expected &&
              find(session).modelProfileId == expected, "Wrong model selection before editing session " + session);
        const int offset = combo->findData(target) - combo->currentIndex();
        combo->setFocus();
        for (int i = 0; i < qAbs(offset); ++i) {
            const auto key = offset < 0 ? Qt::Key_Up : Qt::Key_Down;
            QKeyEvent press(QEvent::KeyPress, key, Qt::NoModifier);
            QKeyEvent release(QEvent::KeyRelease, key, Qt::NoModifier);
            QApplication::sendEvent(combo, &press);
            QApplication::sendEvent(combo, &release);
        }
        check(combo->currentData().toString() == target && find(session).modelProfileId == target,
              "The model selected in the UI did not reach session " + session);
        check(widget<QLabel>("modelWindow")->text() == (target == "service-b" ? "1M" : "96K"),
              "The session window did not follow its selected model");
    }
    void verifyModelSelections() {
        const QString startup = QStringLiteral("");
        const QString first = QStringLiteral("service-a");
        const QString second = QStringLiteral("service-b");
        const QString mainTarget = restore_ ? startup : second;
        const QString childTarget = restore_ ? startup : first;
        selectModel(main_, pass_ == "restore" ? second : startup, mainTarget);
        selectModel(runtime_, pass_ == "defaults" ? startup : first, childTarget);
        if (!restore_) {
            QString error;
            check(!sessions_->SetModelProfile(runtime_, "missing-service", error) && !error.isEmpty(),
                  "An unknown model service must produce an error");
            check(find(runtime_).modelProfileId == childTarget &&
                  widget<QComboBox>("sessionModelProfile")->currentData().toString() == childTarget,
                  "Rejecting an unknown service changed the child's current model");
        }
        selectModel(main_, mainTarget, mainTarget);
        selectModel(runtime_, childTarget, childTarget);
        check(find(foundation_).modelProfileId.isEmpty(), "Editing a model changed an unrelated session");
        std::printf("Verified session model selections %s\n", qPrintable(pass_));
    }
    QJsonObject graph() const {
        QJsonObject rows;
        for (const auto& s : sessions_->Sessions(project_)) {
            rows[s.name] = QJsonObject{{"id",s.id},{"parent",s.parentSessionId},{"directory",s.relativeDirectory},
                                       {"directories",QJsonArray::fromStringList(s.relativeDirectories)},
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
    void createFoundation(QDialog* form) {
        auto* extra=form->findChild<QLineEdit*>("additionalDirectoryEdit");
        auto* add=form->findChild<QPushButton*>("addSessionDirectoryButton");
        auto* list=form->findChild<QListWidget*>("sessionDirectoryList");
        auto* promote=form->findChild<QPushButton*>("makeDefaultDirectoryButton");
        auto* remove=form->findChild<QPushButton*>("removeSessionDirectoryButton");
        auto* primary=form->findChild<QLineEdit*>("sessionDirectoryEdit");
        check(extra && add && list && promote && remove && primary,"Missing directory controls");
        primary->setText("GFoundationApi");
        for (const auto& name : QStringList{"GFoundation","GRHI","GFoundationTests"}) {
            extra->setText(name);
            add->click();
        }
        extra->setText("./GFoundation");
        add->click();
        check(list->count()==3,"Directory list did not accept additions");
        list->setCurrentRow(1);
        remove->click();
        list->setCurrentRow(0);
        promote->click();
        check(primary->text()==foundationRoots_.first() && list->count()==2,"Cannot choose the primary or remove a directory");
        form->findChild<QLineEdit*>("sessionNameEdit")->setText("Foundation");
        form->findChild<QLineEdit*>("sessionResponsibilityEdit")->setText(QStringLiteral("负责 GFoundation 实现、接口和测试"));
        check(form->grab().save(run_.filePath("multiple-directories.png")), "Cannot capture configured form");
        form->findChild<QPushButton*>("saveSessionButton")->click();
    }
    void setup() {
        widget<QLineEdit>("projectPathEdit")->setText(workspace_);
        widget<QPushButton>("openProjectButton")->click();
        project_ = projects_->ActiveProjectId();
        const auto projects = projects_->Projects();
        check(!projects.isEmpty() && projects.first().id == project_ && projects.first().path == workspace_,
              "Opening or restoring changed the logical project root");
        if (run_.path() != base_.path()) {
            const auto& project = projects.first();
            const auto drive = ProjectFileAccess::DriveBinding::forPath(workspace_);
            check(drive.available() && drive.mapped() && !drive.identity().isEmpty() &&
                  project.rootDriveIdentity == drive.identity(), "Lost mapped project binding");
        }
        auto rows = sessions_->Sessions(project_);
        check(!rows.isEmpty() && rows.first().parentSessionId.isEmpty() && rows.first().relativeDirectory == ".", "Missing project coordinator");
        main_ = rows.first().id;
        if (!restore_) {
            check(rows.size()==1 && sessions_->ActiveSessionId(project_)==main_ && rows.first().threadId.isEmpty(),
                  "A new project must select one cold coordinator");
            auto* form=SessionTreeDriver::openForm(window_,"createSessionButton");
            if (!live_) {
                auto* model = form->findChild<QComboBox*>("assignmentModel");
                check(model && model->findData("service-a") >= 0, "Missing model picker in add-session dialog");
                model->setCurrentIndex(model->findData("service-a"));
            }
            SessionTreeDriver::fill(form,"Runtime",runtimeDuty_,"GameSproutRuntime","addAnotherSessionButton");
            check(form->isVisible() && form->findChild<QLineEdit*>("sessionNameEdit")->text().isEmpty(),"Cannot add the next assignment");
            SessionTreeDriver::fill(form,"GRHI",QStringLiteral("图形硬件抽象"),"GRHI","addAnotherSessionButton");
            SessionTreeDriver::fill(form,"Editor",QStringLiteral("编辑器窗口和工具"),"GameSproutEditor","addAnotherSessionButton");
            createFoundation(form);
            check(!form->isVisible(), "Assignment form did not save");
        }
        rows = sessions_->Sessions(project_);
        auto* tree = widget<QTreeWidget>("sessionTree");
        auto* mainRow = SessionTreeDriver::row(tree,main_);
        check(rows.size()==5 && mainRow->parent()==tree->topLevelItem(0), "Invalid project hierarchy");
        for (const auto& s : rows) {
            if (s.id==main_) continue;
            auto* child = SessionTreeDriver::row(tree,s.id);
            check(s.parentSessionId==main_ && child->parent()==mainRow && child->childCount()>0, "Component lost its coordinator or agent subtree");
            if (s.name=="Runtime") runtime_ = s.id;
            if (s.name=="Foundation") foundation_ = s.id;
            if (s.name=="GRHI") check(s.relativeDirectories==QStringList{"GRHI"}, "Legacy single-directory assignment is invalid");
        }
        check(!runtime_.isEmpty(), "Missing Runtime");
        const auto foundation=find(foundation_);
        check(foundation.relativeDirectories==foundationRoots_ && foundation.relativeDirectory==foundationRoots_.first(),
              "Multiple directories were lost or reordered");
        if (restore_) {
            QFile f(run_.filePath("identities.json"));
            check(f.open(QIODevice::ReadOnly) && QJsonDocument::fromJson(f.readAll()).object()==graph(),
                  "A restart changed project topology, assignments or threads");
            check(sessions_->ActiveSessionId(project_)==runtime_, "Restart lost the current session");
            if (!live_) verifyModelSelections();
            initialThread_=find(runtime_).threadId;
            if (live_) select(foundation_);
            step_=live_ ? Step::Foundation : Step::Finish;
            return;
        }
        QString error;
        check(sessions_->ConfigureChildSessionWithDirectories(foundation_,foundation.name,foundation.responsibility,
                                                              foundationRoots_+QStringList{"./GFoundation"},error)
              && find(foundation_).relativeDirectories==foundationRoots_,"Alias duplicated an existing directory");
        check(!sessions_->ConfigureChildSessionWithDirectories(foundation_,"Changed","Changed",{"GFoundation","../other"},error)
              && !sessions_->ConfigureChildSessionWithDirectories(foundation_,"Changed","Changed",{},error)
              && find(foundation_).relativeDirectories==foundationRoots_ && find(foundation_).name==foundation.name,
              "An invalid edit replaced a valid multi-directory assignment");
        select(foundation_);
        auto* edit=SessionTreeDriver::openForm(window_,"editSessionButton");
        check(edit->findChild<QListWidget*>("sessionDirectoryList")->count()==2,"Editing lost additional directories");
        edit->reject();
        check(widget<QLabel>("sessionScope")->text().contains("GFoundationTests"),"Missing additional directory on central page");
        check(QDir(workspace_).rename("GFoundationTests","MovedTests"),"Cannot move additional directory");
        check(!sessions_->Send(foundation_,"scope probe",error) && !error.isEmpty(),"Missing additional directory was silently dropped");
        check(QDir(workspace_).rename("MovedTests","GFoundationTests"),"Cannot restore additional directory");
        check(!sessions_->ConfigureChildSession(main_,"X","Y","GRHI",error), "Coordinator was reassigned");
        check(!sessions_->ConfigureChildSession(runtime_,"Editor","bad","GRHI",error), "Duplicate name accepted");
        check(!sessions_->ConfigureChildSession(runtime_,"Runtime","bad","../other",error), "External assignment accepted");
        check(!sessions_->ConfigureChildSession(runtime_,"Runtime","bad","missing-dir",error), "Missing directory accepted");
        check(find(runtime_).relativeDirectory=="GameSproutRuntime" && find(runtime_).responsibility==runtimeDuty_, "Invalid edit damaged assignment");
        if (live_) { select(main_); step_=Step::Roster; }
        else {
            verifyModelSelections();
            screenshot("team.png");
            check(QDir(workspace_).rename("GameSproutRuntime","MovedRuntime"),"Cannot simulate a moved directory");
            check(!sessions_->Send(runtime_,"cwd probe",error) && !error.isEmpty(), "Missing directory silently fell back to root");
            check(QDir(workspace_).rename("MovedRuntime","GameSproutRuntime"),"Cannot restore fixture");
            configure();
            check(projects_->OpenProject(base_.filePath("other"),error),error);
            const auto other = sessions_->Sessions(projects_->ActiveProjectId());
            check(other.size()==1 && other.first().parentSessionId.isEmpty() && other.first().id!=main_,"Projects shared a coordinator");
            check(projects_->SelectProject(project_,error) && sessions_->ActiveSessionId(project_)==runtime_,"Switching project lost selection");
            step_=Step::Finish;
        }
    }
    void finish() {
        check(find(runtime_).relativeDirectory=="GameSproutRuntime/Api" && find(runtime_).responsibility==runtimeDuty_, "Lost configured assignment");
        const auto project = projects_->Projects().first();
        QString error;
        for (const auto& session : sessions_->Sessions(project_)) {
            const auto roots = SessionDirectories::workspace(project, session, error);
            QStringList expected;
            for (const auto& dir : session.relativeDirectories)
                expected.append(QDir::cleanPath(QDir(workspace_).filePath(dir)));
            check(!roots.isEmpty() && roots == expected, "Wrong logical session workspace: " + error);
        }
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
        const bool foundation=step_==Step::Foundation;
        const QString id=roster ? main_ : foundation ? foundation_ : runtime_;
        auto chat=sessions_->Conversation(id);
        check(chat.error.isEmpty(),chat.error);
        if (chat.busy) return;
        if (!sent_) {
            widget<QPlainTextEdit>("messageInput")->setPlainText(roster
                ? QStringLiteral("请用 collaboration_inbox 查当前项目的会话分工表。根据返回的 peers，列出每个会话的 name 和 relative_directories，再抄录 Runtime 的 responsibility 原文。收到分工表就直接作答。")
                : foundation ? QStringLiteral("请实际调用三次 read_file，读取 GFoundation、GFoundationApi、GFoundationTests 各自的 scope.txt。每次使用相对路径 scope.txt 和对应的 root，默认目录可不传 root。逐行报告三个文件当前的完整原文。")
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
                  answer.contains("GRHI") && answer.contains("GFoundationApi") && answer.contains("GFoundationTests"),
                  "Coordinator did not obtain configured team: "+answer);
            select(foundation_); step_=Step::Foundation;
            return;
        }
        if (foundation) {
            QStringList seen;
            for (const auto& record : tools_->Records(id)) {
                if (record.status!="completed" || record.call.name!="read_file" || record.call.turnId!=chat.lastTurnId) continue;
                const auto label=record.call.arguments.value("root").toString(foundationRoots_.first());
                if (QDir(record.call.cwd)==QDir(QDir(workspace_).filePath(label))) seen.append(label);
            }
            for (const auto& directory : foundationRoots_) {
                QFile file(QDir(workspace_).filePath(directory+"/scope.txt"));
                check(file.open(QIODevice::ReadOnly) && answer.contains(QString::fromUtf8(file.readAll())) && seen.contains(directory),
                      "No independent read from "+directory+": "+answer);
            }
            select(runtime_); step_=restore_ ? Step::Rebound : Step::Runtime;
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
