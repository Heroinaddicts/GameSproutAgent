#include "TraceWorkspace.h"
#include "FollowTextBrowser.h"
#include "TraceCommandCard.h"
#include "AgentPresentation.h"
#include "TracePresentation.h"
#include "SessionErrorText.h"
#include "ToolReceiptPresentation.h"
#include "ICodexAdapterModule.h"
#include <QClipboard>
#include <QGuiApplication>
#include <QComboBox>
#include <QDateTime>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QPointer>
#include <QPushButton>
#include <QResizeEvent>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSlider>
#include <QTextCursor>
#include <QTextBlock>
#include <QTextBlockFormat>
#include <QTextImageFormat>
#include <QTextBrowser>
#include <QTextTable>
#include <QTimer>
#include <QtMath>
#include <QUuid>
#include <algorithm>
#include <utility>

namespace {
constexpr int PageSize = 18;
QLabel* label(const char* name) {
    auto* value = new QLabel;
    value->setObjectName(name);
    value->setTextFormat(Qt::PlainText);
    return value;
}
QString clockTime(qint64 ms) { return ms>0 ? QDateTime::fromMSecsSinceEpoch(ms).toString("HH:mm:ss") : QStringLiteral("时间未记录"); }
QString latestOutput(QStringView text) {
    // Terminal progress often replaces a line with CR instead of appending LF.
    const auto newline=[](QChar c) { return c=='\r' || c=='\n' || c==QChar::LineSeparator || c==QChar::ParagraphSeparator; };
    while (!text.isEmpty() && text.back().isSpace()) text.chop(1);
    qsizetype start=text.size();
    while (start>0 && !newline(text.at(start-1))) --start;
    return text.mid(start).toString();
}
} // namespace

