#include "DispatchFixtureAdapter.h"
#include "IAgentHistory.h"
#include "ICollaborationModule.h"
#include "IProjectSetup.h"
#include "ISessionModule.h"

#include <QApplication>
#include <QAbstractTextDocumentLayout>
#include <QDockWidget>
#include <QDialog>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTabWidget>
#include <QTextBlock>
#include <QTextFrame>
#include <QTextTable>
#include <QScrollBar>
#include <QComboBox>
#include <QDeadlineTimer>
#include <QElapsedTimer>
#include <QThread>
#include <QMainWindow>
#include <QTextBrowser>
#include <QWheelEvent>
#include <algorithm>
#include <cstdio>
#include <stdexcept>

namespace {
void check(bool ok, const QString& error) {
    if (!ok) throw std::runtime_error(error.toStdString());
}

class DispatchTranscriptView final : public AgentApp::IAgentView {
    DispatchFixtureAdapter* adapter_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    IProjectModule* projects_ = nullptr;
    ISessionDispatchReceipts* receipts_ = nullptr;
    ICollaborationModule* collaboration_ = nullptr;
    IAgentTraceWriter* writer_ = nullptr;
    QMainWindow* window_ = nullptr;
    QTextBrowser* transcript_ = nullptr;
    QString main_, implementation_, tests_;
    const QString longRequest_ = QStringLiteral("对原单 #2 的交付补充审阅。")+QStringLiteral("请按审阅意见修改原工单。保留接口并检查所有交付证据。").repeated(16)+QStringLiteral("请求末尾标记");
    const QString pass_ = qEnvironmentVariable("AGENT_DISPATCH_PASS");
    const QString goal_ = "Share the Log API snapshot and independent results.";
    QElapsedTimer timer_;
    int step_ = 0;
    QString pendingText_, stream_, reading_;
    int readingY_=0, width_=0;
    int anchorDrift_=0;
    QElapsedTimer tick_;
    QList<qint64> heartbeats_;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        adapter_ = api->GetAgentModule<DispatchFixtureAdapter>("CodexAdapterModule");
        writer_=dynamic_cast<IAgentTraceWriter*>(api->GetAgentModule<IAgentHistory>("AgentRunModule"));
        receipts_ = api->GetAgentModule<ISessionDispatchReceipts>("SessionModule");
        return adapter_ && receipts_ && AgentGetModule(api,projects_,ProjectModule) && AgentGetModule(api,sessions_,SessionModule) &&
               AgentGetModule(api,collaboration_,CollaborationModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        for (auto* widget : QApplication::topLevelWidgets())
            if ((window_ = qobject_cast<QMainWindow*>(widget))) break;
        check(window_, "Missing application window");
        transcript_ = window_->findChild<QTextBrowser*>("messageHistory");
        check(transcript_, "Missing actual session transcript");
        QString error;
        if (pass_ == "archive") {
            main_=qEnvironmentVariable("ARCHIVE_SESSION");
            check(sessions_->SelectSession(qEnvironmentVariable("ARCHIVE_PROJECT"),main_,error),error);
            timer_.start();
            return;
        }
        if (pass_ == "receipts") {
            check(sessions_->CreateChildSession("p","Implementation","Implementation",".",error),error);
            // The fixture's original output directory is outside this worker's assignment.
            check(sessions_->CreateChildSession("p","Tests","Tests","GFoundation",error),error);
        }
        for (const auto& session : sessions_->Sessions("p")) {
            if (session.parentSessionId.isEmpty()) main_ = session.id;
            else if (session.name == "Implementation") implementation_ = session.id;
            else if (session.name == "Tests") tests_ = session.id;
        }
        check(!main_.isEmpty() && !implementation_.isEmpty() && !tests_.isEmpty(), "Missing configured work sessions");
        check(sessions_->SelectSession("p",main_,error),error);
        timer_.start();
    }
    void recordPartial() {
        QString error;
        const auto turn = sessions_->Conversation(main_).lastTurnId;
        const CollaborationOrigin origin{"thread-" + main_,turn,goal_};
        CollaborationRequest result;
        for (const QString operation : {"create-original","create-retry"}) {
            adapter_->RecordDispatchAttempt(main_,implementation_);
            check(collaboration_->Create("p",main_,implementation_,"Implement Log","Check implementation",{},operation,
                                         result,error,0,0,origin,0),error);
            check(result.number == 1,"Retry created another work order");
        }
        adapter_->RecordDispatchAttempt(main_,tests_);
        check(!collaboration_->Create("p",main_,tests_,"Test Log",{},{},"invalid",result,error,0,0,origin,0),
              "Invalid test work order was accepted");
        check(collaboration_->Apply("p",main_,1,result.revision,"withdraw","Cancel fixture job",{},"close",result,error),error);
        adapter_->AddAssistantReply(main_,"Looking up the receipt.");
        adapter_->AddAssistantReply(main_,"Checking the second assignment.");
        adapter_->Complete(main_,"Both sessions received their work.");
    }
    void repairOrder(bool reopen) {
        QString error;
        const auto turn=sessions_->Conversation(main_).lastTurnId;
        const CollaborationOrigin origin{"thread-"+main_,turn,reopen ? longRequest_ : goal_};
        CollaborationRequest result;
        if (!reopen) {
            check(collaboration_->Create("p",main_,implementation_,"提供日志编译记录","保留公开接口",{},"second",result,error,0,0,origin,0),error);
            for (const auto& action : {QString("accept"),QString("deliver"),QString("sign")}) {
                result=collaboration_->Requests("p",main_).last();
                if (action=="accept" && result.status=="accepted") continue;
                check(collaboration_->Apply("p",action=="sign" ? main_ : implementation_,2,result.revision,action,
                                            "fixture evidence",action=="deliver" ? QStringList{"GFoundation/log-result.txt"} : QStringList{},
                                            action+"-second",result,error),error);
            }
        } else {
            auto* repair=dynamic_cast<ICoordinatorDeliveryRepair*>(collaboration_);
            check(repair && repair->ReopenFromTurn("p",main_,2,4,1,"编译证据需要复核","repair",origin,result,error),error);
        }
        adapter_->Complete(main_,reopen ? QStringLiteral("- **#2 重开**。未知工单 #22。示例 `工单 #2`。\n\n")+QStringLiteral("将按本轮审阅意见复核交付文件与编译证据。").repeated(16)+QStringLiteral("答复末尾标记")
                                        : QStringLiteral("已派单给实现会话。"));
    }
    QString anchor(const QString& caption) const {
        for (auto b=transcript_->document()->begin(); b.isValid(); b=b.next())
            for (auto it=b.begin();!it.atEnd();++it) {
                const auto f=it.fragment();
                if (f.text()==caption && f.charFormat().isAnchor()) return f.charFormat().anchorHref();
            }
        return {};
    }
    void toggle(const QString& caption) const {
        const auto href=anchor(caption);
        check(!href.isEmpty(), "Missing transcript action "+caption);
        transcript_->anchorClicked(QUrl(href));
    }
    QTextCursor locate(const QString& phrase,const QString& target) const {
        auto cursor=transcript_->document()->find(phrase);
        check(!cursor.isNull() && phrase.contains(target),"Missing transcript text: "+phrase);
        cursor.setPosition(cursor.selectionStart()+phrase.indexOf(target)+1);
        return cursor;
    }
    void clickLink(QTextCursor cursor) const {
        transcript_->setTextCursor(cursor);
        transcript_->ensureCursorVisible();
        auto* surface=transcript_->viewport();
        const auto point=transcript_->cursorRect(cursor).center();
        const auto href=cursor.charFormat().anchorHref();
        check(!href.isEmpty() && transcript_->anchorAt(point)==href,"Ticket link cannot be hit: "+cursor.block().text());
        QMouseEvent down(QEvent::MouseButtonPress,QPointF(point),QPointF(surface->mapToGlobal(point)),Qt::LeftButton,Qt::LeftButton,Qt::NoModifier);
        QMouseEvent up(QEvent::MouseButtonRelease,QPointF(point),QPointF(surface->mapToGlobal(point)),Qt::LeftButton,Qt::NoButton,Qt::NoModifier);
        QCoreApplication::sendEvent(surface,&down);
        QCoreApplication::sendEvent(surface,&up);
    }
    void verifyRecordCard(bool archive) const {
        const auto viewport=transcript_->viewport()->geometry();
        auto* side=window_->findChild<QDockWidget*>("CollaborationUI");
        auto* bottom=window_->findChild<QDockWidget*>("CollaborationTimeline");
        check(side && !side->isVisible() && !bottom,"Unexpected dock before opening receipt");
        for (const auto& phrase : {QStringLiteral("原单 #2 的交付"),QStringLiteral("#2 重开")}) {
            clickLink(locate(phrase,"#2"));
            auto* opened=window_->findChild<QDialog*>("dispatchRecordCard");
            auto* id=opened ? opened->findChild<QLabel*>("recordNumber") : nullptr;
            check(opened && opened->isVisible() && id && id->text()==QStringLiteral("工单 #2"),"Wrong order for "+phrase);
            opened->reject();
        }
        if (!archive) {
            check(!locate(QStringLiteral("未知工单 #22"),"#22").charFormat().isAnchor(),"Unknown order became a link");
            check(!locate(QStringLiteral("示例 工单 #2"),"#2").charFormat().isAnchor(),"Code example became a link");
        }
        clickLink(locate(QStringLiteral("派单记录"),QStringLiteral("派单记录")));
        const auto scroll=transcript_->verticalScrollBar()->value();
        auto* card=window_->findChild<QDialog*>("dispatchRecordCard");
        check(card && card->isVisible() && card->isModal(),"Receipt link did not open a card");
        auto* tabs=card->findChild<QTabWidget*>("recordTabs");
        auto* overview=card->findChild<QTextBrowser*>("recordOverview");
        auto* number=card->findChild<QLabel*>("recordNumber");
        check(tabs && tabs->currentIndex()==0 && number && number->text()==QStringLiteral("工单 #2"),"Wrong dispatch record opened");
        check(overview && overview->toPlainText().contains(QStringLiteral("验收条件")),"Missing acceptance criteria");
        if (archive) {
            check(card->grab().save(qEnvironmentVariable("ARCHIVE_CAPTURE")+".record.png"),"Cannot capture record card");
            const auto before=overview->toPlainText();
            overview->anchorClicked(QUrl("note:repair"));
            check(overview->toPlainText().size()>before.size(),"Long repair note did not expand");
            overview->anchorClicked(QUrl("note:repair"));
            check(overview->toPlainText()==before,"Repair note did not collapse");
        }
        else check(overview->toPlainText().contains(QStringLiteral("编译证据需要复核")),"Wrong turn's repair note");
        tabs->setCurrentIndex(1);
        auto* history=card->findChild<QTextBrowser*>("recordHistory");
        check(history && history->toPlainText().contains(QStringLiteral("交付 R1")),"Missing ticket timeline");
        if (archive)
            check(card->grab().save(qEnvironmentVariable("ARCHIVE_CAPTURE")+".history.png"),"Cannot capture ticket history");
        tabs->setCurrentIndex(2);
        auto* note=card->findChild<QTextBrowser*>("recordDelivery");
        check(note && note->isVisible() && !note->toPlainText().isEmpty(),"Delivery unavailable");
        if (!archive) {
            auto* files=card->findChild<QComboBox*>("recordFiles");
            auto* preview=card->findChild<QPlainTextEdit*>("recordFilePreview");
            QDeadlineTimer deadline(5000);
            while (files && !files->count() && !deadline.hasExpired()) {
                QCoreApplication::sendPostedEvents(nullptr,QEvent::MetaCall);
                if (!files->count()) QThread::msleep(1);
            }
            check(files && files->count()==2 && preview && !preview->isVisible(),"File preview should start collapsed");
            files->setCurrentIndex(1);
            check(preview->isVisible() && preview->toPlainText().contains("Fixture artifact"),"Archived file preview unavailable");
        }
        QKeyEvent esc(QEvent::KeyPress,Qt::Key_Escape,Qt::NoModifier);
        QCoreApplication::sendEvent(card,&esc);
        check(!card->isVisible(),"Escape did not dismiss the card");
        toggle(QStringLiteral("工单 #1"));
        check(card->isVisible() && number->text()==QStringLiteral("工单 #1") && tabs->currentIndex()==0,
              "Opening a different receipt did not reset the card");
        auto* close=card->findChild<QPushButton*>("closeRecord");
        check(close,"Missing card close button");
        close->click();
        check(!card->isVisible() && !side->isVisible() &&
              transcript_->viewport()->geometry()==viewport && transcript_->verticalScrollBar()->value()==scroll,
              "Reading a receipt moved or resized the conversation");
    }
    void verifyLayout() const {
        const auto original=window_->size();
        auto* navigation=window_->findChild<QDockWidget*>("HierarchyUI");
        check(navigation,"Missing navigation dock");
        const bool navigationWasVisible=navigation->isVisible();
        int narrowBubble=0, dockedViewport=0;
        const QList<QPair<QSize,bool>> cases={{{1024,768},true},{{1536,864},true},{{1536,864},false},
                                              {{2560,1440},true},{{1024,768},true}};
        for (const auto& [size,showNavigation] : cases) {
            navigation->setVisible(showNavigation);
            window_->resize(size);
            QCoreApplication::sendPostedEvents(nullptr,QEvent::LayoutRequest);
            const int viewport=transcript_->viewport()->width();
            const bool wide=size.width()==2560;
            if (size.width()==1536 && showNavigation) dockedViewport=viewport;
            if (!showNavigation) check(viewport>dockedViewport,"Hiding the dock did not resize the central pane");
            check(!wide || viewport>1400,"Fixture did not reach a wide conversation pane");
            check(transcript_->horizontalScrollBar()->maximum()==0,"Transcript overflows horizontally");
            int users=0, assistants=0, laneWidth=0, maxUserWidth=0;
            QList<int> thinkingWidths;
            auto* layout=transcript_->document()->documentLayout();
            for (auto* frame : transcript_->document()->rootFrame()->childFrames()) {
                auto* table=qobject_cast<QTextTable*>(frame);
                if (!table) continue;
                const auto cell=table->cellAt(0,table->columns()-1);
                const auto cursor=cell.firstCursorPosition();
                const auto header=cursor.block();
                QString speaker,trace;
                bool thinking=false;
                for (auto it=header.begin();!it.atEnd();++it) {
                    const auto fragment=it.fragment();
                    const auto style=fragment.charFormat();
                    if (!style.isAnchor()) speaker+=fragment.text();
                    else if (style.anchorHref().startsWith("trace:")) {
                        check(trace.isEmpty() && fragment.text()==QStringLiteral("查看执行过程"),
                              "Invalid execution link on transcript card");
                        trace=style.anchorHref();
                    } else if (style.anchorHref().startsWith("thinking:") &&
                               fragment.text().trimmed()==QStringLiteral("Thinking · 思考摘要")) {
                        thinking=true;
                    }
                }
                speaker=speaker.trimmed();
                check(trace.isEmpty() || speaker==QStringLiteral("你"),"Execution link on a non-user card");
                const auto format=table->format();
                const int left=transcript_->cursorRect(cursor).left()-qRound(format.cellPadding());
                const int width=qRound(format.columnWidthConstraints().last().rawValue());
                const int rightGap=viewport-left-width;
                check(left>=0 && rightGap>=-1,"Card extends outside viewport");
                if (speaker==QStringLiteral("你")) {
                    bool valid=false;
                    const int row=trace.section('/',-1).toInt(&valid);
                    check(trace.indexOf('/')>QStringLiteral("trace:").size() && valid && row>=0,
                          "User card missing its execution link");
                    ++users;
                    // A right-aligned message has a spacer and a bubble spanning the full usable lane.
                    laneWidth=qRound(layout->frameBoundingRect(table).width());
                    maxUserWidth=qMax(maxUserWidth,width);
                    check(rightGap<16 && left>16,"User bubble lost its right edge");
                } else if (speaker==QStringLiteral("助手")) {
                    ++assistants;
                    check(left<12 && rightGap>16,"Assistant bubble lost its left edge");
                } else if (thinking) {
                    thinkingWidths.append(qRound(layout->frameBoundingRect(table).width()));
                    check(left<12,"Thinking card lost its left alignment");
                }
            }
            check(users && assistants && !thinkingWidths.isEmpty(),"Missing conversation cards in resize test");
            for (int width : thinkingWidths)
                check(qAbs(width-qRound(laneWidth*2.0/3.0))<=1,"Thinking card must use two thirds of the central lane");
            if (wide) check(maxUserWidth>820 && maxUserWidth>narrowBubble,
                            "Long message stayed fixed when the pane grew");
            if (size.width()==1024) {
                check(!narrowBubble || narrowBubble==maxUserWidth,"Bubble did not reflow when resized back");
                narrowBubble=maxUserWidth;
            }
            if (pass_=="archive" && (wide || size.width()==1024)) {
                const auto stem=qEnvironmentVariable("ARCHIVE_CAPTURE");
                transcript_->verticalScrollBar()->setValue(transcript_->verticalScrollBar()->maximum());
                check(window_->grab().save(stem+(wide?".wide.png":".narrow.png")),"Cannot capture resized window");
            }
            std::printf("Conversation %dx%d, viewport=%d, lane=%d, thinking=%d, DPR=%.2f\n",
                        size.width(),size.height(),viewport,laneWidth,thinkingWidths.first(),transcript_->devicePixelRatioF());
        }
        navigation->setVisible(navigationWasVisible);
        window_->resize(original);
        QCoreApplication::sendPostedEvents(nullptr,QEvent::LayoutRequest);
    }
    void verify() const {
        const qsizetype start=pass_=="restore-receipts" ? 10000 : 0;
        const auto rows=receipts_->DispatchReceipts(main_,start,start+10);
        check(rows.size()==4 && rows[0].afterMessage==start+1 && rows[1].afterMessage==start+5,"User turns were mixed");
        const auto exact=receipts_->DispatchReceipts(main_,start+5,start+6);
        check(exact.size()==1 && exact.first().afterMessage==start+5 &&
              receipts_->DispatchReceipts(main_,start+2,start+5).isEmpty(),"Receipt page edge leaked another turn");
        if (start) {
            const auto page=receipts_->DispatchReceipts(main_,start-20,start);
            check(page.size()==10 && page.first().afterMessage==start-19 && page.last().afterMessage==start-1,
                  "Wrong older dispatch page or relative indices");
        }
        check(rows[0].tickets.isEmpty() && rows[0].unconfirmedRecipients.isEmpty(),"Plain text created a receipt");
        check(rows[1].tickets.size()==1 && rows[1].unconfirmedRecipients==QStringList{"Tests"},"Partial dispatch lost");
        check(rows[1].tickets.first().number==1 && rows[1].tickets.first().status=="withdrawn","Lost durable ticket state");
        check(rows[2].tickets.size()==1 && rows[2].tickets.first().action=="create" &&
              rows[3].tickets.size()==1 && rows[3].tickets.first().action=="reopen" &&
              rows[3].tickets.first().number==2,"Repair was attributed to the wrong turn");
        check(sessions_->Conversation(main_).messages.size()==start+10,"Host receipt leaked into model messages");
        auto text=transcript_->toPlainText();
        check(text.contains("Both sessions received their work.") && text.contains("I assigned both jobs") &&
              !text.contains("Looking up the receipt.") && text.contains(QStringLiteral("未取得工单回执：Tests")) &&
              text.contains(QStringLiteral("已重开")) && !text.contains(QStringLiteral("派出 0 单")) &&
              text.contains(longRequest_) && text.contains(QStringLiteral("答复末尾标记")),
              "Transcript should show the full request and final reply by default");
        toggle(QStringLiteral("查看本轮过程回复"));
        check(transcript_->toPlainText().contains("Looking up the receipt."),"Lost earlier reply");
        toggle(QStringLiteral("收起过程回复"));
        toggle(QStringLiteral("收起原文"));
        check(!transcript_->toPlainText().contains(QStringLiteral("请求末尾标记")) &&
               transcript_->toPlainText().contains(QStringLiteral("答复末尾标记")),"Collapsing the request affected the reply");
        toggle(QStringLiteral("收起原文"));
        check(!transcript_->toPlainText().contains(QStringLiteral("答复末尾标记")),"Reply did not collapse");
        toggle(QStringLiteral("展开完整请求"));
        check(transcript_->toPlainText().contains(longRequest_) &&
              !transcript_->toPlainText().contains(QStringLiteral("答复末尾标记")),"Request did not expand independently");
        toggle(QStringLiteral("展开完整答复"));
        check(transcript_->toPlainText().contains(QStringLiteral("答复末尾标记")),"Lost original final reply");
        verifyRecordCard(false);
    }
    void sendFromHistory() {
        window_->resize(1024,768);
        QCoreApplication::sendPostedEvents(nullptr,QEvent::LayoutRequest);
        auto* input=window_->findChild<QPlainTextEdit*>("messageInput");
        auto* send=window_->findChild<QPushButton*>("sendButton");
        check(input && send && input->isVisible() && send->isVisible(),"Missing conversation composer");
        input->setPlainText(longRequest_.repeated(3)+QStringLiteral("新请求尾部"));
        auto* bar=transcript_->verticalScrollBar();
        bar->setSliderDown(true);
        bar->setSliderPosition(bar->maximum()/2);
        bar->setSliderDown(false);
        check(bar->value()>0 && bar->value()<bar->maximum() && send->isEnabled(),
              "Expected a scrollable dispatch conversation before sending");
        send->click();
        check(input->toPlainText().isEmpty(),"Composer did not submit the new message");
        pendingText_=QStringLiteral("新请求尾部");
    }
    void checkTail(const QString& marker) const {
        auto* layout=transcript_->document()->documentLayout();
        layout->documentSize();
        const auto cursor=transcript_->document()->find(marker);
        auto* bar=transcript_->verticalScrollBar();
        check(!cursor.isNull() && bar->maximum()>0 && bar->value()==bar->maximum() &&
              transcript_->viewport()->rect().contains(transcript_->cursorRect(cursor).center()),
              QStringLiteral("Conversation missed %1 after layout (scroll %2/%3)")
                  .arg(marker).arg(bar->value()).arg(bar->maximum()));
    }
    void captureScroll(const QString& suffix) const {
        const auto stem=qEnvironmentVariable("ARCHIVE_CAPTURE");
        if (!stem.isEmpty()) check(window_->grab().save(stem+suffix),"Cannot capture conversation scroll");
    }
    void checkReading() const {
        auto* bar=transcript_->verticalScrollBar();
        const auto cursor=transcript_->document()->find(reading_);
        const auto rect=transcript_->cursorRect(cursor);
        check(!cursor.isNull() && bar->value()<bar->maximum() &&
              transcript_->viewport()->rect().contains(rect.center()) && qAbs(rect.top()-readingY_)<=rect.height(),
              QStringLiteral("Reading anchor moved from y=%1 to %2 (scroll %3/%4)")
                  .arg(readingY_).arg(rect.top()).arg(bar->value()).arg(bar->maximum()));
    }
    void checkBoardScroll() const {
        auto* board=window_->findChild<QPushButton*>("workbenchBoard");
        auto* tickets=window_->findChild<QPushButton*>("ticketsTab");
        auto* lanes=window_->findChild<QTextBrowser*>("ticketLanes");
        check(board && tickets && lanes,"Missing ticket board controls");
        board->click();
        tickets->click();
        // Keep the two real receipts and make the lanes scrollable on any screen.
        lanes->setFixedHeight(90);
        QCoreApplication::sendPostedEvents(nullptr,QEvent::LayoutRequest);
        const auto text=lanes->toPlainText();
        check(lanes->isVisible() && text.contains("#1") && text.contains("#2"),"Missing dispatch lanes");
        auto* bar=lanes->verticalScrollBar();
        bar->setValue(bar->maximum()/2);
        const int previous=bar->value();
        check(previous>0,"Ticket lanes did not overflow");
        tickets->click();
        check(lanes->toPlainText()==text && bar->value()==previous,"Board refresh lost the ticket reading position");
    }
    void verifyBlockers() {
        const auto goal=QStringLiteral("请在默认输出目录生成一份校对清单。");
        auto* home=window_->findChild<QPushButton*>("workbenchHome");
        auto* board=window_->findChild<QPushButton*>("workbenchBoard");
        auto* lanes=window_->findChild<QTextBrowser*>("ticketLanes");
        check(home && board && lanes,"Missing workbench navigation");
        QString error;
        if (step_==13) {
            home->click();
            check(sessions_->Send(main_,goal,error),error);
            ++step_;
            return;
        }
        if (step_==14) {
            const auto chat=sessions_->Conversation(main_);
            if (!chat.canInterrupt) return;
            CollaborationRequest ticket;
            check(collaboration_->Create("p",main_,tests_,QStringLiteral("整理清单"),goal,{},"check-list",ticket,error,
                                         0,0,{"thread-"+main_,chat.lastTurnId,goal},0),error);
            adapter_->Complete(main_,QStringLiteral("已派出校对任务。"));
            ++step_;
            return;
        }
        const auto work=sessions_->CollaborationWork(tests_);
        if (work.isEmpty()) return;
        check(work.size()==1,"More than one assignment for the same request");
        const auto& job=work.first();
        const auto turns=adapter_->Turns(tests_).size();
        if (job.phase=="running" && sessions_->Conversation(tests_).canInterrupt) {
            if (step_==16) {
                check(turns<=2,"A missing receipt triggered repeated execution");
                adapter_->Complete(tests_,QStringLiteral("正在整理清单。"));
            } else if (step_==17) {
                board->click();
                check(lanes->isVisible() && !lanes->toPlainText().contains(QStringLiteral("缺少交付回执")),
                      "Resumed work retained its stale blocker");
                adapter_->FailTurn(tests_,QStringLiteral("模拟中断, url: https://example.invalid/?token=hidden-fixture"));
                ++step_;
            } else check(false,"Unexpected worker execution");
            return;
        }
        if (job.phase!="blocked") return;
        const auto cause=step_==15 ? QStringLiteral("交付范围未授权") :
                         step_==16 ? QStringLiteral("缺少交付回执") : QStringLiteral("执行失败");
        // On failure the board was already open. The ticket revision did not change.
        if (step_!=18) board->click();
        check(lanes->isVisible() && lanes->toPlainText().count(cause)==1,"Missing or duplicated blocker in ticket lanes");
        home->click();
        check(adapter_->Turns(tests_).size()==turns,"Viewing a blocker started another turn");
        auto* title=window_->findChild<QLabel*>("dispatchTitle");
        auto* reason=window_->findChild<QLabel*>("dispatchReason");
        auto* resume=window_->findChild<QPushButton*>("resumePeerButton");
        auto* notice=window_->findChild<QWidget*>("dispatchNotice");
        check(notice && notice->isVisible() && title && reason && resume && title->text().contains(cause) &&
              title->text().contains("Tests") && title->text().contains("#"+QString::number(job.number)) &&
              !reason->text().isEmpty() && !reason->text().contains("hidden-fixture") &&
              !notice->toolTip().contains("hidden-fixture"),"Incorrect coordinator notice for "+job.blockerCode);
        if (step_==15) {
            check(job.blockerCode=="delivery_scope_unavailable" && !turns && !resume->isVisible() &&
                  !job.continueBlockReason.isEmpty() &&
                  reason->text().contains(QStringLiteral("输出目录")),"Unavailable destination offered retry");
            auto* setup=dynamic_cast<IProjectSetup*>(projects_);
            check(setup && setup->SetOutputDirectory("p","GFoundation",error),error);
        } else if (step_==16) {
            check(job.blockerCode=="missing_receipt" && reason->text().contains(QStringLiteral("核对")),
                  "A text-only reply looked delivered");
            // The same completed turn is still missing its receipt, but the
            // current output grant can change while the requester reads it.
            auto* setup=dynamic_cast<IProjectSetup*>(projects_);
            auto* recovery=dynamic_cast<ISessionDispatchRecovery*>(sessions_);
            check(setup && recovery && job.continueBlockReason.isEmpty() && resume->isVisible(),
                  "A missing receipt with a valid output grant was not recoverable");
            board->click();
            check(lanes->isVisible() && setup->SetOutputDirectory("p",{},error),
                  "Cannot restore the original out-of-scope output");
            const auto owner=sessions_->CollaborationWork(tests_);
            const auto outgoing=recovery->OutgoingDispatches(main_);
            const auto match=std::find_if(outgoing.cbegin(),outgoing.cend(),[&](const auto& row) {
                return row.owner==tests_ && row.work.number==job.number;
            });
            check(owner.size()==1 && match!=outgoing.cend() && !match->canContinue &&
                  owner.first()==job && match->work==job && owner.first().detail==job.detail &&
                  owner.first().blockerCode==job.blockerCode,"A live refusal replaced the historical failure");
            const auto current=owner.first().continueBlockReason;
            check(!current.isEmpty() && current!=job.detail && match->work.continueBlockReason==current,
                  "Requester and worker disagree about the current admission reason");
            check(lanes->isVisible() && lanes->toPlainText().count(current)==1,
                  "Open board missed the new output restriction");
            home->click();
            check(!resume->isVisible() && reason->text()==current,"Missing current admission reason");
            check(!recovery->ContinueDispatch(main_,job,error) && error==current,
                  "An exact request lost its current scope denial");
            auto stale=job;
            ++stale.revision;
            check(!recovery->ContinueDispatch(main_,stale,error) && !error.isEmpty() && !error.contains(current) &&
                  !recovery->ContinueDispatch(implementation_,job,error) && !error.isEmpty() && !error.contains(current),
                  "Stale or unrelated requester learned the current refusal");
            board->click();
            check(setup->SetOutputDirectory("p","GFoundation",error),error);
            check(lanes->isVisible() && !lanes->toPlainText().contains(current) && lanes->toPlainText().count(cause)==1,
                  "Open board did not restore the original blocker after the grant changed");
            home->click();
            const auto restored=sessions_->CollaborationWork(tests_);
            check(restored.size()==1 && restored.first()==job && restored.first().continueBlockReason.isEmpty() &&
                  !reason->text().contains(current) && adapter_->Turns(tests_).size()==turns,
                  "Changing the output grant resumed work or retained the obsolete refusal");
        } else {
            check(step_==18 && job.blockerCode=="execution_failed" && reason->text().contains(QStringLiteral("模拟中断")),
                  "Execution failure lost its safe explanation");
            std::puts("Verified automatic collaboration restore-receipts");
            step_=-1;
            window_->close();
            return;
        }
        check(resume->isVisible() && resume->isEnabled(),"Host-authorized recovery unavailable");
        resume->click();
        ++step_;
    }
    void verifyScroll() {
        // Wait for the named content, then cross the queued layout boundary once.
        // Never wait for or repair the scroll position under test.
        if (!pendingText_.isEmpty()) {
            if (transcript_->document()->find(pendingText_).isNull()) return;
            pendingText_.clear();
            QCoreApplication::sendPostedEvents(nullptr,QEvent::LayoutRequest);
            return;
        }
        auto* latest=window_->findChild<QPushButton*>("conversationLatest");
        auto* bar=transcript_->verticalScrollBar();
        auto* view=transcript_->viewport();
        check(latest,"Missing latest conversation button");
        switch (step_) {
        case 1: {
            const auto chat=sessions_->Conversation(main_);
            check(writer_ && chat.canInterrupt,"No live conversation for progress");
            checkTail(QStringLiteral("新请求尾部"));
            pendingText_=QStringLiteral("取证进展尾部");
            writer_->Observe({main_,"thread-"+main_,chat.lastTurnId,{}},"progress","collect",pendingText_);
            break;
        }
        case 2:
            checkTail(QStringLiteral("取证进展尾部"));
            for (int n=1; n<=48; ++n)
                stream_+=QStringLiteral("核对记录 %1 · 已检查本项交付证据。\n").arg(n);
            pendingText_=QStringLiteral("首段回复尾部");
            stream_+=pendingText_;
            adapter_->StreamAssistant(main_,stream_);
            break;
        case 3:
            checkTail(QStringLiteral("首段回复尾部"));
            width_=view->width();
            window_->resize(1420,720);
            break;
        case 4: {
            check(view->width()!=width_,"Following did not exercise viewport reflow");
            checkTail(QStringLiteral("首段回复尾部"));
            pendingText_=QStringLiteral("排队增量尾部");
            stream_+="\n"+QStringLiteral("正在补充交付说明。\n").repeated(12)+pendingText_;
            adapter_->StreamAssistant(main_,stream_);
            // Leave the tail before the queued conversation refresh is delivered.
            const auto p=view->rect().center();
            const int before=bar->value(), maximum=bar->maximum();
            QWheelEvent up(QPointF(p),QPointF(view->mapToGlobal(p)),{},QPoint(0,360),
                           Qt::NoButton,Qt::NoModifier,Qt::NoScrollPhase,false);
            QCoreApplication::sendEvent(view,&up);
            // A cursor hit on the card margin or a wrapped block need not identify
            // a visible line. Track the unique marker nearest the viewport centre.
            int distance=view->height();
            for (int n=1; n<=48; ++n) {
                const auto marker=QStringLiteral("核对记录 %1 ·").arg(n);
                const auto cursor=transcript_->document()->find(marker);
                if (cursor.isNull()) continue;
                const auto rect=transcript_->cursorRect(cursor);
                const int offset=qAbs(rect.center().y()-p.y());
                if (!view->rect().contains(rect.center()) || offset>=distance) continue;
                distance=offset;
                reading_=marker;
                readingY_=rect.top();
            }
            auto hit=transcript_->cursorForPosition(p);
            hit.select(QTextCursor::LineUnderCursor);
            check(bar->value()<before && bar->value()<bar->maximum() && !reading_.isEmpty(),
                  QStringLiteral("Wheel did not move into earlier response lines (scroll %1/%2 -> %3/%4, "
                                 "viewport %5x%6, accepted %7, anchor '%8' y=%9, centre '%10')")
                      .arg(before).arg(maximum).arg(bar->value()).arg(bar->maximum())
                      .arg(view->width()).arg(view->height()).arg(up.isAccepted())
                      .arg(reading_).arg(readingY_).arg(hit.selectedText().left(60)));
            break;
        }
        case 5:
            checkReading();
            anchorDrift_=qMax(anchorDrift_,qAbs(transcript_->cursorRect(transcript_->document()->find(reading_)).top()-readingY_));
            if (tick_.isValid()) heartbeats_.append(tick_.restart());
            else tick_.start();
            if (heartbeats_.size()<30) {
                pendingText_=QStringLiteral("并发入流记录 %1 结束").arg(heartbeats_.size());
                stream_+="\n"+pendingText_;
                adapter_->StreamAssistant(main_,stream_);
                return;
            }
            std::sort(heartbeats_.begin(),heartbeats_.end());
            std::printf("DISPATCH_STREAM history=10000 ticks=30 p95_ms=%lld max_ms=%lld max_drift_px=%d\n",
                        heartbeats_[28],heartbeats_.last(),anchorDrift_);
            std::fflush(stdout);
            check(heartbeats_.last()<500,"Long dispatch conversation stalled during live updates");
            check(latest->isVisible() && latest->isEnabled(),"Latest-page reader cannot resume following");
            captureScroll(".reading.png");
            window_->resize(1024,768);
            pendingText_=QStringLiteral("重排后增量尾部");
            stream_+="\n"+pendingText_;
            adapter_->StreamAssistant(main_,stream_);
            break;
        case 6:
            checkReading();
            check(view->width()==width_,"Reading did not exercise viewport reflow");
            latest->click();
            break;
        case 7: {
            checkTail(QStringLiteral("重排后增量尾部"));
            check(!latest->isVisible(),"Latest action stayed visible at the tail");
            QKeyEvent up(QEvent::KeyPress,Qt::Key_PageUp,Qt::NoModifier);
            QCoreApplication::sendEvent(transcript_,&up);
            check(bar->value()<bar->maximum(),"Page Up failed to leave the conversation tail");
            bar->setSliderDown(true);
            bar->setSliderPosition(bar->maximum());
            bar->setSliderDown(false);
            pendingText_=QStringLiteral("手动回底后增量尾部");
            stream_+="\n"+QStringLiteral("复核已完成。\n").repeated(8)+pendingText_;
            adapter_->StreamAssistant(main_,stream_);
            break;
        }
        case 8:
            checkTail(QStringLiteral("手动回底后增量尾部"));
            pendingText_=QStringLiteral("最终回复尾部");
            adapter_->Complete(main_,stream_+"\n\n"+pendingText_);
            break;
        case 9: {
            checkTail(QStringLiteral("最终回复尾部"));
            check(!sessions_->Conversation(main_).busy && transcript_->toPlainText().count("首段回复尾部")==1,
                  "Streamed reply was duplicated or failed to settle");
            captureScroll(".tail.png");
            window_->resize(1420,720);
            QString error;
            check(sessions_->Send(main_,QStringLiteral("请逐项说明校对结果。"),error),error);
            break;
        }
        case 10:
            if (!sessions_->Conversation(main_).canInterrupt) return;
            stream_.clear();
            for (int n=1; n<=151; ++n)
                stream_+=QStringLiteral("校对条目 %1 · 结论符合预期。\n").arg(n);
            pendingText_=QStringLiteral("逐项校对尾部");
            stream_+=pendingText_;
            adapter_->StreamAssistant(main_,stream_);
            break;
        case 11: {
            checkTail(QStringLiteral("逐项校对尾部"));
            reading_=QStringLiteral("校对条目 76 ·");
            const auto cursor=transcript_->document()->find(reading_);
            check(!cursor.isNull() && cursor.currentTable(),"Missing streamed review card");
            width_=qRound(transcript_->document()->documentLayout()->frameBoundingRect(cursor.currentTable()).width());
            bar->setSliderDown(true);
            bar->setSliderPosition(bar->value()+transcript_->cursorRect(cursor).center().y()-view->height()/2);
            bar->setSliderDown(false);
            check(bar->value()>0 && bar->value()<bar->maximum() && view->rect().contains(transcript_->cursorRect(cursor).center()),
                  "Did not reach the middle of the streaming review");
            // Markdown joins the short lines into a single long paragraph on completion.
            pendingText_=QStringLiteral("全部校对完成");
            adapter_->Complete(main_,stream_+"\n\n**"+pendingText_+"**");
            break;
        }
        case 12: {
            const auto cursor=transcript_->document()->find(reading_);
            check(!sessions_->Conversation(main_).busy && !cursor.isNull() && cursor.currentTable() &&
                  !transcript_->toPlainText().contains("**全部校对完成**"),"Review did not finish rendering as Markdown");
            const auto width=transcript_->document()->documentLayout()->frameBoundingRect(cursor.currentTable()).width();
            const auto point=transcript_->cursorRect(cursor).center();
            check(view->rect().contains(point) && bar->value()<bar->maximum() && width*3>=width_*2,
                  QStringLiteral("Markdown displaced the middle review line or narrowed the card (y=%1/%2, width %3 -> %4)")
                      .arg(point.y()).arg(view->height()).arg(width_).arg(width));
            checkBoardScroll();
            ++step_;
            return;
        }
        }
        ++step_;
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (step_ < 0) return;
        check(timer_.elapsed() < 15000,QStringLiteral("Dispatch transcript timed out at step %1").arg(step_));
        QString error;
        if (pass_ == "archive") {
            if (sessions_->Conversation(main_).messages.isEmpty()) return;
            const auto projected=receipts_->DispatchReceipts(main_,0,sessions_->Conversation(main_).messages.size());
            bool original=false, reopened=false;
            for (const auto& turn : projected) for (const auto& t : turn.tickets) {
                original |= t.number==2 && t.action=="create";
                reopened |= t.number==2 && t.action=="reopen";
            }
            check(original && reopened && transcript_->toPlainText().contains(QStringLiteral("已重开")),"Missing archived order or repair");
            check(anchor(QStringLiteral("展开完整答复")).isEmpty() && anchor(QStringLiteral("展开完整请求")).isEmpty() &&
                  !anchor(QStringLiteral("收起原文")).isEmpty(),"Archived long messages should start expanded");
            verifyLayout();
            transcript_->verticalScrollBar()->setValue(transcript_->verticalScrollBar()->maximum());
            check(window_->grab().save(qEnvironmentVariable("ARCHIVE_CAPTURE")),"Cannot save transcript");
            verifyRecordCard(true);
            std::puts("Verified archived transcript");
            step_=-1;
            window_->close();
            return;
        }
        if (pass_ == "receipts" && step_ < 8) {
            if (step_ % 2 == 0) {
                check(sessions_->Send(main_,step_==6 ? longRequest_ : goal_,error),error);
            } else {
                if (!sessions_->Conversation(main_).canInterrupt) return;
                if (step_ == 1) adapter_->Complete(main_,"I assigned both jobs after reading the inbox.");
                else if (step_==3) recordPartial();
                else repairOrder(step_==7);
            }
            ++step_;
            return;
        }
        if (pass_ == "restore-receipts" && receipts_->DispatchReceipts(main_,0,sessions_->Conversation(main_).messages.size()).isEmpty()) return;
        if (pass_ == "restore-receipts" && step_>=13) return verifyBlockers();
        if (pass_ == "restore-receipts" && step_>0) return verifyScroll();
        verifyLayout();
        verify();
        check(sessions_->SelectSession("p",tests_,error),error);
        check(receipts_->DispatchReceipts(tests_,0,sessions_->Conversation(tests_).messages.size()).isEmpty() && !transcript_->toPlainText().contains(QStringLiteral("工单 #2")),
              "Another session inherited the project's receipts");
        check(sessions_->SelectSession("p",main_,error),error);
        verify();
        if (pass_=="restore-receipts") {
            step_=1;
            sendFromHistory();
            return;
        }
        std::printf("Verified automatic collaboration %s\n",pass_.toUtf8().constData());
        step_ = -1;
        window_->close();
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(DispatchTranscriptView)
