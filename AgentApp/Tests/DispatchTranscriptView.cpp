#include "DispatchFixtureAdapter.h"
#include "ICollaborationModule.h"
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
#include <cstdio>
#include <stdexcept>

namespace {
void check(bool ok, const QString& error) {
    if (!ok) throw std::runtime_error(error.toStdString());
}

class DispatchTranscriptView final : public AgentApp::IAgentView {
    DispatchFixtureAdapter* adapter_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    ISessionDispatchReceipts* receipts_ = nullptr;
    ICollaborationModule* collaboration_ = nullptr;
    QMainWindow* window_ = nullptr;
    QTextBrowser* transcript_ = nullptr;
    QString main_, implementation_, tests_;
    const QString longRequest_ = QStringLiteral("对原单 #2 的交付补充审阅。")+QStringLiteral("请按审阅意见修改原工单。保留接口并检查所有交付证据。").repeated(16)+QStringLiteral("请求末尾标记");
    const QString pass_ = qEnvironmentVariable("AGENT_DISPATCH_PASS");
    const QString goal_ = "Share the Log API snapshot and independent results.";
    QElapsedTimer timer_;
    int step_ = 0;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        adapter_ = api->GetAgentModule<DispatchFixtureAdapter>("CodexAdapterModule");
        receipts_ = api->GetAgentModule<ISessionDispatchReceipts>("SessionModule");
        return adapter_ && receipts_ && AgentGetModule(api,sessions_,SessionModule) &&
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
            for (const QString name : {"Implementation","Tests"})
                check(sessions_->CreateChildSession("p",name,name,".",error),error);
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
        const auto rows=receipts_->DispatchReceipts(main_);
        check(rows.size()==4 && rows[0].afterMessage==1 && rows[1].afterMessage==5,"User turns were mixed");
        check(rows[0].tickets.isEmpty() && rows[0].unconfirmedRecipients.isEmpty(),"Plain text created a receipt");
        check(rows[1].tickets.size()==1 && rows[1].unconfirmedRecipients==QStringList{"Tests"},"Partial dispatch lost");
        check(rows[1].tickets.first().number==1 && rows[1].tickets.first().status=="withdrawn","Lost durable ticket state");
        check(rows[2].tickets.size()==1 && rows[2].tickets.first().action=="create" &&
              rows[3].tickets.size()==1 && rows[3].tickets.first().action=="reopen" &&
              rows[3].tickets.first().number==2,"Repair was attributed to the wrong turn");
        check(sessions_->Conversation(main_).messages.size()==10,"Host receipt leaked into model messages");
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
    void Update(AgentApp::AgentViewApi*) override {
        if (step_ < 0) return;
        check(timer_.elapsed() < 15000,QStringLiteral("Dispatch transcript timed out at step %1").arg(step_));
        QString error;
        if (pass_ == "archive") {
            if (sessions_->Conversation(main_).messages.isEmpty()) return;
            const auto projected=receipts_->DispatchReceipts(main_);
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
        if (pass_ == "restore-receipts" && receipts_->DispatchReceipts(main_).isEmpty()) return;
        verifyLayout();
        verify();
        check(sessions_->SelectSession("p",tests_,error),error);
        check(receipts_->DispatchReceipts(tests_).isEmpty() && !transcript_->toPlainText().contains(QStringLiteral("工单 #2")),
              "Another session inherited the project's receipts");
        check(sessions_->SelectSession("p",main_,error),error);
        verify();
        std::printf("Verified automatic collaboration %s\n",pass_.toUtf8().constData());
        step_ = -1;
        window_->close();
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(DispatchTranscriptView)