TraceWorkspace::TraceWorkspace(ICodexHistoryPages* nativePages, IApprovalModule& approvals)
    : nativePages_(nativePages), approvals_(approvals) {
    setObjectName("traceWorkspace");
    auto* column = new QVBoxLayout(this);
    column->setContentsMargins(0, 0, 0, 0);
    column->setSpacing(0);
    auto* head = new QVBoxLayout;
    head->setContentsMargins(32, 17, 30, 12);
    head->setSpacing(7);
    crumb_ = label("muted");
    crumb_->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
    crumb_->installEventFilter(this);
    head->addWidget(crumb_);
    auto* titles = new QHBoxLayout;
    title_ = label("traceTitle");
    title_->setWordWrap(false);
    title_->setMinimumHeight(43);
    title_->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Preferred);
    badge_ = label("badge");
    titles->addWidget(title_);
    titles->addWidget(badge_);
    titles->addStretch();
    head->addLayout(titles);
    subtitle_ = label("muted");
    head->addWidget(subtitle_);
    auto* rule = new QFrame;
    rule->setObjectName("headerRule");
    rule->setFrameShape(QFrame::HLine);
    head->addWidget(rule);
    auto* tools = new QHBoxLayout;
    tools->addWidget(new QLabel(QStringLiteral("执行轮次")));
    rounds_ = new QComboBox;
    rounds_->setObjectName("workbenchTurn");
    rounds_->setAccessibleName(QStringLiteral("执行轮次"));
    rounds_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    rounds_->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Fixed);
    rounds_->setMaximumWidth(245);
    earlierTurns_ = new QPushButton(QStringLiteral("更早"));
    laterTurns_ = new QPushButton(QStringLiteral("更近"));
    earlierTurns_->setObjectName("traceEarlierTurns");
    laterTurns_->setObjectName("traceLaterTurns");
    earlierTurns_->setToolTip(QStringLiteral("加载更早的执行轮次"));
    laterTurns_->setToolTip(QStringLiteral("返回较新的轮次列表"));
    tools->addWidget(earlierTurns_);
    tools->addWidget(rounds_,1);
    tools->addWidget(laterTurns_);
    connect(earlierTurns_, &QPushButton::clicked, this, &TraceWorkspace::EarlierTurns);
    connect(laterTurns_, &QPushButton::clicked, this, [this] {
        if (beforeTurns_.isEmpty()) return;
        ++loadGeneration_;
        awaitingEarlier_ = false;
        turnNotice_->hide();
        beforeTurns_.removeLast();
        RefreshTurns();
    });
    tools->addWidget(new QLabel(QStringLiteral("回放")));
    cursor_ = new QSlider(Qt::Horizontal);
    cursor_->setObjectName("traceReplay");
    cursor_->setMinimumWidth(36);
    cursor_->setMaximumWidth(78);
    cursor_->setAccessibleName(QStringLiteral("回放到所选事件"));
    tools->addWidget(cursor_);
    clock_ = label("muted");
    tools->addWidget(clock_);
    tools->addStretch();
    head->addLayout(tools);
    turnNotice_=label("traceTurnNotice");
    turnNotice_->setWordWrap(true);
    turnNotice_->hide();
    head->addWidget(turnNotice_);
    column->addLayout(head);
    auto* divider = new QFrame;
    divider->setObjectName("headerRule");
    divider->setFrameShape(QFrame::HLine);
    column->addWidget(divider);
    auto* heading = new QHBoxLayout;
    heading->setContentsMargins(32, 17, 30, 2);
    heading->setSpacing(7);
    auto* caption = label("sectionTitle");
    caption->setText(QStringLiteral("执行过程"));
    heading->addWidget(caption);
    count_ = label("muted");
    count_->setAlignment(Qt::AlignRight|Qt::AlignVCenter);
    count_->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
    count_->installEventFilter(this);
    heading->addWidget(count_,1);
    auto pageButton = [heading](const char* name, const QString& text) {
        auto* button = new QPushButton(text);
        button->setObjectName(name);
        button->hide();
        heading->addWidget(button);
        return button;
    };
    older_ = pageButton("traceOlder", QStringLiteral("上一页"));
    newer_ = pageButton("traceNewer", QStringLiteral("下一页"));
    latest_ = pageButton("traceLatest", QStringLiteral("跟随最新"));
    connect(older_, &QPushButton::clicked, this, [this] {
        timeline_->PauseFollowing();
        pageEnd_ = pageStart_;
        PaintTimeline(false);
        timeline_->Position(0);
    });
    connect(newer_, &QPushButton::clicked, this, [this] {
        pageEnd_ += PageSize;
        timeline_->PauseFollowing();
        PaintTimeline(false);
        timeline_->Position(0);
        if (pageEnd_==visibleCount_ && !timeline_->verticalScrollBar()->maximum()) timeline_->FollowEnd();
    });
    connect(latest_, &QPushButton::clicked, this, [this] {
        timeline_->FollowEnd();
        PaintTimeline();
    });
    column->addLayout(heading);
    timeline_ = new FollowTextBrowser;
    timeline_->onLatestPage=[this] { return pageEnd_==visibleCount_; };
    timeline_->followChanged=[this](bool follow) {
        latest_->setEnabled(!follow);
        latest_->setVisible(visibleCount_>PageSize || !follow);
    };
    timeline_->setObjectName("agentTimeline");
    timeline_->setOpenLinks(false);
    timeline_->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    connect(timeline_,&QTextBrowser::anchorClicked,this,[this](const QUrl& url){
        if (url.scheme()=="copy-command") {
            // Only links issued for this page can address the clipboard.
            if (!url.path().startsWith(copyPrefix_)) return;
            bool valid = false;
            const auto index = url.path().mid(copyPrefix_.size()).toInt(&valid);
            if (!valid || index<0 || index>=shown_.size()) return;
            const auto& command = shown_.at(index).command;
            if (!command.command.isEmpty() && !command.commandTruncated)
                QGuiApplication::clipboard()->setText(command.command);
            return;
        }
        const auto n=url.path().toLongLong();
        if (url.scheme()=="ticket" && openTicket && n>0) { openTicket(n); return; }
        if ((url.scheme()!="event" && url.scheme()!="command") || !n) return;
        const auto row=std::find_if(shown_.cbegin(),shown_.cend(),[n](const Row& r){ return r.toggle==n; });
        if (row==shown_.cend()) return;
        if (!row->command.id.isEmpty()) {
            auto& open = url.scheme()=="command" ? openCommands_ : openOutputs_;
            if (!open.remove(row->command.id)) open.insert(row->command.id);
        } else {
            if (url.scheme()!="event") return;
            if (!expanded_.remove(n)) expanded_.insert(n);
        }
        PaintTimeline(false);
    });
    timeline_->document()->setDefaultStyleSheet("p { margin-top:4px; margin-bottom:7px }");
    timeline_->setFrameShape(QFrame::NoFrame);
    timeline_->document()->setDocumentMargin(0);
    auto* body = new QVBoxLayout;
    body->setContentsMargins(29, 8, 26, 4);
    body->setSpacing(9);
    runningBar_=new QFrame;
    runningBar_->setObjectName("traceRunningCommands");
    runningBar_->setStyleSheet("QFrame#traceRunningCommands {background:#edf6ee;border:1px solid #c8dece;border-radius:6px;}");
    auto* active=new QVBoxLayout(runningBar_);
    active->setContentsMargins(10,6,8,8);
    active->setSpacing(6);
    auto* running=new QHBoxLayout;
    running->setSpacing(8);
    active->addLayout(running);
    runningCount_=new QLabel;
    runningCount_->setStyleSheet("color:#196449;font-weight:600;");
    running->addWidget(runningCount_);
    runningSelector_=new QComboBox;
    runningSelector_->setObjectName("traceRunningSelector");
    runningSelector_->setAccessibleName(QStringLiteral("正在执行的命令"));
    runningSelector_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    runningSelector_->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Fixed);
    runningSelector_->setMaxVisibleItems(8);
    running->addWidget(runningSelector_,1);
    auto* locate=new QPushButton(QStringLiteral("定位"));
    locate->setObjectName("traceLocateCommand");
    locate->setToolTip(QStringLiteral("跳到所选命令及实时结果"));
    running->addWidget(locate);
    connect(locate,&QPushButton::clicked,this,&TraceWorkspace::LocateRunning);
    connect(runningSelector_,&QComboBox::activated,this,&TraceWorkspace::LocateRunning);
    auto* progress=new QHBoxLayout;
    progress->setSpacing(10);
    runningElapsed_=label("traceRunningElapsed");
    runningElapsed_->setStyleSheet("color:#486757;border-right:1px solid #b7cebe;padding-right:10px;");
    runningElapsed_->setToolTip(QStringLiteral("从收到本条命令的执行开始记录起计时"));
    runningOutput_=label("traceRunningOutput");
    runningOutput_->setAccessibleName(QStringLiteral("最新命令输出"));
    runningOutput_->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
    progress->addWidget(runningElapsed_);
    progress->addWidget(runningOutput_,1);
    active->addLayout(progress);
    runningClock_=new QTimer(this);
    runningClock_->setInterval(1000);
    connect(runningClock_,&QTimer::timeout,this,&TraceWorkspace::RefreshElapsed);
    connect(runningSelector_,&QComboBox::currentIndexChanged,this,&TraceWorkspace::RefreshRunningDetails);
    runningBar_->hide();
    body->addWidget(runningBar_);
    body->addWidget(timeline_,1);
    timeline_->viewport()->installEventFilter(this);
    runningSelector_->installEventFilter(this);
    runningOutput_->installEventFilter(this);
    column->addLayout(body, 1);
    auto* footer = label("readonlyFooter");
    footer->setWordWrap(true);
    footer->setText(QStringLiteral("执行记录 · 只读     点击左侧会话名称可继续对话。"));
    column->addWidget(footer);
    connect(rounds_, &QComboBox::activated, this, [this](int index) {
        if (index<0 || index>=rounds_->count()) return;
        if (rounds_->itemData(index).toString().isEmpty()) {
            beforeTurns_.clear();
            Deactivate();
        }
        if (chooseRound)
            chooseRound({actor_.sessionId,
                         rounds_->itemData(index, Qt::UserRole + 1).toString(),
                         rounds_->itemData(index).toString(),
                         {}});
    });
    connect(cursor_, &QSlider::valueChanged, this, [this] {
        timeline_->FollowEnd();
        expanded_.clear();
        openCommands_.clear();
        openOutputs_.clear();
        PaintTimeline();
    });
}

