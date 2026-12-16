#include "TraceWorkspace.h"
#include "AgentPresentation.h"
#include "TracePresentation.h"
#include "SessionErrorText.h"
#include "ToolReceiptPresentation.h"
#include "ICodexAdapterModule.h"
#include <QComboBox>
#include <QDateTime>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QPointer>
#include <QPushButton>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSlider>
#include <QTextCursor>
#include <QTextBlockFormat>
#include <QTextImageFormat>
#include <QTextBrowser>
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
} // namespace

TraceWorkspace::TraceWorkspace(ICodexHistoryPages* nativePages) : nativePages_(nativePages) {
    setObjectName("traceWorkspace");
    auto* column = new QVBoxLayout(this);
    column->setContentsMargins(0, 0, 0, 0);
    column->setSpacing(0);
    auto* head = new QVBoxLayout;
    head->setContentsMargins(32, 17, 30, 12);
    head->setSpacing(7);
    crumb_ = label("muted");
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
    rounds_->setMinimumContentsLength(11);
    earlierTurns_ = new QPushButton(QStringLiteral("更早"));
    laterTurns_ = new QPushButton(QStringLiteral("更近"));
    earlierTurns_->setObjectName("traceEarlierTurns");
    laterTurns_->setObjectName("traceLaterTurns");
    earlierTurns_->setToolTip(QStringLiteral("加载更早的执行轮次"));
    laterTurns_->setToolTip(QStringLiteral("返回较新的轮次列表"));
    tools->addWidget(earlierTurns_);
    tools->addWidget(rounds_);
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
    cursor_->setFixedWidth(78);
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
    auto* caption = label("sectionTitle");
    caption->setText(QStringLiteral("执行过程"));
    heading->addWidget(caption);
    heading->addStretch();
    count_ = label("muted");
    heading->addWidget(count_);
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
        followLatest_ = false;
        pageEnd_ = pageStart_;
        PaintTimeline(false);
        timeline_->verticalScrollBar()->setValue(0);
    });
    connect(newer_, &QPushButton::clicked, this, [this] {
        pageEnd_ += PageSize;
        followLatest_ = pageEnd_ >= visibleCount_;
        PaintTimeline();
        timeline_->verticalScrollBar()->setValue(0);
    });
    connect(latest_, &QPushButton::clicked, this, [this] {
        followLatest_ = true;
        PaintTimeline();
        timeline_->verticalScrollBar()->setValue(timeline_->verticalScrollBar()->maximum());
    });
    column->addLayout(heading);
    timeline_ = new QTextBrowser;
    timeline_->setObjectName("agentTimeline");
    timeline_->setOpenLinks(false);
    connect(timeline_,&QTextBrowser::anchorClicked,this,[this](const QUrl& url){
        const auto n=url.path().toLongLong();
        if (url.scheme()=="ticket" && openTicket && n>0) { openTicket(n); return; }
        if (url.scheme()!="event" || n<=0 || std::none_of(shown_.cbegin(),shown_.cend(),
            [n](const Row& row){ return row.toggle==n; })) return;
        if (!expanded_.remove(n)) expanded_.insert(n);
        PaintTimeline(false);
    });
    timeline_->document()->setDefaultStyleSheet("p { margin-top:4px; margin-bottom:7px }");
    timeline_->setFrameShape(QFrame::NoFrame);
    timeline_->document()->setDocumentMargin(0);
    auto* body = new QVBoxLayout;
    body->setContentsMargins(29, 8, 26, 4);
    body->addWidget(timeline_);
    column->addLayout(body, 1);
    auto* footer = label("readonlyFooter");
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
        followLatest_ = true;
        expanded_.clear();
        PaintTimeline();
    });
}

