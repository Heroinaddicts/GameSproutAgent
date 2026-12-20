#include "TicketBoard.h"
#include "CollaborationPresentation.h"
#include "WorkflowPresentation.h"
#include "IProjectModule.h"
#include <QButtonGroup>
#include <QGraphicsScene>
#include <QGraphicsProxyWidget>
#include <QGraphicsView>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QPushButton>
#include <QScrollBar>
#include <QStackedWidget>
#include <QTextBrowser>
#include <QTimer>
#include <QUrlQuery>
#include <algorithm>

namespace {
QString esc(const QString& s) { return s.toHtmlEscaped(); }
QString route(const QString& p, const QString& s, qint64 n) {
    QUrl url;
    url.setScheme("ticket");
    url.setPath("open");
    QUrlQuery q;
    q.addQueryItem("project", p);
    q.addQueryItem("session", s);
    q.addQueryItem("number", QString::number(n));
    url.setQuery(q);
    return url.toString(QUrl::FullyEncoded).toHtmlEscaped();
}
} // namespace

DispatchBlockerText dispatchBlockerText(const AgentCollaborationWork& work) {
    if (work.phase != "blocked" || work.kind != "execute" || work.userStopped) return {};
    if (!work.continueBlockReason.isEmpty()) {
        const auto title = work.blockerCode == "delivery_scope_unavailable"
            ? QStringLiteral("当前无法继续 · 上次交付范围未授权") : QStringLiteral("当前无法继续");
        return {title, work.continueBlockReason, true};
    }
    if (work.blockerCode == "delivery_scope_unavailable")
        return {QStringLiteral("交付范围未授权"), QStringLiteral("请发单方核对项目输出目录和接单会话的职责范围，按原单限制调整交付位置。")};
    if (work.blockerCode == "missing_receipt")
        return {QStringLiteral("缺少交付回执"), QStringLiteral("发单方仍在等待交付，请执行方核对工单记录，确认缺失后补交。")};
    if (work.blockerCode == "execution_failed")
        return {QStringLiteral("执行失败"), QStringLiteral("发单方仍在等待本次交付，请先在执行会话核对已有结果。")};
    return {};
}

TicketBoard::TicketBoard(IProjectModule& projects, ISessionModule& sessions, ICollaborationModule& tickets)
    : projects_(projects), sessions_(sessions), tickets_(tickets) {
    setObjectName("boardPage");
    auto* col = new QVBoxLayout(this);
    col->setContentsMargins(30, 20, 30, 22);
    col->setSpacing(12);
    auto* tabs = new QHBoxLayout;
    relations_ = new QPushButton(QStringLiteral("会话关系图"));
    all_ = new QPushButton(QStringLiteral("全部工单"));
    relations_->setObjectName("mapTab");
    all_->setObjectName("ticketsTab");
    relations_->setCheckable(true);
    all_->setCheckable(true);
    tabs->addWidget(relations_);
    tabs->addWidget(all_);
    tabs->addStretch();
    col->addLayout(tabs);
    crumb_ = new QLabel;
    crumb_->setObjectName("muted");
    col->addWidget(crumb_);
    auto* titleRow = new QHBoxLayout;
    title_ = new QLabel;
    title_->setObjectName("boardTitle");
    title_->setTextFormat(Qt::PlainText);
    titleRow->addWidget(title_);
    titleRow->addStretch();
    chat_ = new QPushButton(QStringLiteral("进入会话对话"));
    titleRow->addWidget(chat_);
    col->addLayout(titleRow);
    pages_ = new QStackedWidget;
    map_ = new QGraphicsView;
    map_->setObjectName("relationshipMap");
    map_->setScene(new QGraphicsScene(map_));
    map_->setRenderHint(QPainter::Antialiasing);
    map_->setStyleSheet("border:1px solid #cedaca;border-radius:8px;background:#f4f7ef;");
    QPixmap dots(16, 16);
    dots.fill(QColor("#f4f7ef"));
    QPainter painter(&dots);
    painter.setPen(QColor("#ccd9c9"));
    painter.drawPoint(8, 8);
    painter.end();
    map_->setBackgroundBrush(QBrush(dots));
    list_ = new QTextBrowser;
    list_->setObjectName("ticketLanes");
    list_->setOpenLinks(false);
    auto* navigation = new QButtonGroup(this);
    navigation->addButton(relations_, pages_->addWidget(map_));
    navigation->addButton(all_, pages_->addWidget(list_));
    relations_->setChecked(true);
    col->addWidget(pages_, 1);
    chat_->setObjectName("enterSession");
    connect(chat_, &QPushButton::clicked, this, [this] {
        auto p = projects_.ActiveProjectId();
        if (navigate) navigate(p, sessions_.ActiveSessionId(p), 0);
    });
    connect(navigation, &QButtonGroup::idToggled, this, [this](int index, bool checked) {
        if (!checked || index == pages_->currentIndex()) return;
        pages_->setCurrentIndex(index);
        Refresh();
    });
    connect(list_, &QTextBrowser::anchorClicked, this, [this](const QUrl& url) {
        QUrlQuery q(url);
        if (navigate)
            navigate(q.queryItemValue("project"), q.queryItemValue("session"), q.queryItemValue("number").toLongLong());
    });
}