void TraceWorkspace::Deactivate() {
    ++loadGeneration_;
    awaitingEarlier_=false;
    turnsDirty_=commandsDirty_=timelineDirty_=true;
    turnNotice_->hide();
    runningBar_->hide();
    runningSelector_->clear();
    runningClock_->stop();
}

void TraceWorkspace::Invalidate(const AgentTraceRef& ref) {
    if (ref.sessionId!=actor_.sessionId || ref.parentThreadId!=actor_.parentThreadId) return;
    if (ref==actor_) timelineDirty_=true;
    if (ref.taskId.isEmpty() && beforeTurns_.isEmpty() && !pageTurns_.contains(ref.parentTurnId)) turnsDirty_=true;
}

void TraceWorkspace::EarlierTurns() {
    if (!history_ || awaitingEarlier_) return;
    turnNotice_->hide();
    if (hasEarlier_ && !firstTurn_.isEmpty()) {
        beforeTurns_.append(firstTurn_);
        RefreshTurns();
    } else if (loadEarlier && nativePages_ && nativePages_->HasEarlierTurns(actor_.sessionId,actor_.parentThreadId)) {
        awaitingEarlier_=true;
        earlierTurns_->setEnabled(false);
        turnNotice_->setText(QStringLiteral("正在读取更早的执行轮次…"));
        turnNotice_->show();
        const auto request=++loadGeneration_;
        loadEarlier(actor_.sessionId,actor_.parentThreadId,
            [self=QPointer<TraceWorkspace>(this),request,before=firstTurn_,session=actor_.sessionId,
             thread=actor_.parentThreadId](const QString& error) {
                if (!self || request!=self->loadGeneration_ || session!=self->actor_.sessionId ||
                    thread!=self->actor_.parentThreadId) return;
                self->awaitingEarlier_=false;
                const bool advanced=error.isEmpty() && !self->history_->TurnPage(session,thread,before,1).turns.isEmpty();
                if (advanced && !before.isEmpty())
                    self->beforeTurns_.append(before);
                self->RefreshTurns();
                if (!advanced) {
                    self->turnNotice_->setText(error.isEmpty() ? QStringLiteral("此页没有新增的执行轮次。")
                                                              : sessionErrorText(error));
                    self->turnNotice_->show();
                }
            });
    }
}

void TraceWorkspace::RefreshAvailability() {
    const bool native=nativePages_ && !actor_.parentThreadId.isEmpty() &&
        nativePages_->HasEarlierTurns(actor_.sessionId,actor_.parentThreadId);
    earlierTurns_->setVisible(hasEarlier_ || native || awaitingEarlier_);
    earlierTurns_->setEnabled(!awaitingEarlier_);
    laterTurns_->setVisible(!beforeTurns_.isEmpty());
}

void TraceWorkspace::RefreshTurns() {
    turnsDirty_=false;
    const auto& session=actor_.sessionId;
    const auto& thread=actor_.parentThreadId;
    auto page=history_->TurnPage(session,thread,beforeTurns_.isEmpty() ? QString{} : beforeTurns_.last());
    if (page.turns.isEmpty() && !beforeTurns_.isEmpty()) {
        beforeTurns_.clear();
        page=history_->TurnPage(session,thread);
    }
    hasEarlier_=page.hasEarlier;
    firstTurn_=page.turns.isEmpty() ? QString{} : page.turns.first().root.parentTurnId;
    RefreshAvailability();
    QSignalBlocker block(rounds_);
    rounds_->clear();
    pageTurns_.clear();
    for (const auto& turn : std::as_const(page.turns)) {
        const auto& r=turn.root;
        if (r.sessionId!=session || r.parentThreadId!=thread || r.parentTurnId.isEmpty() || pageTurns_.contains(r.parentTurnId)) continue;
        pageTurns_.insert(r.parentTurnId);
        const auto stamp=turn.startedMs>0 ? QDateTime::fromMSecsSinceEpoch(turn.startedMs).toString("MM-dd HH:mm:ss")
                                          : QStringLiteral("时间未记录");
        rounds_->addItem(stamp + " · " + r.parentTurnId.left(8),r.parentTurnId);
        rounds_->setItemData(rounds_->count()-1,thread,Qt::UserRole+1);
    }
    // Browsing another page does not implicitly change the displayed actor.
    if (!actor_.parentTurnId.isEmpty() && !pageTurns_.contains(actor_.parentTurnId)) {
        rounds_->addItem(QStringLiteral("当前 · ") + actor_.parentTurnId.left(8),actor_.parentTurnId);
        rounds_->setItemData(rounds_->count()-1,thread,Qt::UserRole+1);
    }
    rounds_->addItem(QStringLiteral("跟随最新轮次"));
    const int selected = rounds_->findData(actor_.parentTurnId);
    rounds_->setCurrentIndex(selected < 0 ? rounds_->count() - 1 : selected);
    if (!awaitingEarlier_ && !beforeTurns_.isEmpty()) {
        turnNotice_->setText(QStringLiteral("轮次列表第 %1 页 · 在下拉框中选择要回放的轮次。").arg(beforeTurns_.size()+1));
        turnNotice_->show();
    }
}

void TraceWorkspace::IndexCommands(const AgentRunRecord& child) {
    commands_.clear();
    recordOrder_.clear();
    if (actor_.parentTurnId.isEmpty()) return;
    const auto records = approvals_.Records(actor_.sessionId);
    for (const auto& r : records) {
        if (!CommandPresentation::belongsTo(r,actor_,child)) continue;
        if (!commands_.contains(r.callId)) recordOrder_.append(r.callId);
        commands_.insert(r.callId,r);
    }
}

