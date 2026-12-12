#include "TraceWorkspace.h"
#include "AgentPresentation.h"
#include "TracePresentation.h"
#include "SessionErrorText.h"
#include "ToolReceiptPresentation.h"
#include <QComboBox>
#include <QDateTime>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSlider>
#include <QTextDocumentFragment>
#include <QTextBrowser>

namespace {
QLabel* label(const char* name) {
    auto* value = new QLabel;
    value->setObjectName(name);
    value->setTextFormat(Qt::PlainText);
    return value;
}
QString lines(const QString& text) { return text.toHtmlEscaped().replace('\n', "<br>"); }
QString clockTime(qint64 ms) { return ms>0 ? QDateTime::fromMSecsSinceEpoch(ms).toString("HH:mm:ss") : QStringLiteral("时间未记录"); }
} // namespace

TraceWorkspace::TraceWorkspace() {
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
    tools->addWidget(rounds_);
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
    column->addLayout(heading);
    timeline_ = new QTextBrowser;
    timeline_->setObjectName("agentTimeline");
    timeline_->setOpenLinks(false);
    connect(timeline_,&QTextBrowser::anchorClicked,this,[this](const QUrl& url){
        const auto n=url.path().toLongLong();
        if (url.scheme()=="ticket" && openTicket && n>0) { openTicket(n); return; }
        if (url.scheme()!="event" || n<=0) return;
        if (!expanded_.remove(n)) expanded_.insert(n);
        PaintTimeline();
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
        if (chooseRound)
            chooseRound({actor_.sessionId,
                         rounds_->itemData(index, Qt::UserRole + 1).toString(),
                         rounds_->itemData(index).toString(),
                         {}});
    });
    connect(cursor_, &QSlider::valueChanged, this, [this] { PaintTimeline(); });
}

void TraceWorkspace::Display(IAgentHistory& history, const AgentTraceRef& ref, const QString& project,
                             const QString& session,const QList<CollaborationRequest>& orders) {
    orders_=orders;
    const bool changed = ref != actor_;
    const bool follow = changed || cursor_->value() == cursor_->maximum();
    if (changed) expanded_.clear();
    history_ = &history;
    actor_ = ref;
    const auto rounds = history.Turns(ref.sessionId);
    QSignalBlocker block(rounds_);
    bool rebuild = rounds_->count() != rounds.size() + 1;
    for (int i = 0; !rebuild && i < rounds.size(); ++i) {
        const auto& r = rounds[i].root;
        rebuild = rounds_->itemData(i) != r.parentTurnId || rounds_->itemData(i, Qt::UserRole + 1) != r.parentThreadId;
    }
    if (rebuild) {
        rounds_->clear();
        for (int i = 0; i < rounds.size(); ++i) {
            const auto& r = rounds[i].root;
            rounds_->addItem(QStringLiteral("第 %1 轮 · %2").arg(i + 1).arg(clockTime(rounds[i].startedMs)), r.parentTurnId);
            rounds_->setItemData(i, r.parentThreadId, Qt::UserRole + 1);
        }
        rounds_->addItem(QStringLiteral("跟随最新轮次"));
    }
    const int selected = rounds_->findData(ref.parentTurnId);
    rounds_->setCurrentIndex(selected < 0 ? rounds_->count() - 1 : selected);
    const auto kind = ref.taskId.isEmpty() ? QStringLiteral("主 Agent") : QStringLiteral("子 Agent");
    crumb_->setText(QStringList{project, session, kind}.join(QStringLiteral("    ›    ")));
    QString name = kind;
    for (const auto& node : history.Agents(ref))
        if (node.taskId == ref.taskId) name = node.title;
    title_->setToolTip(name);
    title_->setText(title_->fontMetrics().elidedText(name, Qt::ElideRight, qMax(170, width() - 185)));
    const auto id = ref.taskId.isEmpty() ? ref.parentTurnId : ref.taskId;
    subtitle_->setText((ref.taskId.isEmpty() ? QStringLiteral("会话主 Agent") : QStringLiteral("由主 Agent 委派")) +
                       (id.isEmpty() ? QString{} : QStringLiteral("  ·  记录 %1").arg(id.left(12))));
    events_ = history.Timeline(ref);
    {
        QSignalBlocker freeze(cursor_);
        cursor_->setRange(0, qMax(0, int(events_.size()) - 1));
        if (follow) cursor_->setValue(cursor_->maximum());
        cursor_->setEnabled(events_.size() > 1);
    }
    PaintTimeline();
    if (changed) timeline_->verticalScrollBar()->setValue(0);
}

