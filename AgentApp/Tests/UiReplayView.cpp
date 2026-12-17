#include "SessionTreeDriver.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include "IAgentHistory.h"
#include "IApprovalModule.h"
#include <QApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QMainWindow>
#include <QPixmap>
#include <QSlider>
#include <QTextBrowser>
#include <QTimer>
#include <QUrl>
#include <algorithm>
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
    enum { Setup, Start, Flood, Drain, Interrupt, Finish, OpenTrace, FirstDelta, SecondDelta, Complete } phase_ = Setup;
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
    void openTrace() {
        auto* tree = window_->findChild<QTreeWidget*>("sessionTree");
        auto* item = SessionTreeDriver::row(tree,id_)->child(0);
        check(item,"missing primary agent");
        tree->setCurrentItem(item);
        tree->itemClicked(item,0);
        check(window_->findChild<QTextBrowser*>("agentTimeline")->isVisible(),"timeline hidden");
    }
    void verify(const QString& session, const QString& label, int n) {
        const auto turns = history_->Turns(session);
        check(turns.size() == 1, "wrong turn count");
        const auto events = history_->Timeline(turns.first().root);
        check(events.size() == 2*n+3, "missing events " + QString::number(events.size()));
        for (int i=0; i<n; ++i) {
            const auto key = label + "-item-" + QString::number(i);
            const auto& start=events[2*i+1];
            const auto& result=events[2*i+2];
            check(start.kind=="tool-start" && start.itemId==key && start.text=="commandExecution" &&
                  start.toolTarget["command"].toString().startsWith("inspect "+key+" ") &&
                  !start.toolTarget["cwd"].toString().isEmpty() &&
                  result.kind=="tool-result" && result.itemId==key && result.toolTarget["status"]=="completed" &&
                  result.toolTarget["exitCode"].toInt(-1)==0 && result.text.startsWith("return value") &&
                  !result.text.contains(key), "wrong command pairing or receipt");
        }
        check(events.last().kind == "state" && events.last().itemId == "completed" &&
              events[events.size()-2].text == "verified " + label, "missing answer");
        const auto rows = approvals_->Records(session);
        check(rows.size()==n && std::all_of(rows.cbegin(), rows.cend(), [](const auto& r){
            return r.nativeFinal && r.status=="completed" && r.exitCode==0 && r.output.size()>500;
        }), "incomplete command output");
        if (session==id_) {
            auto* timeline=window_->findChild<QTextBrowser*>("agentTimeline");
            const auto& receipt=events[2*n];
            const auto last=std::find_if(rows.cbegin(),rows.cend(),[&](const auto& r){return r.callId==receipt.itemId;});
            check(last!=rows.cend() && last->turnId==turns.first().root.parentTurnId,"missing latest command record");
            const auto command=last->command.join(' ').trimmed();
            auto text=timeline->toPlainText();
            check(!command.isEmpty() && text.count(command)==1 && !text.contains("peer-20-item-"),
                  "timeline lost, duplicated or mixed the last command");
            if (!text.mid(text.indexOf(command)).contains(last->output.trimmed())) {
                const auto at=timeline->document()->find(command);
                const auto expand=timeline->document()->find(QStringLiteral("展开全文"),at);
                const auto href=expand.charFormat().anchorHref();
                check(!expand.isNull() && expand.currentTable()==at.currentTable() &&
                      href=="event:"+QString::number(events[2*n-1].sequence),"missing expansion for the last command");
                timeline->anchorClicked(QUrl(href));
                text=timeline->toPlainText();
            }
            check(text.contains(command) && text.mid(text.indexOf(command)).contains(last->output.trimmed()),
                  "timeline elided the command or its output");
        }
    }
    void verifyInline(const QString& turn, bool busy) {
        check(total_.elapsed()<15000,"inline command did not progress at phase "+QString::number(phase_));
        const auto rows=approvals_->Records(id_);
        const auto row=std::find_if(rows.cbegin(),rows.cend(),[&](const auto& r){
            return r.sessionId==id_ && r.turnId==turn && r.callId=="inline-item-0";
        });
        if (row==rows.cend()) return;
        if (phase_==OpenTrace) {
            openTrace();
            phase_=FirstDelta;
        }
        auto* timeline=window_->findChild<QTextBrowser*>("agentTimeline");
        const auto text=timeline->toPlainText();
        const QString command="cmake --build build --config Release", first="Compiling engine.cpp",
                      second="Linking sample.exe", final="Build complete.", silent="git diff --check";
        const auto original=QStringLiteral(R"("C:\Program Files\PowerShell\7\pwsh.exe" -NoProfile -Command )")+command;
        if (!text.contains(first)) return;
        check(row->command.join(' ')==original && text.contains("PowerShell") &&
              !text.contains("pwsh.exe") && !text.contains("-NoProfile") && !text.contains("-Command"),
              "PowerShell launcher was lost or shown instead of the script");
        check(timeline->isVisible() && text.count(command)==1 && text.count(first)==1 &&
              text.indexOf(command)<text.indexOf(first) && !text.contains("peer-20-item-") &&
              !text.contains("front-") && !text.contains("interrupt-item-"),"wrong live command content or owner");
        if (phase_!=Complete) {
            check(busy && row->status=="running" && !row->nativeFinal && !row->exitCode &&
                  !text.contains(final) && !text.contains(silent) && !text.contains(QStringLiteral("退出码")),
                  "premature command completion");
            const bool initial=phase_==FirstDelta;
            if (!initial && !text.contains(second)) return;
            check(text.count(second)==(initial ? 0 : 1) && (initial || text.indexOf(first)<text.indexOf(second)),
                  "incorrect incremental command output");
            if (!initial) check(window_->grab().save(root_+"/inline-running.png"),"cannot capture live command");
            QFile marker(root_+(initial ? "/inline-delta-0" : "/inline-delta-1"));
            check(marker.open(QIODevice::NewOnly|QIODevice::WriteOnly),"cannot acknowledge visible command delta");
            phase_=initial ? SecondDelta : Complete;
            return;
        }
        if (busy || !text.contains("verified inline")) return;
        check(row->nativeFinal && row->status=="completed" && row->exitCode==0 &&
              row->output==first+'\n'+second+'\n'+final && text.count(second)==1 && text.count(final)==1 &&
              text.contains(row->output) && text.count(silent)==1 && text.indexOf(final)<text.indexOf(silent) &&
              text.count(QStringLiteral("退出码 0"))==2,"completed or empty command receipt incorrect");
        const auto events=history_->Timeline({id_,row->threadId,turn,{}});
        check(events.size()==7 && events[2].text==row->output && events[4].kind=="tool-result" &&
              events[4].itemId=="inline-item-1" && events[4].text.isEmpty() &&
              events[4].toolTarget["exitCode"].toInt(-1)==0,"empty output lost its native result");
        const auto toggle=[&](const QString& label) {
            const auto script=timeline->document()->find(command);
            const auto link=timeline->document()->find(label,script);
            const auto href=link.charFormat().anchorHref();
            check(!link.isNull() && link.currentTable()==script.currentTable() &&
                  href=="event:"+QString::number(events[1].sequence),"missing PowerShell disclosure link");
            timeline->anchorClicked(QUrl(href));
        };
        toggle(QStringLiteral("展开全文"));
        const auto expanded=timeline->toPlainText();
        check(expanded.count(original)==1 && expanded.contains(row->output),"expanded command lost its exact wrapper or output");
        toggle(QStringLiteral("收起"));
        check(timeline->toPlainText()==text,"collapsing the launcher changed the command timeline");
        check(window_->grab().save(root_+"/inline-complete.png"),"cannot capture completed commands");
        auto* replay=window_->findChild<QSlider*>("traceReplay");
        check(replay && replay->maximum()==events.size()-1,"incorrect replay range");
        replay->setValue(1);
        const auto start=timeline->toPlainText();
        check(start.contains(command) && !start.contains(first) && !start.contains(final) &&
              !start.contains(QStringLiteral("退出码")) && !start.contains(silent),"live ledger leaked past the replay cursor");
        replay->setValue(replay->maximum());
        check(timeline->toPlainText()==text,"command trace changed after replay");
        std::puts("UI_INLINE verified");
        qApp->quit();
    }
    void Update(AgentApp::AgentViewApi*) override {
        QString error;
        if (phase_ == Setup) {
            check(window_ && count_>0,"missing window or workload");
            for (auto key : {"ConsoleUI","commandList","commandOutput"})
                check(!window_->findChild<QWidget*>(key),"unexpected command panel");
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
            openTrace();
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
            // Keep the interactive handshake and screenshots outside the timed load.
            total_.restart();
            check(sessions_->Send(id_, "inline", error), error);
            phase_=OpenTrace;
        } else if (phase_>=OpenTrace) {
            verifyInline(chat.lastTurnId,chat.busy);
        }
    }
    void Release(AgentApp::AgentViewApi*) override { heart_.stop(); }
};
}
AgentViewInstance(UiReplayView)