bool TraceWorkspace::eventFilter(QObject* watched, QEvent* event) {
    if (watched==crumb_) {
        if (event->type()==QEvent::Resize) FitBreadcrumb();
        return QWidget::eventFilter(watched,event);
    }
    if (event->type()==QEvent::Resize && !fittingPending_) {
        const auto* resize=static_cast<QResizeEvent*>(event);
        if (resize->size().width()!=resize->oldSize().width()) {
            // Let scrollbars and layouts settle before measuring both controls.
            fittingPending_=true;
            QTimer::singleShot(0,this,[this] {
                fittingPending_=false;
                if (isVisible()) FitCommands();
            });
        }
    }
    return QWidget::eventFilter(watched,event);
}

void TraceWorkspace::FitBreadcrumb() {
    const auto full=breadcrumb_.join(QStringLiteral("    ›    "));
    const auto metrics=crumb_->fontMetrics();
    const int available=crumb_->contentsRect().width();
    auto text=full;
    if (metrics.horizontalAdvance(text)>available)
        text=metrics.elidedText(breadcrumb_.join(QStringLiteral(" › ")),Qt::ElideMiddle,available);
    crumb_->setText(text);
    crumb_->setToolTip(text==full ? QString{} : full.toHtmlEscaped());
}

void TraceWorkspace::FitCommands() {
    UpdateCount();
    RefreshRunning();
    const int width=timeline_->viewport()->width();
    if (width==headerWidth_) return;
    headerWidth_=width;
    auto* scroll=timeline_->verticalScrollBar();
    const auto previous=scroll->value();
    const auto guard=timeline_->AdjustLayout();
    const bool bottom=timeline_->Following() && previous==scroll->maximum();
    QTextCursor edit(timeline_->document());
    edit.beginEditBlock();
    for (int i=0;i<shown_.size();++i) {
        const auto& row=shown_.at(i);
        if (auto* table=commandTables_.value(i); table && !row.commandExpanded)
            TraceCommandCard::updateHeader(*table,row.command,row.time,
                "copy-command:"+copyPrefix_+QString::number(i),row.toggle,width,false);
    }
    edit.endEditBlock();
    scroll->setValue(bottom ? scroll->maximum() : previous);
}

void TraceWorkspace::UpdateCount() {
    const auto current=events_.isEmpty() ? 0 : cursor_->value()+1;
    auto text=QStringLiteral("%1 / %2 条事件").arg(current).arg(events_.size());
    if (visibleCount_>PageSize) {
        const auto range=QStringLiteral("%1–%2").arg(pageStart_+1).arg(pageEnd_);
        text+=QStringLiteral("　显示第 %1 项").arg(range);
        count_->setToolTip(text);
        const auto metrics=count_->fontMetrics();
        if (metrics.horizontalAdvance(text)>count_->width())
            text=QStringLiteral("%1/%2 · %3 项").arg(current).arg(events_.size()).arg(range);
        if (metrics.horizontalAdvance(text)>count_->width()) text=range;
    } else count_->setToolTip({});
    count_->setText(text);
}

void TraceWorkspace::RefreshRunning() {
    // Page navigation never changes the replay boundary. Only the live edge
    // may consult active records; an earlier prefix may have unfinished starts.
    const bool live=cursor_->value()==cursor_->maximum() &&
        (actorStatus_.isEmpty() || actorStatus_=="running" || actorStatus_=="waiting_approval") &&
        (overview_.status.isEmpty() || overview_.status=="running" || overview_.status=="waiting_approval");
    if (runningBar_->isHidden() && !runningSelector_->count() &&
        (!live || (commandStarts_.isEmpty() && unpaired_.isEmpty()))) return;
    const auto selected=runningSelector_->currentData().toString();
    const QSignalBlocker block(runningSelector_);
    const QFontMetricsF metrics(runningSelector_->font(),runningSelector_);
    int count=0;
    const auto add=[&](const QString& id,const AgentTraceEvent* start) {
        const auto it=commands_.constFind(id);
        const auto* record=it==commands_.cend() ? nullptr : &it.value();
        if (record && (record->status!="running" || record->nativeFinal || record->exitCode)) return;
        if (!record && actorStatus_.isEmpty() && overview_.status.isEmpty()) return;
        const auto command=CommandPresentation::details(start,nullptr,record,true);
        const auto prefix=QStringLiteral("%1 · ").arg(count+1);
        const int room=runningSelector_->width()-42-qCeil(metrics.horizontalAdvance(prefix));
        const auto text=prefix+CommandPresentation::summary(command,metrics,room,Qt::ElideMiddle);
        if (count==runningSelector_->count()) runningSelector_->addItem(text,id);
        else {
            if (runningSelector_->itemData(count).toString()!=id) runningSelector_->setItemData(count,id);
            if (runningSelector_->itemText(count)!=text) runningSelector_->setItemText(count,text);
        }
        ++count;
    };
    if (live) {
        for (int i : std::as_const(commandStarts_)) add(events_.at(i).itemId,&events_.at(i));
        for (const auto& id : std::as_const(unpaired_)) add(id,nullptr);
    }
    while (runningSelector_->count()>count) runningSelector_->removeItem(runningSelector_->count()-1);
    runningCount_->setText(QStringLiteral("正在执行 (%1)").arg(count));
    if (count) runningSelector_->setCurrentIndex(qMax(0,runningSelector_->findData(selected)));
    else runningSelector_->hidePopup();
    runningBar_->setVisible(count>0);
    RefreshRunningDetails();
}

void TraceWorkspace::hideEvent(QHideEvent* event) {
    runningClock_->stop();
    QWidget::hideEvent(event);
}

void TraceWorkspace::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    RefreshRunningDetails();
}