void TraceWorkspace::PaintTimeline() {
    if (!history_) return;
    const int last = events_.isEmpty() ? -1 : cursor_->value();
    const qint64 cut = last < 0 || last == events_.size() - 1 ? -1 : events_[last].sequence;
    QString status;
    for (const auto& n : history_->Agents(actor_, cut))
        if (n.taskId == actor_.taskId) status = n.status;
    badge_->setText(TracePresentation::state(status));
    clock_->setText(last < 0 ? QStringLiteral("—") : clockTime(events_[last].observedMs));
    count_->setText(QStringLiteral("%1 / %2 条事件").arg(last + 1).arg(events_.size()));
    const auto view=TracePresentation::overview(events_.mid(0,last+1));
    QString html;
    if (!view.result.isEmpty())
        html="<h3>"+view.result.toHtmlEscaped()+"</h3>";
    if (view.ticket) html+=QStringLiteral("<p><a href='ticket:%1'>查看工单 #%1</a></p>").arg(view.ticket);
    QSet<QString> received;
    QHash<QString,AgentTraceEvent> starts;
    for (int i=0;i<=last;++i) {
        const auto& e=events_[i];
        if (e.kind=="tool-start") starts.insert(e.itemId,e);
        if (e.kind=="tool-result") received.insert(e.itemId);
    }
    int lastAnswer=-1;
    for(int i=0;i<=last;++i) if(events_[i].kind=="answer") lastAnswer=i;
    for (int i = 0; i <= last; ++i) {
        const auto& e = events_[i];
        QString name, icon = "pulse", detail = e.text;
        const bool evidence = e.kind == "tool-result";
        if (e.kind=="tool-start" && received.contains(e.itemId)) continue;
        const bool note = e.kind == "summary" || e.kind == "work-note" || e.kind == "progress";
        if (e.kind == "state") {
            if (!actor_.taskId.isEmpty() && (e.itemId == "queued" || e.itemId == "starting" || e.itemId == "running"))
                continue;
            name = TracePresentation::state(e.itemId);
            icon = "check";
            if (e.itemId == "completed" || detail == e.itemId) detail.clear();
            else if (e.itemId == "failed")
                detail = actor_.taskId.isEmpty() ? sessionErrorText(detail) : failedRunText(detail);
        } else if (e.kind == "created") {
            name = QStringLiteral("接收委派任务");
            icon = "branch";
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
            const auto start=starts.value(e.itemId);
            name = TracePresentation::toolAction(start) + (e.outcome=="error" ? QStringLiteral(" · 失败") :
                e.outcome=="delivered" ? QStringLiteral(" · 交付成功") : e.outcome=="ok" ? QStringLiteral(" · 已完成") : QStringLiteral(" · 已返回"));
            icon = "terminal";
        } else if (e.kind == "answer") {
            name = i==lastAnswer && view.status=="completed" ? QStringLiteral("最终答复") : QStringLiteral("Agent 消息");
            icon = "session";
        } else if (e.kind == "receipt") {
            name = QStringLiteral("子任务回执");
            icon = "check";
        } else
            name = e.kind;
        const QString tag = note ? QStringLiteral("公开记录") : evidence ? QStringLiteral("执行证据") : QString{};
        QString content =
            "<b>" + name.toHtmlEscaped() + "</b>　<span style='font-size:10px;color:#627066'>" + tag + "</span>";
        const bool fold = evidence || (e.kind=="answer" && (detail.size()>180 || i!=lastAnswer));
        if (fold && !detail.isEmpty()) {
            content += QStringLiteral("　<a href='event:%1'>%2</a>").arg(e.sequence)
                       .arg(expanded_.contains(e.sequence) ? QStringLiteral("收起") : QStringLiteral("展开"));
            if (e.outcome=="error" && !expanded_.contains(e.sequence)) {
                const auto reason=TracePresentation::failureReason(e.text);
                if (!reason.isEmpty()) content+="<br>"+lines(reason);
            }
        }
        if (!detail.isEmpty() && (!fold || expanded_.contains(e.sequence))) {
            if (evidence)
                content += "<table width='100%' cellspacing='0' cellpadding='9'><tr><td bgcolor='#eff4ef' style='color:#24382d'>" +
                           ToolReceiptPresentation::render(starts.value(e.itemId), e) + "</td></tr></table>";
            else
                if (e.kind=="answer") {
                    QTextDocument markdown;
                    markdown.setMarkdown(detail,QTextDocument::MarkdownFeatures(QTextDocument::MarkdownDialectGitHub)|QTextDocument::MarkdownNoHTML);
                    const auto body=markdown.toHtml().section("<body",1).section('>',1).section("</body>",0,0);
                    content += "<br>"+body;
                } else content += "<br><span style='color:#465d4e'>" + lines(detail) + "</span>";
        }
        html += "<table width='100%' cellspacing='0' cellpadding='5'><tr><td width='66' valign='top' nowrap><span "
                "style='font-size:11px;font-family:Consolas;color:#607467;white-space:nowrap'>" +
                clockTime(e.observedMs) +
                "</span></td>"
                "<td width='22' valign='top' style='border-left:1px solid #cbddc9'><img width='23' height='23' "
                "src=':/workbench/trace-" +
                icon + ".svg'></td><td " + (note ? QString("bgcolor='#eef5ea'") : QString{}) + ">" + content +
                "</td></tr></table><p style='font-size:3px;margin:0'>&nbsp;</p>";
    }
    if (last<0) html+=QStringLiteral("<p>本轮还没有执行记录。</p>");
    if (last>=0 && cut<0 && view.ticket && events_[last].observedMs>0 && view.status=="completed") {
        for (const auto& order : orders_) {
            if (order.number!=view.ticket) continue;
            for (const auto& event : order.history) {
                if (event.createdMs<=events_[last].observedMs) continue;
                QString label;
                if(event.action=="sign") label=QStringLiteral("已签收");
                else if(event.action=="reopen" || event.action=="return") label=QStringLiteral("已退回修订");
                else if(event.action=="deliver") label=QStringLiteral("已提交新交付");
                else if(event.action=="withdraw") label=QStringLiteral("已撤回");
                if(!label.isEmpty()) html+=QStringLiteral("<p><b>后续工单动态</b>　%1　工单 #%2 %3</p>")
                    .arg(clockTime(event.createdMs)).arg(order.number).arg(label);
            }
        }
    }
    int pos = timeline_->verticalScrollBar()->value();
    timeline_->setHtml(html);
    timeline_->verticalScrollBar()->setValue(pos);
    if (replay) replay(actor_, cut);
}
