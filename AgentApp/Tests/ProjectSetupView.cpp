#include "IProjectModule.h"
#include "ISessionModule.h"
#include "SessionTreeDriver.h"
#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QDockWidget>
#include <QDir>
#include <QFile>
#include <QFileSystemModel>
#include <QFrame>
#include <QLabel>
#include <QMainWindow>
#include <QPointer>
#include <QRadioButton>
#include <cstdio>

namespace {
void require(bool condition, const char* reason) {
    if (!condition) throw std::runtime_error(reason);
}
template<class T> T* control(QWidget* parent, const char* name) {
    auto* widget = parent->findChild<T*>(name);
    require(widget != nullptr, name);
    return widget;
}

class ProjectSetupView final : public AgentApp::IAgentView {
    QMainWindow* window_ = nullptr;
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    const QDir root_{qEnvironmentVariable("AGENT_SETUP_WORK")};
    QPointer<QDialog> dialog_;
    QFrame *runtime_ = nullptr, *editor_ = nullptr;
    int step_ = 0;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api,projects_,ProjectModule) && AgentGetModule(api,sessions_,SessionModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        for (auto* w : QApplication::topLevelWidgets())
            if ((window_ = qobject_cast<QMainWindow*>(w))) {
                window_->setAttribute(Qt::WA_DontShowOnScreen);
                window_->resize(1500, 900);
                window_->resizeDocks({control<QDockWidget>(window_, "HierarchyUI")}, {340}, Qt::Horizontal);
                break;
            }
    }
    void open(const QString& folder) {
        auto* button = control<QPushButton>(window_, "newProjectButton");
        require(button->isEnabled(), "new project button disabled");
        button->click();
        dialog_.clear();
        for (auto* widget : QApplication::topLevelWidgets())
            if (widget->objectName() == "projectSetupDialog" && widget->isVisible())
                dialog_ = qobject_cast<QDialog*>(widget);
        if (!dialog_) std::fprintf(stderr, "No visible setup dialog at step %d\n", step_);
        require(dialog_ && dialog_->objectName() == "projectSetupDialog", "new project dialog did not open");
        control<QLineEdit>(dialog_, "setupRoot")->setText(root_.filePath(folder));
        require(control<QLineEdit>(dialog_, "setupName")->text() == folder, "directory name suggestion missing");
    }
    QFrame* add(const QString& name, const QString& duty) {
        control<QPushButton>(dialog_, "addSetupChild")->click();
        auto* card = dialog_->findChildren<QFrame*>("childSetupCard").last();
        control<QLineEdit>(card, "childName")->setText(name);
        control<QLineEdit>(card, "childDuty")->setText(duty);
        return card;
    }
    void scopes(QFrame* card, const QStringList& dirs) {
        control<QPushButton>(card, "chooseSetupScopes")->click();
        QDialog* picker = nullptr;
        for (auto* item : dialog_->findChildren<QDialog*>("scopePicker"))
            if (item->isVisible()) picker = item;
        require(picker && picker->objectName() == "scopePicker", "scope picker missing");
        auto* view = control<QTreeView>(picker, "scopeTree");
        auto* model = qobject_cast<QFileSystemModel*>(view->model());
        require(model && model->filePath(view->rootIndex()) == root_.filePath("Engine"), "wrong picker root");
        for (const auto& dir : dirs) {
            auto index = model->index(root_.filePath("Engine/" + dir));
            require(index.isValid() && model->setData(index, Qt::Checked, Qt::CheckStateRole), "cannot select directory");
        }
        control<QPushButton>(picker, "acceptScopes")->click();
        require(control<QLineEdit>(card, "childScopes")->text().contains(dirs.last()), "picker result lost");
    }
    void submit() { control<QPushButton>(dialog_, "confirmProject")->click(); }
    void invalid(const QString& message) {
        submit();
        require(dialog_->isVisible() && control<QLabel>(dialog_, "setupError")->text().contains(message) &&
                projects_->Projects().size() == 1, "invalid input partially applied or wrong feedback");
    }
    void verify(bool restore) {
        const auto projects = projects_->Projects();
        require(projects.size() == 2 && projects.first().name == "Empty", "unexpected project count");
        const auto bare = sessions_->Sessions(projects.first().id);
        require(bare.size() == 1 && bare.first().parentSessionId.isEmpty(), "main-only project incorrect");
        const auto project = projects.last();
        require(project.name == "Engine Studio" && project.id == projects_->ActiveProjectId() &&
                projects_->ExecutionMode() == ProjectCollaborationMode::Serial, "incorrect active project");
        const auto ss = sessions_->Sessions(project.id);
        require(ss.size() == 3 && ss[0].parentSessionId.isEmpty() && sessions_->ActiveSessionId(project.id) == ss[0].id,
                "main session missing or wrong selection");
        require(ss[0].modelProfileId == "long" && ss[1].modelProfileId == "compact" && ss[2].modelProfileId.isEmpty(),
                "Project setup lost independent model selections");
        require(control<QLabel>(window_, "modelWindow")->text() == "1M" && !window_->findChild<QComboBox*>("contextBudget"),
                "Main session must show its model window read-only before first use");
        auto* tree = control<QTreeWidget>(window_, "sessionTree");
        auto* main = SessionTreeDriver::row(tree, ss[0].id);
        require(tree->currentItem() == main && main->parent()->text(0) == project.name &&
                main->parent()->isExpanded() && main->isExpanded(), "main session not selected or tree collapsed");
        const QStringList expectedNames{"Runtime","Editor"};
        const QList<QStringList> directories{{"Runtime","Shared/Api"},{"Editor","Shared/Api"}};
        const QStringList duties{QStringLiteral("维护运行时"),QStringLiteral("开发编辑器")};
        QStringList ids{project.id, ss[0].id};
        for (int i = 0; i < 2; ++i) {
            const auto& s = ss[i+1];
            require(s.parentSessionId == ss[0].id && s.name == expectedNames[i] &&
                    s.relativeDirectories == directories[i] && s.relativeDirectory == directories[i].first() &&
                    s.responsibility == duties[i], "persisted assignment mismatch");
            auto* node = SessionTreeDriver::row(tree, s.id);
            require(node->parent() == main && node->isExpanded() && node->childCount() > 0 &&
                    node->toolTip(0).contains(duties[i]), "tree missing child, agent or duty");
            const auto labelWidth = tree->columnWidth(0) - 3 * tree->indentation() - tree->iconSize().width() - 10;
            require(tree->fontMetrics().horizontalAdvance(s.name) <= labelWidth, "child session name truncated");
            ids.append(s.id);
        }
        QFile evidence(root_.filePath("identity"));
        if (restore) {
            require(evidence.open(QIODevice::ReadOnly) && evidence.readAll() == ids.join('\n').toUtf8(), "restart changed IDs");
        } else {
            require(evidence.open(QIODevice::WriteOnly) && evidence.write(ids.join('\n').toUtf8()) > 0, "identity write failed");
            require(window_->grab().save(root_.filePath("project-tree.png")), "tree capture failed");
        }
        std::puts("Verified project setup");
        step_ = 99;
        window_->close();
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (step_ == 99) return;
        if (qEnvironmentVariable("AGENT_SETUP_PASS") == "restore") { verify(true); return; }
        switch (step_++) {
        case 0:
            open("Empty");
            dialog_->reject();
            require(projects_->Projects().isEmpty(), "cancel created a project");
            break;
        case 1:
            open("Empty");
            submit();
            require(projects_->Projects().size() == 1 && !dialog_->isVisible(), "could not create main-only project");
            break;
        case 2:
            open("Empty");
            invalid(QStringLiteral("已经"));
            dialog_->reject();
            break;
        case 3: {
            open("Engine");
            control<QLineEdit>(dialog_, "setupName")->setText("Engine Studio");
            require(!dialog_->findChild<QRadioButton*>("setupParallel"), "project contains a global setting");
            auto* mainModel = control<QComboBox>(dialog_, "mainModelProfile");
            mainModel->setCurrentIndex(mainModel->findData("long"));
            runtime_ = add("Runtime", QStringLiteral("维护运行时"));
            auto* childModel = control<QComboBox>(runtime_, "childModelProfile");
            childModel->setCurrentIndex(childModel->findData("compact"));
            auto* disposable = add("Unused", "Unused");
            control<QPushButton>(disposable, "removeSetupChild")->click();
            editor_ = add("Editor", QStringLiteral("开发编辑器"));
            scopes(runtime_, {"Runtime","Shared/Api"});
            invalid(QStringLiteral("第 2 个"));
            break;
        }
        case 4:
            scopes(editor_, {"Editor","Shared/Api"});
            control<QLineEdit>(editor_, "childName")->setText("runtime");
            invalid(QStringLiteral("重复"));
            control<QLineEdit>(editor_, "childName")->setText("Editor");
            break;
        case 5:
            require(dialog_->grab().save(root_.filePath("project-setup.png")), "form capture failed");
            submit();
            require(!dialog_->isVisible(), "complete setup rejected");
            break;
        default: verify(false);
        }
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(ProjectSetupView)