void TraceWorkspace::RefreshRunningDetails() {
    const auto id=runningSelector_->currentData().toString();
    if (id.isEmpty() || runningBar_->isHidden()) {
        runningClock_->stop();
        runningSince_=0;
        runningElapsed_->clear();
        runningOutput_->clear();
        return;
    }
    // Record creation can precede approval. Only the actual command start
    // provides a timestamp; a ledger-only command may still have output.
    const auto start=starts_.value(id,-1);
    runningSince_=start<0 ? 0 : events_.at(start).observedMs;
    RefreshElapsed();
    const auto command=commands_.constFind(id);
    const auto line=command==commands_.cend() ? QString{} : latestOutput(command->output);
    runningOutput_->setText(line.isEmpty() ? QStringLiteral("暂无输出") :
        runningOutput_->fontMetrics().elidedText(line,Qt::ElideMiddle,qMax(0,runningOutput_->width()-4)));
}

void TraceWorkspace::RefreshElapsed() {
    const auto now=QDateTime::currentMSecsSinceEpoch();
    if (!runningBar_->isVisible() || runningSince_<=0 || runningSince_>now) {
        runningClock_->stop();
        runningElapsed_->clear();
        runningElapsed_->hide();
        return;
    }
    const auto seconds=(now-runningSince_)/1000;
    const auto two=[](qint64 value) { return QString::number(value).rightJustified(2,'0'); };
    auto elapsed=two(seconds/60%60)+':'+two(seconds%60);
    if (seconds>=3600) elapsed=two(seconds/3600)+':'+elapsed;
    runningElapsed_->setText(QStringLiteral("已运行 ")+elapsed);
    runningElapsed_->show();
    if (!runningClock_->isActive()) runningClock_->start();
}

void TraceWorkspace::LocateRunning() {
    if (runningBar_->isVisible() && cursor_->value()==cursor_->maximum())
        RevealCommand(runningSelector_->currentData().toString());
}

void TraceWorkspace::Display(IAgentHistory& history, const AgentTraceRef& ref, const QString& project,
                             const QString& session,const AgentRunRecord& child,const QList<CollaborationRequest>& orders) {
    orders_=orders;
    const bool changed = ref != actor_;
    const bool follow = changed || cursor_->value() == cursor_->maximum();
    if (changed) {
        if (ref.sessionId!=actor_.sessionId || ref.parentThreadId!=actor_.parentThreadId ||
            rounds_->findData(ref.parentTurnId)<0) beforeTurns_.clear();
        ++loadGeneration_;
        awaitingEarlier_=false;
        turnNotice_->hide();
        expanded_.clear();
        openCommands_.clear();
        openOutputs_.clear();
        runningSelector_->clear();
        shown_.clear();
        rowStarts_.clear();
        timeline_->FollowEnd();
    }
    history_ = &history;
    actor_ = ref;
    if (changed || commandsDirty_ || !ref.taskId.isEmpty()) {
        commandsDirty_=false;
        IndexCommands(child);
    }
    if (changed || turnsDirty_) RefreshTurns();
    const auto kind = ref.taskId.isEmpty() ? QStringLiteral("主 Agent") : QStringLiteral("子 Agent");
    const QStringList breadcrumb{project,session,kind};
    if (breadcrumb_!=breadcrumb) {
        breadcrumb_=breadcrumb;
        FitBreadcrumb();
    }
    const auto cutoff = !follow && cursor_->value()<events_.size() ? events_.at(cursor_->value()).sequence : -1;
    if (changed || timelineDirty_) {
        pageAnchor_=!timeline_->Following() && pageStart_<visible_.size() ? events_.at(visible_.at(pageStart_)).sequence : 0;
        timelineDirty_=false;
        actorName_=kind;
        actorStatus_.clear();
        for (const auto& node : history.DisplayAgents(ref))
            if (node.taskId == ref.taskId) { actorName_=node.title; actorStatus_=node.status; }
        auto next=history.DisplayTimeline(ref);
        // Corrections and loaded history can change existing events in place.
        // A repeated sequence number alone does not prove the prefix is unchanged.
        if (changed || projectedThrough_>=next.size() ||
            (projectedThrough_>=0 && !std::equal(events_.cbegin(),events_.cbegin()+projectedThrough_+1,next.cbegin())))
            projectedThrough_=-2;
        events_=std::move(next);
    }
    title_->setToolTip(actorName_);
    title_->setText(title_->fontMetrics().elidedText(actorName_, Qt::ElideRight, qMax(170, width() - 185)));
    const auto id = ref.taskId.isEmpty() ? ref.parentTurnId : ref.taskId;
    subtitle_->setText((ref.taskId.isEmpty() ? QStringLiteral("会话主 Agent") : QStringLiteral("由主 Agent 委派")) +
                       (id.isEmpty() ? QString{} : QStringLiteral("  ·  记录 %1").arg(id.left(12))));
    {
        QSignalBlocker freeze(cursor_);
        cursor_->setRange(0, qMax(0, int(events_.size()) - 1));
        if (follow) cursor_->setValue(cursor_->maximum());
        else if (cutoff>=0) {
            const auto next=std::upper_bound(events_.cbegin(),events_.cend(),cutoff,
                [](qint64 sequence, const auto& event){ return sequence<event.sequence; });
            cursor_->setValue(qMax(0,int(next-events_.cbegin())-1));
        }
        cursor_->setEnabled(events_.size() > 1);
    }
    PaintTimeline();
    if (changed && TracePresentation::ended(actorStatus_)) {
        timeline_->PauseFollowing();
        timeline_->Position(0);
    }
}

