#include "AgentLauncherApi.h"
#include "IAgentHistory.h"
#include "IWorkbenchNavigation.h"
#include "SessionTreeDriver.h"
#include <QApplication>
#include <QComboBox>
#include <QDateTime>
#include <QDockWidget>
#include <QMainWindow>
#include <QScrollBar>
#include <QSlider>
#include <QTextBrowser>
#include <QTextBlock>
#include <QTextDocumentFragment>
#include <QTextLayout>
#include <QTextTable>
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
        const bool payment=qEnvironmentVariableIntValue("REPLAY_PAYMENT");
        check(!events.isEmpty() && events.first().itemId=="running" && events.last().itemId==(payment ? "failed" : "completed"),"missing native boundaries");
        int calls=0, outputs=0, failed=-1, delivered=-1;
        for(int i=0;i<events.size();++i) {
            const auto& e=events[i];
            if (e.kind=="tool-start") ++calls;
            if (e.kind=="tool-result") ++outputs;
            if (e.ticket!=number) continue;
            if(e.outcome=="error") failed=i;
            if(e.outcome=="delivered") delivered=i;
        }
        const int reference = qEnvironmentVariableIntValue("REPLAY_REFERENCE");
        if (!payment)
            check(calls==(reference ? 8 : 3) && outputs==calls && failed>=0 && delivered>failed,"wrong number or order of calls and receipts");
        check(nav_->OpenSession(pid,ref.sessionId),"cannot select session");
        nav_->SelectRound(ref);
        auto* browser=widget<QTextBrowser>("agentTimeline");
        auto* details=widget<QTextBrowser>("agentDetails");
        auto* picker=widget<QComboBox>("workbenchTurn");
        auto* slider=widget<QSlider>("traceReplay");
        auto* orders=widget<QDockWidget>("CollaborationUI");
        check(picker->currentData()==ref.parentTurnId && !orders->isVisible(),"initial selection mixed");
        auto end=browser->toPlainText();
        if (payment) {
            const auto cause=QStringLiteral("余额不足（HTTP 402）");
            const auto detail=details->toPlainText();
            check(end.contains(cause) && detail.contains(cause) && !end.contains("private-route") && !detail.contains("private-route"),
                  "Payment failure missing from terminal event or inspector, or internal route visible");
            slider->setValue(slider->maximum()-1);
            check(!browser->toPlainText().contains(cause) && !details->toPlainText().contains(cause),
                  "Replay exposed the payment failure before it happened");
            std::puts("Verified native replay of payment failure");
            window_->close();
            return;
        }
        if (reference) {
            check(end.contains(QStringLiteral("读取文件 · src/one.go · 已完成")) &&
                  end.contains(QStringLiteral("扫描目录 · tests/Bin · 已完成")) && !end.contains("ticket_read_file"),
                  "Collapsed trace must show target and outcome without protocol names");
            auto resultIndex=[&](const QString& id) {
                int i=0;
                while (i<events.size() && !(events[i].kind=="tool-result" && events[i].itemId==id)) ++i;
                check(i<events.size(),"missing receipt");
                return i;
            };
            auto expand=[&](int i) {
                browser->anchorClicked(QUrl("event:"+QString::number(events[i].sequence)));
                return browser->toPlainText();
            };
            const int index=resultIndex("read");
            slider->setValue(index);
            check(details->toPlainText().contains(QStringLiteral("当前工具调用")) &&
                  details->toPlainText().contains(QStringLiteral("扫描目录 · tests/Bin")) &&
                  !details->toPlainText().contains("ticket:98765"),"Inspector paired the pending scan with a different receipt");
            const auto readText=expand(index);
            const QString markup="    const markup = `<a href=\"ticket:98765\">fixture</a> & value`";
            const auto selected=browser->document()->find(markup);
            check(!selected.isNull() && QTextDocumentFragment(selected).toPlainText()==markup &&
                  readText.contains("    // line 139") && readText.contains(QStringLiteral("下一页从第 140 行开始")) &&
                  readText.contains(QStringLiteral("本行已截断")) && !readText.contains("\"truncated\"") &&
                  !browser->toHtml().contains("<a href=\"ticket:98765\""),"File evidence lost lines, indentation, or escaped markup");
            const auto* table=selected.currentTable();
            check(table && table->columns()==2 && table->rows()==122 && table->cellAt(selected).column()==1,
                  "File lines are not separated from their number gutter");
            const auto gutter=table->cellAt(table->cellAt(selected).row(),0).firstCursorPosition();
            check(gutter.block().text()=="19" && gutter.blockFormat().alignment().testFlag(Qt::AlignRight),
                  "Incorrect or unaligned line number");
            const auto firstLine=browser->document()->find("func renderNotice");
            check(!firstLine.isNull(),"read preview unavailable");
            QCoreApplication::sendPostedEvents(nullptr,QEvent::LayoutRequest);
            auto wrapped=browser->document()->find("// line 27");
            const auto block=wrapped.block();
            check(!wrapped.isNull() && block.layout()->lineCount()>1,"Fixture lacks a wrapped code line");
            wrapped.setPosition(block.position());
            const auto sourceLeft=browser->cursorRect(wrapped).left();
            wrapped.setPosition(block.position()+block.layout()->lineAt(1).textStart());
            check(qAbs(browser->cursorRect(wrapped).left()-sourceLeft)<=1,"Continuation line entered the number gutter");
            auto* scroll=browser->verticalScrollBar();
            scroll->setValue(scroll->value()+browser->cursorRect(firstLine).top()-80);
            check(window_->grab().save(home+"/read-receipt.png"),"read receipt capture failed");
            const int list=resultIndex("list");
            slider->setValue(list);
            check(expand(list).contains(QStringLiteral("目录  tests/Bin/lib")) &&
                  details->toPlainText().contains(QStringLiteral("文件  tests/Bin/main.go")) &&
                  !details->toPlainText().contains("\"entries\""),"Directory receipt missing or unformatted in inspector");
            slider->setValue(resultIndex("find"));
            check(expand(resultIndex("find")).contains("tests/a.go") && details->toPlainText().contains(QStringLiteral("达到搜索上限")),
                  "File search omitted matches or truncation");
            slider->setValue(resultIndex("search"));
            check(expand(resultIndex("search")).contains("src/a.go:37") && details->toPlainText().contains("    set(value)"),
                  "Text search lost the matching location or indentation");
            slider->setValue(resultIndex("partial"));
            const auto partial=expand(resultIndex("partial"));
            check(details->toPlainText().contains(markup) && partial.contains(QStringLiteral("回执不完整")) &&
                  !partial.contains("\"truncated\""),"Partial file receipt displayed as broken JSON");
            check(events.first().ticket == number && events.at(1).ticket == reference, "Missing assignment or inbox reference");
            slider->setValue(2);
            const auto assignment=details->toPlainText().section(QStringLiteral("任务归属"),1).section(QStringLiteral("Agent 上下文"),0,0);
            check(assignment.contains("#"+QString::number(number)) &&
                  !assignment.contains("#"+QString::number(reference)),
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
