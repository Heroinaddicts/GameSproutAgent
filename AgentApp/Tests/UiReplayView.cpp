#include "SessionTreeDriver.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include "IAgentHistory.h"
#include "IApprovalModule.h"
#include <QApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QListWidget>
#include <QMainWindow>
#include <QPlainTextEdit>
#include <QTextBrowser>
#include <QTimer>
#include <cstdio>

namespace {
void check(bool ok, const QString& reason) {
    if (!ok) throw std::runtime_error(reason.toStdString());
}

class UiReplayView final : public AgentApp::IAgentView {
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    IAgentHistory* history_ = nullptr;
    IApprovalModule* approvals_ = nullptr;
    QMainWindow* window_ = nullptr;
    QTimer heart_;
    QElapsedTimer clock_, total_;
    QList<qint64> gaps_;
    QString id_, other_;
    const QString root_ = qEnvironmentVariable("AGENT_PROTOCOL_DIR");
    const int count_ = qEnvironmentVariableIntValue("AGENT_UI_REPLAY");
    enum { Setup, Start, Flood, Drain, Interrupt, Finish } phase_ = Setup;
    qint64 settled_ = 0;
    qint64 interruptedAt_ = 0;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        history_ = api->GetAgentModule<IAgentHistory>("AgentRunModule");
        return history_ && AgentGetModule(api, projects_, ProjectModule) && AgentGetModule(api, sessions_, SessionModule)
            && AgentGetModule(api, approvals_, ApprovalModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override {
        heart_.setTimerType(Qt::PreciseTimer);
        QObject::connect(&heart_, &QTimer::timeout, &heart_, [this] { gaps_.append(clock_.restart()); });
        return true;
    }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        for (auto* w : QApplication::topLevelWidgets())
            if ((window_ = qobject_cast<QMainWindow*>(w))) break;
    }
    void verify(const QString& session, const QString& label, int n) {
        const auto turns = history_->Turns(session);
        check(turns.size() == 1, "wrong turn count");
        const auto events = history_->Timeline(turns.first().root);
        check(events.size() == 2*n+3, "missing events " + QString::number(events.size()));
        for (int i=0; i<n; ++i) {
            const auto key = label + "-item-" + QString::number(i);
            check(events[2*i+1].kind=="tool-start" && events[2*i+1].itemId==key &&
                  events[2*i+2].kind=="tool-result" && events[2*i+2].itemId==key, "wrong command pairing");
        }
        check(events.last().kind == "state" && events.last().itemId == "completed" &&
              events[events.size()-2].text == "verified " + label, "missing answer");
        const auto rows = approvals_->Records(session);
        check(rows.size()==n && std::all_of(rows.cbegin(), rows.cend(), [](const auto& r){
            return r.status=="completed" && r.exitCode==0 && r.output.size()>500;
        }), "incomplete console output");
        if (session==id_) {
            auto* list=window_->findChild<QListWidget*>("commandList");
            auto* output=window_->findChild<QPlainTextEdit*>("commandOutput");
            const auto& last=rows.last();
            const auto command=last.command.join(' ');
            check(list && list->count()==n && list->currentRow()==n-1 &&
                  list->currentItem()->data(Qt::UserRole).toString()==last.requestId &&
                  list->currentItem()->text().contains(command.simplified().left(160)),
                  "command list lost the latest record or stored its visual elision");
            const auto text=output ? output->toPlainText() : QString{};
            check(!command.isEmpty() && text.contains(command) && text.contains(last.output),
                  "console elided the selected command or its output");
        }
    }
    void Update(AgentApp::AgentViewApi*) override {
        QString error;
        if (phase_ == Setup) {
            check(window_ && count_>0,"missing window or workload");
            check(projects_->SetExecutionMode(ProjectCollaborationMode::Parallel,error),error);
            check(projects_->OpenProject(root_+"/other",error),error);
            other_ = sessions_->ActiveSessionId(projects_->ActiveProjectId());
            check(sessions_->Send(other_, "peer-20", error), error);
            check(projects_->OpenProject(root_+"/project",error),error);
            id_ = sessions_->ActiveSessionId(projects_->ActiveProjectId());
            check(sessions_->Send(id_, "front-"+QString::number(count_), error), error);
            phase_ = Start;
            return;
        }
        const auto chat = sessions_->Conversation(id_);
        const auto peer = sessions_->Conversation(other_);
        check(chat.error.isEmpty() && peer.error.isEmpty(),chat.error+peer.error);
        if (phase_ == Start && chat.canInterrupt && peer.canInterrupt) {
            auto* tree = window_->findChild<QTreeWidget*>("sessionTree");
            auto* item = SessionTreeDriver::row(tree,id_)->child(0);
            tree->setCurrentItem(item);
            tree->itemClicked(item,0);
            check(window_->findChild<QTextBrowser*>("agentTimeline")->isVisible(),"timeline hidden");
            check(window_->findChild<QTextBrowser*>("agentDetails")->isVisible(),"inspector hidden");
            total_.start();
            clock_.start();
            heart_.start(10);
            QFile ready(root_+"/ready");
            check(ready.open(QIODevice::WriteOnly),"ready marker");
            phase_ = Flood;
        } else if (phase_ == Flood && !chat.busy && !peer.busy) {
            settled_ = total_.elapsed();
            phase_ = Drain;
        } else if (phase_ == Drain && total_.elapsed()-settled_ > 400) {
            verify(id_, "front-"+QString::number(count_),count_);
            verify(other_, "peer-20",20);
            const auto text = window_->findChild<QTextBrowser*>("agentTimeline")->toPlainText();
            check(text.contains("verified front-") && !text.contains("verified peer-"),"timeline did not follow");
            auto* tree = window_->findChild<QTreeWidget*>("sessionTree");
            tree->setCurrentItem(SessionTreeDriver::row(tree,other_));
            tree->setCurrentItem(SessionTreeDriver::row(tree,id_));
            check(sessions_->Send(id_, "interrupt", error),error);
            phase_ = Interrupt;
        } else if (phase_ == Interrupt && chat.canInterrupt && approvals_->Records(id_).size() > count_) {
            interruptedAt_ = total_.elapsed();
            check(sessions_->Interrupt(id_,error),error);
            phase_ = Finish;
        } else if (phase_ == Finish && !chat.busy && !qApp->property("agentappCodexBacklog").toInt()) {
            check(chat.interrupted, "interrupt lost");
            heart_.stop();
            gaps_.append(clock_.restart());
            std::sort(gaps_.begin(),gaps_.end());
            const auto p95=gaps_[gaps_.size()*95/100];
            const auto interruptMs = total_.elapsed()-interruptedAt_;
            const int peak = qApp->property("agentappCodexPeakBacklog").toInt();
            std::printf("UI_REPLAY events=%d drain_ms=%lld ticks=%lld p95_ms=%lld max_ms=%lld backlog=%d batch_us=%lld interrupt_ms=%lld update_us=%lld\n",
                2*count_+3,settled_,static_cast<long long>(gaps_.size()),p95,gaps_.last(),
                peak,qApp->property("agentappCodexMaxDispatchUs").toLongLong(),interruptMs,
                qApp->property("agentappMaxUpdateUs").toLongLong());
            std::fflush(stdout);
            check(peak > 0 && peak <= 128 && !qApp->property("agentappCodexBacklog").toInt(), "unexpected protocol backlog");
            check(interruptMs < 1500, "interrupt response too slow");
            check(p95 < 100 && gaps_.last()<500, "UI latency limit exceeded");
            qApp->quit();
        }
    }
    void Release(AgentApp::AgentViewApi*) override { heart_.stop(); }
};
}
AgentViewInstance(UiReplayView)