void TraceWorkspace::RevealCommand(const QString& callId) {
    if (!history_ || callId.isEmpty()) return;
    cursor_->setValue(cursor_->maximum());
    int index = -1;
    for (int i=0; i<visible_.size(); ++i) {
        const auto& event = events_.at(visible_.at(i));
        if ((event.kind=="tool-start" || event.kind=="tool-result") && event.itemId==callId) {
            index = i;
            break;
        }
    }
    const auto extra = unpaired_.indexOf(callId);
    if (extra>=0) index = int(visible_.size()+extra);
    if (index<0) return;
    timeline_->PauseFollowing();
    pageEnd_ = qMin(visibleCount_,index+PageSize);
    PaintTimeline(false);
    for (int i=0; i<shown_.size(); ++i) {
        auto* table = commandTables_.value(i);
        if (!table || shown_.at(i).command.id!=callId) continue;
        const auto guard=timeline_->AdjustLayout();
        timeline_->setTextCursor(table->cellAt(0,0).firstCursorPosition());
        auto* scroll=timeline_->verticalScrollBar();
        scroll->setValue(scroll->value()+timeline_->cursorRect().top()-10);
        timeline_->setFocus();
        break;
    }
}

void TraceWorkspace::ProjectThrough(int last) {
    if (last==projectedThrough_) return;
    if (projectedThrough_<-1 || last<projectedThrough_) {
        overview_={};
        starts_.clear();
        results_.clear();
        visible_.clear();
        commandStarts_.clear();
        lastAnswer_=projectedThrough_=-1;
    }
    // A new receipt can hide a prior start. Rebuild only the affected suffix
    // of the visible row index, retaining the full call index across pages.
    int dirty=projectedThrough_+1;
    for (int i=dirty;i<=last;++i) {
        const auto& e=events_.at(i);
        overview_.observe(e);
        if (e.kind=="answer") lastAnswer_=i;
        if (e.kind=="tool-result") {
            dirty=qMin(dirty,starts_.value(e.itemId,i));
            results_.insert(e.itemId,i);
        } else if (e.kind=="tool-start") {
            dirty=qMin(dirty,qMin(starts_.value(e.itemId,i),results_.value(e.itemId,i)));
            starts_.insert(e.itemId,i);
        }
    }
    while (!visible_.isEmpty() && visible_.constLast()>=dirty) visible_.removeLast();
    while (!commandStarts_.isEmpty() && commandStarts_.constLast()>=dirty) commandStarts_.removeLast();
    for (int i=dirty;i<=last;++i) {
        const auto& e=events_.at(i);
        if (e.kind=="tool-result") {
            const auto start=starts_.value(e.itemId,-1);
            if (start>=0 && events_.at(start).text=="commandExecution") continue;
        }
        if (e.kind=="tool-start" && e.text!="commandExecution" && results_.contains(e.itemId)) continue;
        if (e.kind=="tool-start" && e.text=="commandExecution" && !e.itemId.isEmpty() &&
            starts_.value(e.itemId)==i && !results_.contains(e.itemId)) commandStarts_.append(i);
        if (e.kind=="state" && !actor_.taskId.isEmpty() &&
            (e.itemId=="queued" || e.itemId=="starting" || e.itemId=="running")) continue;
        visible_.append(i);
    }
    projectedThrough_=last;
}

