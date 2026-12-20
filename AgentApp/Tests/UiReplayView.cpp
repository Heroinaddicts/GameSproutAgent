#include "SessionTreeDriver.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include "IAgentHistory.h"
#include "IApprovalModule.h"
#include <QAbstractTextDocumentLayout>
#include <QApplication>
#include <QComboBox>
#include <QElapsedTimer>
#include <QFile>
#include <QLabel>
#include <QMainWindow>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollBar>
#include <QSlider>
#include <QTextBlock>
#include <QTextBrowser>
#include <QTextLayout>
#include <QTextTable>
#include <QTimer>
#include <QUrl>
#include <algorithm>
#include <cstdio>

namespace {
void check(bool ok, const QString& reason) {
    if (!ok) throw std::runtime_error(reason.toStdString());
}

void toggleCard(QTextBrowser* timeline, const QString& prefix, const QString& href, const QString& label={}) {
    const auto command=timeline->document()->find(prefix);
    check(!command.isNull() && command.currentTable(),"missing command: "+prefix);
    for (auto b=command.currentTable()->firstCursorPosition().block(); b.isValid(); b=b.next()) {
        if (QTextCursor(b).currentTable()!=command.currentTable()) break;
        for (auto i=b.begin(); !i.atEnd(); ++i) {
            auto fragment=i.fragment();
            if (fragment.charFormat().anchorHref()!=href) continue;
            check(label.isEmpty() || fragment.text().contains(label),"wrong disclosure label for "+href);
            timeline->anchorClicked(QUrl(href));
            return;
        }
    }
    check(false,"missing disclosure on command card: "+href);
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
    QString id_, other_, inlineTurn_, firstElapsed_, previousTurn_, publicationTurn_;
    const QString root_ = qEnvironmentVariable("AGENT_PROTOCOL_DIR");
    const int count_ = qEnvironmentVariableIntValue("AGENT_UI_REPLAY");
    enum { Setup, Start, Flood, Drain, Interrupt, Finish, OpenTrace, FirstDelta, SecondDelta, Complete,
           OpenPair, Pair, ClockTick, History, Locate, Single, Cleared, End, Chat, Prior,
           NewMessage, Publishing, Staged, Waiting, Published, Settled } phase_ = Setup;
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
    void acknowledge(const QString& name) const {
        QFile marker(root_+"/"+name);
        check(marker.open(QIODevice::NewOnly|QIODevice::WriteOnly),"cannot acknowledge "+name);
    }
    void capture(const QString& name) const {
        check(window_->grab().save(root_+"/inline-"+name+".png"),"cannot capture "+name);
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
            const QString prefix="inspect "+receipt.itemId;
            const auto key=QString::number(events[2*n-1].sequence);
            auto text=timeline->toPlainText();
            check(command.startsWith(prefix) && text.count(prefix)==1 && !text.contains("peer-20-item-"),
                  "timeline lost, duplicated or mixed the last command");
            check(!text.contains(command) && !text.mid(text.indexOf(prefix)).contains(last->output.trimmed()),
                  "long command or output was not collapsed");
            toggleCard(timeline,prefix,"event:"+key);
            text=timeline->toPlainText();
            check(!text.contains(command) && text.mid(text.indexOf(prefix)).contains(last->output.trimmed()),
                  "expanding the output also changed the command");
            toggleCard(timeline,prefix,"command:"+key,QStringLiteral("展开命令"));
            text=timeline->toPlainText();
            check(text.count(command)==1 && text.mid(text.indexOf(command)).contains(last->output.trimmed()),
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
            window_->findChild<QTextBrowser*>("agentTimeline")->setMaximumWidth(440);
            phase_=FirstDelta;
            return;
        }
        auto* timeline=window_->findChild<QTextBrowser*>("agentTimeline");
        const auto text=timeline->toPlainText();
        const QString command="cmake --build", first="Compiling engine.cpp",
                      second="Linking sample.exe", final="Build complete.", silent="git diff --check";
        const auto original=row->command.join(' ');
        if (!text.contains(first)) return;
        check(original.startsWith(QStringLiteral(R"("C:\Program Files\PowerShell\7\pwsh.exe" -NoProfile -Command cmake --build build --config Release)")+'\n') &&
              original.size()>1000 && original.endsWith("end-of-script\"") && text.contains("PowerShell") &&
              !text.contains("pwsh.exe") && !text.contains("-NoProfile") && !text.contains("-Command") &&
              !text.contains("end-of-script"),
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
            if (initial) {
                const auto at=timeline->document()->find(command);
                check(!at.isNull() && timeline->viewport()->width()<=440 && at.block().layout()->lineCount()==1 &&
                      !timeline->horizontalScrollBar()->maximum(),"command wrapped or overflowed in a narrow timeline");
                capture("collapsed");
                const auto events=history_->Timeline({id_,row->threadId,turn,{}});
                check(events.size()==2 && events[1].itemId==row->callId,"missing live command start");
                const auto link="command:"+QString::number(events[1].sequence);
                toggleCard(timeline,command,link,QStringLiteral("展开命令"));
                const auto expanded=timeline->toPlainText();
                check(expanded.count(original)==1 && expanded.count(first)==1 && !expanded.contains(second),
                      "expanding live command changed the script or its output");
                timeline->verticalScrollBar()->setValue(0);
                capture("expanded");
                toggleCard(timeline,command,link,QStringLiteral("收起命令"));
                check(timeline->toPlainText()==text,"collapsing live command changed the first result");
            } else capture("running");
            acknowledge(initial ? "inline-delta-0" : "inline-delta-1");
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
        const auto link="command:"+QString::number(events[1].sequence);
        toggleCard(timeline,command,link,QStringLiteral("展开命令"));
        const auto expanded=timeline->toPlainText();
        check(expanded.count(original)==1 && expanded.contains(row->output),"expanded command lost its exact wrapper or output");
        toggleCard(timeline,command,link,QStringLiteral("收起命令"));
        check(timeline->toPlainText()==text,"collapsing the launcher changed the command timeline");
        capture("complete");
        auto* replay=window_->findChild<QSlider*>("traceReplay");
        check(replay && replay->maximum()==events.size()-1,"incorrect replay range");
        replay->setValue(1);
        const auto start=timeline->toPlainText();
        auto* running=window_->findChild<QWidget*>("traceRunningCommands");
        check(running && !running->isVisible() && start.contains(command) && !start.contains(first) && !start.contains(final) &&
              !start.contains(QStringLiteral("退出码")) && !start.contains(silent),"live ledger leaked past the replay cursor");
        replay->setValue(replay->maximum());
        check(timeline->toPlainText()==text,"command trace changed after replay");
        std::puts("UI_INLINE verified");
        timeline->setMaximumWidth(QWIDGETSIZE_MAX);
        inlineTurn_=turn;
        QString error;
        check(sessions_->Send(id_,"parallel",error),error);
        phase_=OpenPair;
        total_.restart();
    }
    void verifyPair(const QString& turn, bool busy) {
        check(total_.elapsed()<15000,"parallel command stalled at phase "+QString::number(phase_));
        const QString first="parallel-build", second="parallel-test";
        if (phase_==OpenPair) {
            const auto records=approvals_->Records(id_);
            if (std::none_of(records.cbegin(),records.cend(),[&](const auto& r){
                    return r.turnId==turn && r.callId==second && r.status=="running";
                })) return;
            openTrace();
            phase_=Pair;
            return;
        }
        auto* timeline=window_->findChild<QTextBrowser*>("agentTimeline");
        auto* bar=window_->findChild<QWidget*>("traceRunningCommands");
        auto* selector=window_->findChild<QComboBox*>("traceRunningSelector");
        auto* locate=window_->findChild<QPushButton*>("traceLocateCommand");
        auto* elapsed=window_->findChild<QLabel*>("traceRunningElapsed");
        auto* output=window_->findChild<QLabel*>("traceRunningOutput");
        auto* rounds=window_->findChild<QComboBox*>("workbenchTurn");
        auto* latest=window_->findChild<QPushButton*>("traceLatest");
        check(bar && selector && locate && elapsed && output && rounds && latest && !timeline->isAncestorOf(bar),
              "missing fixed running command controls");
        const auto activate=[](QComboBox* box,const QString& key) {
            const int index=box->findData(key);
            check(index>=0,"missing selection "+key);
            box->setCurrentIndex(index);
            check(QMetaObject::invokeMethod(box,"activated",Qt::DirectConnection,Q_ARG(int,index)),
                  "cannot activate "+key);
        };
        const QString a="cmake --build engine", b="ctest --test-dir core";
        const auto text=timeline->toPlainText();
        if (phase_==ClockTick) {
            if (elapsed->text()==firstElapsed_) return;
            check(busy && elapsed->isVisible() && !elapsed->text().isEmpty() && output->isVisible() &&
                  selector->currentData()==second && output->text().contains("80%") &&
                  !output->text().contains("5%") && !output->text().contains("40%"),
                  "running time or selected progress did not advance independently of new events");
            capture("pinned");
            activate(rounds,inlineTurn_);
            phase_=History;
        } else if (phase_==History) {
            if (!text.contains("verified inline")) return;
            check(!bar->isVisible() && !text.contains(b) && !text.contains(a),"active commands leaked into another turn");
            activate(rounds,turn);
            phase_=Locate;
        } else if (phase_==Pair || phase_==Locate) {
            if (!text.contains("Checking core 80%")) return;
            check(busy && bar->isVisible() && selector->isVisible() && locate->isVisible() &&
                  selector->count()==2 && selector->findData(first)>=0 && selector->findData(second)>=0 &&
                  selector->itemText(selector->findData(first)).contains("cmake") &&
                  selector->itemText(selector->findData(second)).contains("ctest") &&
                  text.contains(b) && !text.contains(a) && text.contains("Inspecting module 24 of 24"),
                  "parallel commands were lost or duplicated across pages");
            auto* scroll=timeline->verticalScrollBar();
            const auto fixed=bar->mapTo(window_,QPoint());
            scroll->setValue(0);
            check(scroll->maximum()>0 && fixed==bar->mapTo(window_,QPoint()),"running bar scrolled with timeline");
            scroll->setValue(scroll->maximum());
            check(bar->isVisible() && fixed==bar->mapTo(window_,QPoint()) &&
                  window_->rect().contains(QRect(fixed,bar->size())),"running bar outside visible workspace");
            if (phase_==Pair) {
                activate(selector,second);
                firstElapsed_=elapsed->text();
                check(elapsed->isVisible() && !firstElapsed_.isEmpty(),"missing running time");
                phase_=ClockTick;
                return;
            }
            activate(selector,first);
            check(selector->currentData()==first && output->isVisible() && output->text().contains("40%") &&
                  !output->text().contains("10%") && !output->text().contains("80%") &&
                  timeline->toPlainText().contains("Compiling engine") && !timeline->toPlainText().contains(b) &&
                  timeline->viewport()->rect().intersects(timeline->cursorRect(timeline->document()->find(a))),
                  "selecting the older running command did not reveal it");
            latest->click();
            check(timeline->toPlainText().contains(b) && !timeline->toPlainText().contains(a),
                  "could not return to latest while both commands were running");
            acknowledge("parallel-pair");
            phase_=Single;
        } else if (phase_==Single) {
            if (!text.contains("Core test failed")) return;
            check(busy && text.contains(QStringLiteral("退出码 17")) && bar->isVisible() &&
                  selector->count()==1 && selector->currentData()==first && locate->isVisible() && locate->isEnabled(),
                  "failed command stayed pinned or removed the still-running peer");
            locate->click();
            check(timeline->toPlainText().contains(a) && timeline->toPlainText().contains("Compiling engine") &&
                  !timeline->toPlainText().contains("Core test failed") && !timeline->toPlainText().contains("Engine built") &&
                  timeline->viewport()->rect().intersects(timeline->cursorRect(timeline->document()->find(a))),
                  "locate action lost the still-running command");
            acknowledge("parallel-single");
            phase_=Cleared;
        } else if (phase_==Cleared) {
            if (!text.contains("Engine built")) return;
            check(busy && !bar->isVisible() && text.count(a)==1 && text.count("Engine built")==1 &&
                  text.contains(QStringLiteral("退出码 0")) && !text.contains(QStringLiteral("退出码 17")),
                  "completed commands remained pinned or results crossed cards");
            latest->click();
            acknowledge("parallel-cleared");
            phase_=End;
        } else if (phase_==End && !busy && text.contains("verified parallel")) {
            check(!bar->isVisible() && text.count("Core test failed")==1 && !text.contains("Engine built"),
                  "terminal turn revived the running bar or mixed results");
            std::puts("UI_PINNED verified");
            auto* tree=window_->findChild<QTreeWidget*>("sessionTree");
            auto* row=SessionTreeDriver::row(tree,id_);
            tree->setCurrentItem(row);
            tree->itemClicked(row,0);
            phase_=Chat;
        } else if (phase_==Chat) {
            auto* messages=window_->findChild<QTextBrowser*>("messageHistory");
            if (!messages->isVisible() || !messages->toPlainText().contains("verified parallel")) return;
            const auto entry=[&](const QString& prompt, bool anchor=false) {
                auto at=messages->document()->find(prompt,0,QTextDocument::FindWholeWords);
                while (!at.isNull() && at.block().text().trimmed()!=prompt)
                    at=messages->document()->find(prompt,at,QTextDocument::FindWholeWords);
                auto* card=at.currentTable();
                check(card,"missing user card for "+prompt);
                QString href;
                for (auto b=card->firstCursorPosition().block(); b.isValid() && QTextCursor(b).currentTable()==card; b=b.next())
                    for (auto i=b.begin(); !i.atEnd(); ++i) {
                        const auto f=i.fragment();
                        if (!f.charFormat().anchorHref().startsWith("trace:")) continue;
                        check(href.isEmpty() && f.text().contains(QStringLiteral("查看执行过程")),"invalid trace link");
                        href=f.charFormat().anchorHref();
                    }
                check(!href.isEmpty(),"user request has no execution history: "+prompt);
                if (anchor) {
                    const auto top=messages->document()->documentLayout()->frameBoundingRect(card).top();
                    messages->verticalScrollBar()->setValue(int(top)-8);
                }
                return href;
            };
            const auto earlier=entry("inline",true);
            check(earlier!=entry("parallel"),"different requests share the same trace link");
            capture("history");
            messages->anchorClicked(QUrl(earlier));
            phase_=Prior;
        } else if (phase_==Prior) {
            if (!timeline->isVisible()) return;
            check(!busy && turn!=inlineTurn_ && rounds->currentData()==inlineTurn_ && !bar->isVisible() &&
                  text.contains("verified inline") && text.contains("Build complete.") &&
                  !text.contains("verified parallel") && !text.contains("Core test failed"),
                  "conversation link did not open the selected earlier Agent turn");
            std::puts("UI_HISTORY verified");
            previousTurn_=turn;
            auto* tree=window_->findChild<QTreeWidget*>("sessionTree");
            auto* row=SessionTreeDriver::row(tree,id_);
            tree->setCurrentItem(row);
            tree->itemClicked(row,0);
            phase_=NewMessage;
            total_.restart();
        }
    }
    void verifyPublication(const QString& turn, bool busy) {
        auto* tree=window_->findChild<QTreeWidget*>("sessionTree");
        auto* main=SessionTreeDriver::row(tree,id_)->child(0);
        auto* status=window_->findChild<QLabel*>("sessionStatus");
        auto* rounds=window_->findChild<QComboBox*>("workbenchTurn");
        check(main && status && rounds,"missing active turn controls");
        const auto state=main->text(1);
        const auto line=status->text();
        check(total_.elapsed()<15000,QStringLiteral("publication phase %1 stalled, tree=%2 status=%3")
              .arg(int(phase_)).arg(state,line));
        if (phase_==NewMessage) {
            auto* input=window_->findChild<QPlainTextEdit*>("messageInput");
            auto* send=window_->findChild<QPushButton*>("sendButton");
            check(input && send,"missing conversation composer");
            if (!input->isVisible()) return;
            input->setPlainText(QStringLiteral("请导出报告到 progress.md。"));
            check(send->isVisible() && send->isEnabled(),"cannot send after leaving history");
            send->click();
            phase_=Publishing;
            return;
        }
        if (phase_==Publishing) {
            if (!busy || turn.isEmpty() || turn==previousTurn_) return;
            check(turn!=inlineTurn_,"reused the pinned turn");
            publicationTurn_=turn;
            acknowledge("publication-start");
            phase_=Staged;
            return;
        }
        check(turn==publicationTurn_,"publication switched turns");
        const bool ended=state.contains(QStringLiteral("结束"));
        const bool staged=line.contains(QRegularExpression(QStringLiteral("第\\s*9\\s*段已暂存")));
        const auto elapsed=QRegularExpression(QStringLiteral("已用时 (\\d{2}:\\d{2})")).match(line).captured(1);
        if (phase_==Settled) {
            auto* messages=window_->findChild<QTextBrowser*>("messageHistory");
            if (!messages->isVisible() || !messages->toPlainText().contains("verified 请导出报告到 progress.md。")) return;
            check(!busy && ended && (!status->isVisible() || (!staged && elapsed.isEmpty())),
                  "stale staging receipt or clock after completion: "+line);
            std::puts("UI_PUBLICATION verified");
            qApp->quit();
            return;
        }
        if (phase_==Published) {
            if (busy || !ended) return;
            const auto text=window_->findChild<QTextBrowser*>("agentTimeline")->toPlainText();
            if (!text.contains("verified ")) return;
            check(rounds->currentData()==turn && text.contains(QStringLiteral("verified 请导出报告到 progress.md。"))
                  && !text.contains("verified inline") && !text.contains("verified parallel"),
                  "wrong publication completion");
            auto* row=SessionTreeDriver::row(tree,id_);
            tree->setCurrentItem(row);
            tree->itemClicked(row,0);
            phase_=Settled;
            return;
        }
        check(busy,"publication finished before final part");
        if (phase_==Staged) {
            if (!status->isVisible() || !staged) return;
            check(!state.isEmpty() && !ended && !elapsed.isEmpty() && line.contains(QStringLiteral("等待")),
                  "stale tree state or missing wait after rapid receipts: "+state+" / "+line);
            firstElapsed_=elapsed;
            phase_=Waiting;
            return;
        }
        check(status->isVisible() && staged && line.contains(QStringLiteral("等待")) && !ended,
              "staging progress disappeared during wait: "+line);
        if (elapsed==firstElapsed_) return;
        check(elapsed>firstElapsed_,"elapsed clock did not advance: "+line);
        capture("progress");
        openTrace();
        check(rounds->currentData()==turn,"active publication still pinned to history");
        acknowledge("publication-progress");
        phase_=Published;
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
        } else if (phase_>=NewMessage) {
            verifyPublication(chat.lastTurnId,chat.busy);
        } else if (phase_>=OpenPair) {
            verifyPair(chat.lastTurnId,chat.busy);
        } else if (phase_>=OpenTrace) {
            verifyInline(chat.lastTurnId,chat.busy);
        }
    }
    void Release(AgentApp::AgentViewApi*) override { heart_.stop(); }
};
}
AgentViewInstance(UiReplayView)