TicketBoard::Blockers TicketBoard::BlockedExecutions(const QString& owner) const {
    Blockers result;
    for (const auto& work : sessions_.CollaborationWork(owner)) {
        if (work.kind != "execute" || work.phase != "blocked") continue;
        const auto issue = dispatchBlockerText(work);
        const auto text = issue.current ? issue.cause + QStringLiteral(" · ") + issue.guidance
                        : issue.cause.isEmpty() ? CollaborationPresentation::workLabel(work)
                        : QStringLiteral("受阻 · ") + issue.cause;
        result.insert({work.number, work.revision}, text);
    }
    return result;
}

void TicketBoard::WorkChanged(const QString& owner, bool busy) {
    // A worker can stop without changing the ticket revision. Ignore streaming
    // updates and sessions that have no execution on the visible board.
    const auto shown = displayedBlockers_.constFind(owner);
    if (shown == displayedBlockers_.cend() || (busy && (shown->isEmpty() || busyOwners_.contains(owner)))) return;
    if (*shown != BlockedExecutions(owner)) Refresh();
    if (busy) busyOwners_.insert(owner);
    else busyOwners_.remove(owner);
}

void TicketBoard::Refresh() {
    const auto project = projects_.ActiveProjectId(), sid = sessions_.ActiveSessionId(project);
    const auto rows = sessions_.Sessions(project);
    QHash<QString, QString> names;
    for (const auto& s : rows)
        names.insert(s.id, s.name);
    QString projectName;
    for (const auto& p : projects_.Projects())
        if (p.id == project) projectName = p.name;
    bool map = pages_->currentWidget() == map_;
    (map ? relations_ : all_)->setChecked(true);
    chat_->setVisible(map && !sid.isEmpty());
    crumb_->setText(map ? projectName + QStringLiteral("    ›    工单关系")
                        : QStringLiteral("工作区    ›    全部项目"));
    title_->setText(map ? names.value(sid, QStringLiteral("会话关系图")) : QStringLiteral("工单看板"));
    displayedBlockers_.clear();
    busyOwners_.clear();
    const auto blocker = [this](const CollaborationRequest& ticket) -> QString {
        if (ticket.status != "accepted" && ticket.status != "returned") return {};
        const auto& owner = ticket.responderId;
        if (!displayedBlockers_.contains(owner)) displayedBlockers_.insert(owner, BlockedExecutions(owner));
        return displayedBlockers_.value(owner).value({ticket.number, ticket.revision});
    };
    if (!map) {
        QStringList lanes[4];
        bool paused = false;
        for (const auto& p : projects_.Projects())
            for (const auto& s : sessions_.Sessions(p.id))
                for (const auto& t : tickets_.Requests(p.id, s.id))
                    if (t.responderId == s.id) {
                        int lane = t.status == "open"                                  ? 0
                                   : t.status == "delivered"                           ? 2
                                   : (t.status == "signed" || t.status == "withdrawn") ? 3
                                                                                       : 1;
                        auto status = blocker(t);
                        if (status.isEmpty()) {
                            status = CollaborationPresentation::state(t.status);
                            const auto progress = WorkflowPresentation::progress(t);
                            if (!progress.isEmpty()) status += QStringLiteral(" · ") + progress;
                        } else paused = true;
                        const auto source = t.workflow["handoff"].toObject()["number"].toInteger();
                        if (source > 0) status += QStringLiteral(" · 接自直接任务 #%1").arg(source);
                        lanes[lane] << "<p><a style='color:#196448' href='" + route(p.id, s.id, t.number) + "'>#" +
                                           QString::number(t.number) + "　" + esc(t.title) + "</a><br>" + esc(p.name) +
                                           " / " + esc(s.name) + "<br>" +
                                           esc(status) + "</p>";
                    }
        QString html = "<table width='100%' cellspacing='8' cellpadding='12'><tr>";
        const QStringList heads = {QStringLiteral("待接单"), paused ? QStringLiteral("执行中 / 受阻") : QStringLiteral("执行中"),
                                   QStringLiteral("待签收"), QStringLiteral("已签收 / 已撤回")};
        for (int i = 0; i < 4; ++i)
            html += "<td width='25%' valign='top' bgcolor='#edf3e9'><b>" + heads[i] + "　" +
                    QString::number(lanes[i].size()) + "</b>" +
                    (lanes[i].isEmpty() ? QStringLiteral("<p>暂无工单</p>") : lanes[i].join("")) + "</td>";
        html+="</tr></table>";
        if (html==lanesHtml_) return;
        const auto x=list_->horizontalScrollBar()->value();
        const auto y=list_->verticalScrollBar()->value();
        lanesHtml_=html;
        list_->setHtml(lanesHtml_);
        list_->horizontalScrollBar()->setValue(x);
        list_->verticalScrollBar()->setValue(y);
        return;
    }
    auto* scene = map_->scene();
    scene->clear();
    QHash<QString, QList<AgentSession>> children;
    for (const auto& s : rows)
        children[s.parentSessionId].append(s);
    QHash<QString, QPointF> points;
    int leaf = 0;
    std::function<qreal(const AgentSession&, int)> place = [&](const AgentSession& s, int depth) {
        const auto list = children.value(s.id);
        qreal x = 0;
        if (list.isEmpty())
            x = leaf++ * 264;
        else {
            qreal first = 0, last = 0;
            for (int i = 0; i < list.size(); ++i) {
                last = place(list[i], depth + 1);
                if (!i) first = last;
            }
            x = (first + last) / 2;
        }
        points.insert(s.id, {x, depth * 176.});
        return x;
    };
    for (const auto& root : children.value({}))
        place(root, 0);
    for (const auto& s : rows)
        if (points.contains(s.parentSessionId)) {
            const auto a = points[s.parentSessionId] + QPointF(118, 116), b = points[s.id] + QPointF(118, 0);
            QPainterPath path(a);
            auto y = (a.y() + b.y()) / 2;
            path.lineTo(a.x(), y);
            path.lineTo(b.x(), y);
            path.lineTo(b);
            scene->addPath(path, QPen(QColor("#82a58a"), 2));
        }
    // Work sent across two branches is a different edge from the project ownership tree.
    for (const auto& s : rows)
        for (const auto& t : tickets_.Requests(project, s.id)) {
            if (t.requesterId != s.id || !points.contains(t.responderId)) continue;
            const auto direct = children.value(s.id);
            const bool parentRoute = std::any_of(direct.cbegin(), direct.cend(),
                                                 [&](const auto& child) { return child.id == t.responderId; });
            if (parentRoute) continue;
            const auto a = points[s.id] + QPointF(118, 116), b = points[t.responderId] + QPointF(118, 116);
            qreal y = qMax(a.y(), b.y()) + 24;
            QPainterPath wire(a);
            wire.lineTo(a.x(), y);
            wire.lineTo(b.x(), y);
            wire.lineTo(b);
            scene->addPath(wire, QPen(QColor("#a67b38"), 1.5, Qt::DashLine));
            auto* tag = scene->addSimpleText("#" + QString::number(t.number));
            tag->setBrush(QColor("#83612f"));
            tag->setPos((a.x() + b.x()) / 2, y);
        }
    for (const auto& s : rows) {
        auto* card = new QWidget;
        card->setFixedSize(236, 116);
        card->setStyleSheet(s.id == sid
                                ? "QWidget#mapCard{background:#e6f1e4;border:2px solid #44825a;border-radius:9px;}"
                                : "QWidget#mapCard{background:#fffefa;border:1px solid #bbcfbd;border-radius:9px;}");
        card->setObjectName("mapCard");
        auto* c = new QVBoxLayout(card);
        c->setContentsMargins(12, 8, 12, 8);
        c->addWidget(new QLabel(s.parentSessionId.isEmpty() ? QStringLiteral("协调会话") : QStringLiteral("子会话")));
        auto* open = new QPushButton(s.name);
        c->addWidget(open);
        const auto req = tickets_.Requests(project, s.id);
        QString info = s.responsibility;
        if (!req.isEmpty()) {
            const auto& t = req.last();
            const auto issue = blocker(t);
            info = "#" + QString::number(t.number) + " · " +
                   (issue.isEmpty() ? t.title + " · " + CollaborationPresentation::state(t.status) : issue + " · " + t.title);
            if (t.requesterId != s.id) info += QStringLiteral(" · 来自 ") + names.value(t.requesterId);
        }
        auto* brief = new QLabel;
        brief->setTextFormat(Qt::PlainText);
        brief->setText(brief->fontMetrics().elidedText(info, Qt::ElideRight, 204));
        brief->setToolTip(QStringLiteral("<qt>%1</qt>").arg(esc(info)));
        c->addWidget(brief);
        connect(open, &QPushButton::clicked, this, [this, project, id = s.id] {
            QTimer::singleShot(0, this, [this, project, id] {
                if (navigate) navigate(project, id, 0);
            });
        });
        scene->addWidget(card)->setPos(points.value(s.id));
    }
    if (rows.isEmpty()) scene->addText(QStringLiteral("新建项目后可查看会话关系。"));
    scene->setSceneRect(scene->itemsBoundingRect().adjusted(-24, -20, 24, 20));
}
