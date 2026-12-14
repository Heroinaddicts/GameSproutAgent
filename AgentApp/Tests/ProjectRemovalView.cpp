#include "IProjectModule.h"
#include "IProjectExecutionModule.h"
#include "IProjectRemoval.h"
#include "ISessionModule.h"
#include "SessionTreeDriver.h"
#include <QApplication>
#include <QDir>
#include <QFile>
#include <QMainWindow>
#include <QMenu>
#include <QMessageBox>
#include <QToolButton>

namespace {
void require(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

class ProjectRemovalView final : public AgentApp::IAgentView {
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    IProjectExecutionModule* execution_ = nullptr;
    bool finished_ = false;
    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api, projects_, ProjectModule) && AgentGetModule(api, sessions_, SessionModule)
            && AgentGetModule(api, execution_, ProjectExecutionModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void Release(AgentApp::AgentViewApi*) override {}

    void choose(QTreeWidget* tree, int index, bool confirm) {
        auto* row = tree->topLevelItem(index);
        require(row != nullptr, "missing project in tree");
        auto* button = qobject_cast<QToolButton*>(tree->itemWidget(row, 1));
        require(button && button->menu(), "missing project actions");
        auto* menu = button->menu();
        emit tree->customContextMenuRequested(tree->visualItemRect(row).center());
        require(menu->isVisible(), "right click did not open this project's menu");
        menu->hide();
        auto* action = menu->findChild<QAction*>("removeProject");
        require(action && menu->actions().contains(action) && action->text() == QStringLiteral("删除项目…"), "missing remove action");
        action->trigger();
        auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        require(box && box->text().contains(row->text(0)) &&
            box->informativeText().contains(QDir::toNativeSeparators(row->toolTip(0))), "incorrect confirmation target");
        require(box->buttonRole(box->defaultButton()) == QMessageBox::RejectRole, "destructive default");
        for (auto* b : box->buttons()) {
            if (box->buttonRole(b) == (confirm ? QMessageBox::DestructiveRole : QMessageBox::RejectRole)) {
                b->click();
                return;
            }
        }
        throw std::runtime_error("confirmation button missing");
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (finished_) return;
        finished_ = true;
        QMainWindow* window = nullptr;
        for (auto* w : QApplication::topLevelWidgets()) if ((window = qobject_cast<QMainWindow*>(w))) break;
        require(window != nullptr, "missing main window");
        auto* tree = window->findChild<QTreeWidget*>("sessionTree");
        require(tree != nullptr, "missing tree");
        auto* removal = dynamic_cast<IProjectRemoval*>(projects_);
        require(removal != nullptr, "missing removal service");
        QDir root(qEnvironmentVariable("AGENT_REMOVAL_WORK"));
        QString error;
        if (qEnvironmentVariable("AGENT_REMOVAL_PASS") == "remove") {
            for (const auto& name : {"Alpha", "Beta", "Gamma"})
                require(projects_->OpenProject(root.filePath(name), error), qPrintable(error));
            const auto ids = projects_->Projects();
            const auto beta = ids.at(1).id, gamma = ids.at(2).id;
            require(sessions_->CreateSession(beta, "Component", error), qPrintable(error));
            const auto owner = sessions_->ActiveSessionId(beta);
            require(QFile::copy(QDir(projects_->DataDirectory()).filePath("sessions.json"), root.filePath("old-sessions.json")),
                    "could not save crash fixture");
            QFile saved(root.filePath("old-owner"));
            require(saved.open(QIODevice::WriteOnly) && saved.write(owner.toUtf8()) > 0, "could not save owner");
            choose(tree, 1, false);
            require(tree->topLevelItemCount() == 3 && projects_->ActiveProjectId() == gamma, "cancel removed or switched project");
            require(execution_->Prepare(beta, owner, owner, {}, []{}), "could not queue work");
            require(!removal->RemoveProject(beta, error) && !error.isEmpty() && tree->topLevelItemCount() == 3, "removed busy project");
            require(execution_->CancelQueued(owner), "queue cancellation failed");
            choose(tree, 1, true);
            require(tree->topLevelItemCount() == 2 && projects_->ActiveProjectId() == gamma &&
                sessions_->Sessions(beta).isEmpty() && sessions_->ActiveSessionId(beta).isEmpty(), "non-active removal was not scoped");
            require(removal->RemoveProject(gamma, error) && projects_->ActiveProjectId() == ids.first().id, "active fallback failed");
            choose(tree, 0, true);
            require(!removal->RemoveProject(beta, error), "already removed project still addressable");
        }
        require(projects_->Projects().isEmpty() && projects_->ActiveProjectId().isEmpty() &&
            tree->topLevelItemCount() == 0 && tree->currentItem() == nullptr, "removed project reappeared");
        if (qEnvironmentVariable("AGENT_REMOVAL_PASS") == "restore") {
            require(projects_->OpenProject(root.filePath("Beta"), error), qPrintable(error));
            require(sessions_->Sessions(projects_->ActiveProjectId()).size() == 1, "re-added project inherited old sessions");
        }
        std::puts("Verified project removal");
        window->close();
    }
};
}
AgentViewInstance(ProjectRemovalView)
