#include "ITraceModule.h"
#include "ui_TracePanel.h"

#include <QAction>
#include <QApplication>
#include <QDockWidget>
#include <QMainWindow>
#include <QMenu>
#include <QPointer>
#include <QThread>
#include <cstdio>
#include <cstdlib>

using namespace AgentApp;

namespace {
    class TraceView final : public IAgentView, public ICountListener {
        void BeforeInitialize(AgentViewApi* api) override {
            std::puts("probe.view.before");
            AgentGetModule(api, module_, TraceModule);
            if (!module_ || api->FindAgentView("TraceView") != this) {
                std::puts("probe.view.incomplete-registry");
            }
            RegistInitializedCallback([api](AgentViewApi* target) {
                std::puts("probe.view.initialized-callback");
                return target == api;
            }, __FILE__, __LINE__);
            RegistLaunchedCallback([api](AgentViewApi* target) {
                std::puts("probe.view.launched-callback");
                return target == api;
            }, __FILE__, __LINE__);
        }

        bool Initialize(AgentViewApi* api) override {
            std::puts("probe.view.initialize");
            if (!qApp || qApp->thread() != QThread::currentThread() || !module_) return false;
            panel_ = new QWidget;
            ui_.setupUi(panel_);
            dock_ = api->AddDock("TraceView", panel_, AgentDockArea::Right);
            if (!dock_) return false;
            auto* duplicatePanel = new QWidget;
            if (auto* duplicate = api->AddDock("TraceView", duplicatePanel)) {
                api->RemoveDock(duplicate);
                return false;
            }
            delete duplicatePanel;
            page_ = new QWidget;
            if (!api->SetCentralPage("TracePage", page_)) return false;
            auto* otherPage = new QWidget;
            if (api->SetCentralPage("OtherPage", otherPage)) return false;
            api->RemoveCentralPage(otherPage);
            delete otherPage;
            QObject::connect(ui_.incrementButton, &QPushButton::clicked, panel_,
                             [this]() { module_->Increment(); });
            return true;
        }

        bool Launch(AgentViewApi*) override {
            std::puts("probe.view.launch");
            if (!module_->Subscribe(this)) return false;
            ui_.countLabel->setNum(module_->Count());
            return std::getenv("AGENT_TEST_FAIL_VIEW") == nullptr;
        }

        void LaunchFinished(AgentViewApi* api) override {
            std::puts("probe.view.launch-finished");
            api->FindAgentView("TraceView")->Show();
            ui_.incrementButton->click();
        }
        void Update(AgentViewApi* api) override {
            auto* host = qobject_cast<QMainWindow*>(dock_->parentWidget());
            if (!host || host->centralWidget() != page_ || host->dockWidgetArea(dock_) != Qt::RightDockWidgetArea ||
                dock_->widget() != panel_ || !dock_->isAncestorOf(panel_)) {
                std::puts("probe.view.wrong-dock");
            }
            if (!panel_->isVisible() || ui_.countLabel->text() != QStringLiteral("1")) {
                std::puts("probe.view.wrong-presentation");
            }
            std::puts("probe.view.update");
            auto* menu = host ? host->findChild<QMenu*>(QStringLiteral("viewMenu")) : nullptr;
            if (!menu || !menu->actions().contains(dock_->toggleViewAction())) {
                std::puts("probe.view.missing-menu-action");
            }
            dock_->setFloating(true);
            if (!dock_->isFloating() || dock_->widget() != panel_) std::puts("probe.view.failed-to-float");
            dock_->setFloating(false);
            if (dock_->isFloating()) std::puts("probe.view.failed-to-redock");
            dock_->close();
            if (dock_->isVisible() || dock_->toggleViewAction()->isChecked()) {
                std::puts("probe.view.failed-to-close");
            }
            dock_->toggleViewAction()->trigger();
            if (!panel_->isVisible()) std::puts("probe.view.failed-to-reopen");
            api->FindAgentView("TraceView")->Hide();
            if (panel_->isVisible()) std::puts("probe.view.still-visible");
            if (!host || !host->isVisible()) std::puts("probe.view.hidden-host");
        }
        void OnCountChanged(int value) override {
            ui_.countLabel->setNum(value);
            std::puts("probe.view.event");
        }
        void Show() override {
            dock_->show();
            dock_->raise();
            std::puts("probe.view.show");
        }
        void Hide() override {
            dock_->hide();
            std::puts("probe.view.hide");
        }
        void Release(AgentViewApi* api) noexcept override {
            if (module_) module_->Unsubscribe(this);
            QPointer<QDockWidget> removedDock(dock_);
            QPointer<QWidget> removedPanel(panel_);
            if (dock_) api->RemoveDock(dock_);
            else delete panel_;
            if (removedDock || removedPanel) std::puts("probe.view.dangling-dock");
            if (page_) {
                api->RemoveCentralPage(page_);
                if (page_) {
                    std::puts("probe.view.dangling-page");
                    delete page_.data();
                }
            }
            dock_ = nullptr;
            panel_ = nullptr;
            module_ = nullptr;
            std::puts("probe.view.release");
        }

        QWidget* panel_ = nullptr;
        QPointer<QWidget> page_;
        QDockWidget* dock_ = nullptr;
        Ui::TracePanel ui_;
        ITraceModule* module_ = nullptr;
    };
} // namespace

AgentViewInstance(TraceView)
