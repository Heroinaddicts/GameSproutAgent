#include "AgentLauncherApi.h"
#include "IAgentHistory.h"
#include "IWorkbenchNavigation.h"
#include "SessionTreeDriver.h"
#include <QApplication>
#include <QComboBox>
#include <QDateTime>
#include <QDockWidget>
#include <QMainWindow>
#include <QSlider>
#include <QTextBrowser>
#include <cstdio>

namespace {
void check(bool ok,const char* msg) { if (!ok) throw std::runtime_error(msg); }

class StoredTraceView final : public AgentApp::IAgentView {
    QMainWindow* window_=nullptr;
    IWorkspaceTree* nav_=nullptr;
    IAgentHistory* history_=nullptr;
    bool done_=false;
    template<class T> T* widget(const char* name) {
        auto* w=window_->findChild<T*>(name);
        check(w,name);
        return w;
    }
    bool Initialize(AgentApp::AgentViewApi* api) override {
        nav_=api->GetAgentView<IWorkspaceTree>("HierarchyUI");
        history_=api->GetAgentModule<IAgentHistory>("AgentRunModule");
        return nav_ && history_;
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        for(auto* w:QApplication::topLevelWidgets()) if ((window_=qobject_cast<QMainWindow*>(w))) {
            window_->setAttribute(Qt::WA_DontShowOnScreen);
            break;
        }
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (done_) return;
        done_=true;
        AgentTraceRef ref{qEnvironmentVariable("REPLAY_SESSION"),qEnvironmentVariable("REPLAY_THREAD"),qEnvironmentVariable("REPLAY_TURN"),{}};
        const auto pid=qEnvironmentVariable("REPLAY_PROJECT");
        const auto home=qEnvironmentVariable("REPLAY_EVIDENCE");
        const auto number=qEnvironmentVariableIntValue("REPLAY_TICKET");
        const auto events=history_->Timeline(ref);
        check(!events.isEmpty() && events.first().itemId=="running" && events.last().itemId=="completed","missing native boundaries");
        int calls=0, outputs=0, failed=-1, delivered=-1;
        for(int i=0;i<events.size();++i) {
            const auto& e=events[i];
            if (e.kind=="tool-start") ++calls;
            if (e.kind=="tool-result") ++outputs;
            if (e.ticket!=number) continue;
            if(e.outcome=="error") failed=i;
            if(e.outcome=="delivered") delivered=i;
        }
        check(calls==3 && outputs==3 && failed>=0 && delivered>failed,"wrong number or order of calls and receipts");
        check(nav_->OpenSession(pid,ref.sessionId),"cannot select session");
        nav_->SelectRound(ref);
        auto* browser=widget<QTextBrowser>("agentTimeline");
        auto* details=widget<QTextBrowser>("agentDetails");
        auto* picker=widget<QComboBox>("workbenchTurn");
        auto* slider=widget<QSlider>("traceReplay");
        auto* orders=widget<QDockWidget>("CollaborationUI");
        check(picker->currentData()==ref.parentTurnId && !orders->isVisible(),"initial selection mixed");
        auto end=browser->toPlainText();
        const int reference = qEnvironmentVariableIntValue("REPLAY_REFERENCE");
        if (reference) {
            check(events.first().ticket == number && events.at(1).ticket == reference, "Missing assignment or inbox reference");
            slider->setValue(2);
            check(details->toPlainText().contains("#"+QString::number(number)) &&
                  !details->toPlainText().contains("#"+QString::number(reference)),
                  "Reading another ticket changed the task owner in the inspector");
            slider->setValue(slider->maximum());
        }
        check(end.contains(QStringLiteral("修正后交付成功")) && end.contains(QStringLiteral("已签收")) &&
            details->toPlainText().contains(QStringLiteral("修正后交付成功")), "missing success, later sign or detail");
        slider->setValue(failed);
        check(browser->toPlainText().contains(QStringLiteral("交付失败")) &&
            !browser->toPlainText().contains(QStringLiteral("已签收")) &&
            !details->toPlainText().contains(QStringLiteral("修正后交付成功")), "replay exposed a future event");
        slider->setValue(slider->maximum());
        QCoreApplication::sendPostedEvents(nullptr,QEvent::LayoutRequest);
        check(window_->grab().save(home+"/replay.png"),"capture failed");
        browser->anchorClicked(QUrl("ticket:"+QString::number(number)));
        check(orders->isVisibleTo(window_) && widget<QWidget>("showOrderHistory")->isVisibleTo(window_) &&
              widget<QComboBox>("collaborationRequests")->currentData().toLongLong()==number,"ticket opens wrong dock");
        nav_->SelectRound(ref);
        check(!orders->isVisible(),"ticket actions leaked into read-only Agent page");
        std::printf("Verified native replay %d events, %d calls, %d receipts, span %lld ms\n",
                    int(events.size()),calls,outputs,events.last().observedMs-events.first().observedMs);
        window_->close();
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(StoredTraceView)