void TraceWorkspace::PaintTimeline(bool scrollToLatest) {
    if (!history_) return;
    const int last = events_.isEmpty() ? -1 : cursor_->value();
    const qint64 cut = last < 0 || last == events_.size() - 1 ? -1 : events_.at(last).sequence;
    ProjectThrough(last);
    if (pageAnchor_>0) {
        const auto anchor=std::lower_bound(visible_.cbegin(),visible_.cend(),pageAnchor_,
            [this](int index,qint64 seq){return events_.at(index).sequence<seq;});
        pageEnd_=int(anchor-visible_.cbegin())+(pageEnd_-pageStart_);
        pageAnchor_=0;
    }
    // Records can survive an interrupted turn without a corresponding trace.
    // They have no replay position and are only available at the live edge.
    unpaired_.clear();
    if (cut<0) for (const auto& id : std::as_const(recordOrder_))
        if (!starts_.contains(id) && !results_.contains(id)) unpaired_.append(id);
    RefreshRunning();
    const auto& view=overview_;
    badge_->setText(TracePresentation::state(cut<0 ? actorStatus_ : view.status));
    clock_->setText(last < 0 ? QStringLiteral("—") : clockTime(events_.at(last).observedMs));
    QList<Row> rows;
    rows.reserve(PageSize+2);
    QString html;
    if (!view.result.isEmpty())
        html="<h3>"+view.result.toHtmlEscaped()+"</h3>";
    if (view.ticket) html+=QStringLiteral("<p><a href='ticket:%1'>查看工单 #%1</a></p>").arg(view.ticket);
    if (!html.isEmpty()) rows.emplaceBack().html=std::move(html);
    visibleCount_=int(visible_.size()+unpaired_.size());
    pageEnd_=timeline_->Following() || visibleCount_<=PageSize ? visibleCount_ : qMin(pageEnd_,visibleCount_);
    pageStart_=qMax(0,pageEnd_-PageSize);
    const bool paged=visibleCount_>PageSize;
    for (auto* button : {older_,newer_}) button->setVisible(paged);
    older_->setEnabled(pageStart_>0);
    newer_->setEnabled(pageEnd_<visibleCount_);
    latest_->setVisible(paged || !timeline_->Following());
    latest_->setEnabled(!timeline_->Following());
    UpdateCount();
    for (int row = pageStart_; row < pageEnd_; ++row) {
        if (row>=visible_.size()) {
            const auto extra = row-visible_.size();
            const auto& record = commands_.constFind(unpaired_.at(extra)).value();
            auto& line = rows.emplaceBack();
            line.time = clockTime(record.startedMs);
            line.command = CommandPresentation::details(nullptr,nullptr,&record,true);
            line.toggle = -1-extra; // Local presentation only, never a trace sequence.
            line.commandExpanded = openCommands_.contains(line.command.id);
            line.expanded = openOutputs_.contains(line.command.id);
            continue;
        }
        const int i = visible_.at(row);
        const auto& e = events_.at(i);
        QString name, icon = "pulse", detail = e.text;
        const bool evidence = e.kind == "tool-result";
        if ((e.kind=="tool-start" && e.text=="commandExecution") ||
            (evidence && !starts_.contains(e.itemId) &&
             (e.toolTarget.contains("status") || (cut<0 && commands_.contains(e.itemId))))) {
            const auto record = commands_.constFind(e.itemId);
            const auto result = results_.value(e.itemId,-1);
            auto& line = rows.emplaceBack();
            line.command = CommandPresentation::details(evidence ? nullptr : &e,
                result<0 ? nullptr : &events_.at(result),cut>=0 || record==commands_.cend() ? nullptr : &record.value(),cut<0);
            if (result<0 && TracePresentation::ended(view.status) && line.command.state=="running")
                line.command.state = "unknown";
            line.time = clockTime(e.observedMs);
            line.toggle = e.sequence;
            line.commandExpanded = openCommands_.contains(line.command.id);
            line.expanded = openOutputs_.contains(line.command.id);
            continue;
        }
        const auto start = evidence ? events_.value(starts_.value(e.itemId,-1)) : AgentTraceEvent{};
        const bool note = e.kind == "summary" || e.kind == "work-note" || e.kind == "progress" || e.kind == "plan";
        if (e.kind == "state") {
            name = TracePresentation::state(e.itemId);
            icon = "check";
            if (e.itemId == "completed" || detail == e.itemId) detail.clear();
            else if (e.itemId == "failed")
                detail = actor_.taskId.isEmpty() ? sessionErrorText(detail) : failedRunText(detail);
        } else if (e.kind == "created") {
            name = QStringLiteral("接收委派任务");
            icon = "branch";
        } else if (e.kind == "plan") {
            name = QStringLiteral("执行计划");
        } else if (e.kind == "summary") {
            name = QStringLiteral("公开思考摘要");
        } else if (e.kind == "work-note")
            name = QStringLiteral("Agent 操作说明");
        else if (e.kind == "progress")
            name = QStringLiteral("公开进展");
        else if (e.kind == "tool-start") {
            name = TracePresentation::toolAction(e) + (TracePresentation::ended(view.status) ?
                QStringLiteral(" · 未收到回执") : QStringLiteral(" · 执行中"));
            detail.clear();
            icon = "terminal";
        } else if (evidence) {
            name = TracePresentation::toolAction(start) + (e.outcome=="error" ? QStringLiteral(" · 失败") :
                e.outcome=="delivered" ? QStringLiteral(" · 交付成功") : e.outcome=="ok" ? QStringLiteral(" · 已完成") : QStringLiteral(" · 已返回"));
            icon = "terminal";
        } else if (e.kind == "answer") {
            name = i==lastAnswer_ && view.status=="completed" ? QStringLiteral("本轮答复") : QStringLiteral("Agent 消息");
            icon = "session";
        } else if (e.kind == "receipt") {
            name = QStringLiteral("子任务回执");
            icon = "check";
        } else
            name = e.kind;
        auto& line=rows.emplaceBack();
        line.sequence=e.sequence;
        line.time=clockTime(e.observedMs);
        line.title=name;
        line.icon=icon;
        line.note=note;
        line.tag=note ? QStringLiteral("公开记录") : evidence ? QStringLiteral("执行证据") : QString{};
        const bool fold = evidence || (e.kind=="answer" && (detail.size()>180 || i!=lastAnswer_)) ||
                          (detail.size()>640 && e.kind!="state");
        if (fold && !detail.isEmpty()) {
            line.toggle=e.sequence;
            line.expanded=expanded_.contains(e.sequence);
            if (e.outcome=="error" && !line.expanded) line.text=TracePresentation::failureReason(e.text);
        }
        if (!detail.isEmpty() && (!fold || line.expanded)) {
            if (evidence) line.html=ToolReceiptPresentation::render(start,e);
            else {
                line.text=detail;
                line.markdown=e.kind=="answer";
            }
        }
    }
    if (last<0 && unpaired_.isEmpty()) rows.emplaceBack().text=QStringLiteral("本轮还没有执行记录。");
    if (pageEnd_==visibleCount_ && last>=0 && cut<0 && view.ticket && events_.at(last).observedMs>0 && view.status=="completed") {
        for (const auto& order : orders_) {
            if (order.number!=view.ticket) continue;
            for (const auto& event : order.history) {
                if (event.createdMs<=events_.at(last).observedMs) continue;
                QString label;
                if(event.action=="sign") label=QStringLiteral("已签收");
                else if(event.action=="reopen" || event.action=="return") label=QStringLiteral("已退回修订");
                else if(event.action=="deliver") label=QStringLiteral("已提交新交付");
                else if(event.action=="withdraw") label=QStringLiteral("已撤回");
                if(!label.isEmpty()) rows.emplaceBack().text=QStringLiteral("后续工单动态　%1　工单 #%2 %3")
                    .arg(clockTime(event.createdMs)).arg(order.number).arg(label);
            }
        }
    }
    ShowPage(std::move(rows),scrollToLatest);
    if (replay) replay(actor_, cut);
}