void TraceWorkspace::Deactivate() {
    ++loadGeneration_;
    awaitingEarlier_=false;
    turnsDirty_=true;
    turnNotice_->hide();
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

void TraceWorkspace::Display(IAgentHistory& history, const AgentTraceRef& ref, const QString& project,
                             const QString& session,const QList<CollaborationRequest>& orders) {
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
        shown_.clear();
        followLatest_ = true;
    }
    history_ = &history;
    actor_ = ref;
    if (changed || turnsDirty_) RefreshTurns();
    const auto kind = ref.taskId.isEmpty() ? QStringLiteral("主 Agent") : QStringLiteral("子 Agent");
    crumb_->setText(QStringList{project, session, kind}.join(QStringLiteral("    ›    ")));
    const auto cutoff = !follow && cursor_->value()<events_.size() ? events_.at(cursor_->value()).sequence : -1;
    if (changed || timelineDirty_) {
        pageAnchor_=!followLatest_ && pageStart_<visible_.size() ? events_.at(visible_.at(pageStart_)).sequence : 0;
        timelineDirty_=false;
        projectedThrough_=-2;
        actorName_=kind;
        actorStatus_.clear();
        for (const auto& node : history.DisplayAgents(ref))
            if (node.taskId == ref.taskId) { actorName_=node.title; actorStatus_=node.status; }
        events_ = history.DisplayTimeline(ref);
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
    if (changed) timeline_->verticalScrollBar()->setValue(0);
}

void TraceWorkspace::PaintTimeline(bool scrollToLatest) {
    if (!history_) return;
    const int last = events_.isEmpty() ? -1 : cursor_->value();
    const qint64 cut = last < 0 || last == events_.size() - 1 ? -1 : events_[last].sequence;
    if (projectedThrough_!=last) {
        projectedThrough_=last;
        overview_=TracePresentation::overview(events_.mid(0,last+1));
        starts_.clear();
        visible_.clear();
        lastAnswer_=-1;
        // Index the selected prefix once. Paging or expanding a receipt uses
        // its original call even when the start is outside the displayed page.
        QSet<QString> received;
        for (int i=last;i>=0;--i) {
            const auto& e=events_.at(i);
            if (e.kind=="tool-result") received.insert(e.itemId);
            if (e.kind=="tool-start") {
                starts_.insert(e.itemId,i);
                if (received.contains(e.itemId)) continue;
            }
            if (e.kind=="state" && !actor_.taskId.isEmpty() &&
                (e.itemId=="queued" || e.itemId=="starting" || e.itemId=="running")) continue;
            if (e.kind=="answer" && lastAnswer_<0) lastAnswer_=i;
            visible_.append(i);
        }
        std::reverse(visible_.begin(),visible_.end());
        if (pageAnchor_>0) {
            const auto anchor=std::lower_bound(visible_.cbegin(),visible_.cend(),pageAnchor_,
                [this](int index,qint64 seq){return events_.at(index).sequence<seq;});
            pageEnd_=int(anchor-visible_.cbegin())+(pageEnd_-pageStart_);
            pageAnchor_=0;
        }
    }
    const auto& view=overview_;
    badge_->setText(TracePresentation::state(cut<0 ? actorStatus_ : view.status));
    clock_->setText(last < 0 ? QStringLiteral("—") : clockTime(events_[last].observedMs));
    QList<Row> rows;
    rows.reserve(PageSize+2);
    QString html;
    if (!view.result.isEmpty())
        html="<h3>"+view.result.toHtmlEscaped()+"</h3>";
    if (view.ticket) html+=QStringLiteral("<p><a href='ticket:%1'>查看工单 #%1</a></p>").arg(view.ticket);
    if (!html.isEmpty()) rows.emplaceBack().html=std::move(html);
    visibleCount_=int(visible_.size());
    pageEnd_=followLatest_ ? visibleCount_ : qMin(pageEnd_,visibleCount_);
    pageStart_=qMax(0,pageEnd_-PageSize);
    const bool paged=visibleCount_>PageSize;
    for (auto* button : {older_,newer_,latest_}) button->setVisible(paged);
    older_->setEnabled(pageStart_>0);
    newer_->setEnabled(pageEnd_<visibleCount_);
    latest_->setEnabled(!followLatest_);
    auto count=QStringLiteral("%1 / %2 条事件").arg(last+1).arg(events_.size());
    if (paged) count+=QStringLiteral("　显示第 %1–%2 项").arg(pageStart_+1).arg(pageEnd_);
    count_->setText(count);
    for (int row = pageStart_; row < pageEnd_; ++row) {
        const int i = visible_.at(row);
        const auto& e = events_.at(i);
        QString name, icon = "pulse", detail = e.text;
        const bool evidence = e.kind == "tool-result";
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
            name = i==lastAnswer_ && view.status=="completed" ? QStringLiteral("最终答复") : QStringLiteral("Agent 消息");
            icon = "session";
        } else if (e.kind == "receipt") {
            name = QStringLiteral("子任务回执");
            icon = "check";
        } else
            name = e.kind;
        auto& line=rows.emplaceBack();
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
    if (last<0) rows.emplaceBack().text=QStringLiteral("本轮还没有执行记录。");
    if (pageEnd_==visibleCount_ && last>=0 && cut<0 && view.ticket && events_[last].observedMs>0 && view.status=="completed") {
        for (const auto& order : orders_) {
            if (order.number!=view.ticket) continue;
            for (const auto& event : order.history) {
                if (event.createdMs<=events_[last].observedMs) continue;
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
    auto* scroll=timeline_->verticalScrollBar();
    const int pos=scroll->value();
    const bool bottom=scrollToLatest && followLatest_ && !shown_.isEmpty() && pos==scroll->maximum();
    // Appends keep all existing blocks. A changed receipt or a shifted page
    // replaces at most PageSize entries, never the whole turn.
    const bool append=!shown_.isEmpty() && shown_.size()<rows.size() &&
        std::equal(shown_.cbegin(),shown_.cend(),rows.cbegin());
    // Keep the previous viewport width while replacing a page. Laying out the
    // empty document first can hide the scrollbar and wrap the page twice.
    auto* document = timeline_->document();
    if (!append) {
        document->setLayoutEnabled(false);
        timeline_->clear();
    }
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
        block.setTopMargin(6);
        block.setBottomMargin(8);
        if (row.note) block.setBackground(QColor("#eef5ea"));
        if (i) cursor.insertBlock(block,QTextCharFormat{});
        else cursor.setBlockFormat(block);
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
    scroll->setValue(bottom ? scroll->maximum() : pos);
}