void TraceWorkspace::ShowPage(QList<Row> rows, bool scrollToLatest) {
    if (shown_==rows) return;
    const auto guard=timeline_->AdjustLayout();
    auto* scroll=timeline_->verticalScrollBar();
    const int pos=scroll->value();
    const bool bottom=scrollToLatest && timeline_->Following();
    auto* document = timeline_->document();
    // A command above the reader can grow even on a pinned page. Match the
    // first visible row across page edits by command ID or event sequence.
    qsizetype anchor=-1;
    int y=0;
    if (!timeline_->Following() && pos>0 && !rowStarts_.isEmpty()) {
        const auto at=timeline_->cursorForPosition(QPoint(timeline_->viewport()->width()/2,1)).position();
        for (auto i=rowStarts_.size();i>0;--i) {
            const auto& start=rowStarts_.at(i-1);
            if (start.position()>at) continue;
            const auto& old=shown_.at(i-1);
            const auto match=std::find_if(rows.cbegin(),rows.cend(),[&](const Row& row) {
                return old.command.id.isEmpty() ? old.sequence && row.sequence==old.sequence
                                                : row.command.id==old.command.id;
            });
            if (match!=rows.cend()) {
                anchor=match-rows.cbegin();
                y=timeline_->cursorRect(start).top();
            }
            break;
        }
    }
    const auto restore=[&] {
        if (anchor>=0) scroll->setValue(scroll->value()+timeline_->cursorRect(rowStarts_.at(anchor)).top()-y);
        else scroll->setValue(bottom ? scroll->maximum() : pos);
    };
    // Streaming output changes neither the command nor its position. Preserve
    // selection and layout in the rest of the page, including other live cards.
    bool cardsOnly = rows.size()==shown_.size();
    for (int i=0; cardsOnly && i<rows.size(); ++i) {
        const auto& a = shown_.at(i);
        const auto& b = rows.at(i);
        if (a==b) continue;
        cardsOnly = commandTables_.value(i) && a.command.id==b.command.id && a.toggle==b.toggle &&
            a.time==b.time && a.command.scriptOffset==b.command.scriptOffset && a.command.command==b.command.command &&
            a.command.directory==b.command.directory && a.command.commandTruncated==b.command.commandTruncated;
    }
    if (cardsOnly) {
        QTextCursor edit(document);
        edit.beginEditBlock();
        for (int i=0; i<rows.size(); ++i) {
            const auto& row = rows.at(i);
            const auto& old=shown_.at(i);
            if (row.commandExpanded!=old.commandExpanded)
                TraceCommandCard::updateHeader(*commandTables_.at(i),row.command,row.time,
                    "copy-command:"+copyPrefix_+QString::number(i),row.toggle,headerWidth_,row.commandExpanded);
            if (row.expanded!=old.expanded || row.command!=old.command)
                TraceCommandCard::updateResult(*commandTables_.at(i),row.command,row.toggle,row.expanded);
        }
        edit.endEditBlock();
        shown_=std::move(rows);
        restore();
        return;
    }
    // Appends keep all existing blocks. A changed receipt or a shifted page
    // replaces at most PageSize entries, never the whole turn.
    const bool append=!shown_.isEmpty() && shown_.size()<rows.size() &&
        std::equal(shown_.cbegin(),shown_.cend(),rows.cbegin());
    // Keep the previous viewport width while replacing a page. Laying out the
    // empty document first can hide the scrollbar and wrap the page twice.
    if (!append) {
        headerWidth_=timeline_->viewport()->width();
        document->setLayoutEnabled(false);
        commandTables_.clear();
        rowStarts_.clear();
        copyPrefix_=QUuid::createUuid().toString(QUuid::Id128)+'/';
        timeline_->clear();
    }
    commandTables_.resize(rows.size());
    QTextCursor cursor(document);
    cursor.movePosition(QTextCursor::End);
    cursor.beginEditBlock();
    QTextCharFormat title, time, tag, text;
    title.setFontWeight(QFont::DemiBold);
    time.setForeground(QColor("#607467"));
    time.setFontFamilies({"Consolas", "monospace"});
    time.setFontPointSize(8);
    tag.setFontPointSize(8);
    tag.setForeground(QColor("#627066"));
    text.setForeground(QColor("#465d4e"));
    for (qsizetype i=append ? shown_.size() : 0; i<rows.size(); ++i) {
        const auto& row=rows.at(i);
        QTextBlockFormat block;
        commandTables_[i] = nullptr;
        if (!row.command.id.isEmpty()) {
            if (!cursor.block().text().isEmpty()) cursor.insertBlock();
            rowStarts_.append(cursor);
            rowStarts_.last().setKeepPositionOnInsert(true);
            block.setLineHeight(7,QTextBlockFormat::FixedHeight);
            cursor.setBlockFormat(block);
            commandTables_[i]=TraceCommandCard::insert(cursor,row.command,row.time,
                "copy-command:"+copyPrefix_+QString::number(i),row.toggle,headerWidth_,row.commandExpanded,row.expanded);
            cursor.setBlockFormat(block);
            continue;
        }
        block.setTopMargin(6);
        block.setBottomMargin(8);
        if (row.note) block.setBackground(QColor("#eef5ea"));
        if (i && rows.at(i-1).command.id.isEmpty()) cursor.insertBlock(block,QTextCharFormat{});
        else cursor.setBlockFormat(block);
        rowStarts_.append(cursor);
        rowStarts_.last().setKeepPositionOnInsert(true);
        if (!row.title.isEmpty()) {
            cursor.insertText(row.time+"   ",time);
            QTextImageFormat icon;
            icon.setName(":/workbench/trace-"+row.icon+".svg");
            icon.setWidth(20);
            icon.setHeight(20);
            icon.setVerticalAlignment(QTextCharFormat::AlignMiddle);
            cursor.insertImage(icon);
            cursor.insertText("  "+row.title,title);
            if (!row.tag.isEmpty()) cursor.insertText("  "+row.tag,tag);
            if (row.toggle) {
                QTextCharFormat link;
                link.setAnchor(true);
                link.setAnchorHref("event:"+QString::number(row.toggle));
                link.setForeground(QColor("#23654d"));
                link.setFontUnderline(true);
                cursor.insertText(row.expanded ? QStringLiteral("  收起") : QStringLiteral("  展开"),link);
            }
            if (!row.html.isEmpty() || !row.text.isEmpty()) {
                block.setTopMargin(0);
                block.setLeftMargin(94);
                cursor.insertBlock(block,text);
            }
        }
        if (!row.html.isEmpty()) cursor.insertHtml(row.html);
        else if (row.markdown) cursor.insertMarkdown(row.text,QTextDocument::MarkdownFeatures(
            QTextDocument::MarkdownDialectGitHub)|QTextDocument::MarkdownNoHTML);
        else if (!row.text.isEmpty()) cursor.insertText(row.text,text);
        cursor.movePosition(QTextCursor::End);
    }
    cursor.endEditBlock();
    if (!append) document->setLayoutEnabled(true);
    shown_=std::move(rows);
    restore();
}
