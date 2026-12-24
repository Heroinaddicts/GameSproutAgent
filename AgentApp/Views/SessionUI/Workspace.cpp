#include "Workspace.h"
#include "SessionTools.h"
#include "Widgets.h"
#include "Transcript.h"
#include "RequestPanel.h"
#include "ModelSettingsDialog.h"
#include "ReaAnalysisDialog.h"
#include "IModelSettings.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include "IToolRunModule.h"
#include "../../Modules/Shared/NativePermissions.h"

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QResizeEvent>
#include <QSignalBlocker>
#include <QSplitter>
#include <QTimer>
#include <QTreeWidget>
#include <QVBoxLayout>

using namespace UiParts;

namespace {
QString mcpStateLabel(const QString& status) {
    if (status == "ready") return QStringLiteral("已就绪");
    if (status == "starting") return QStringLiteral("核对中");
    if (status == "failed") return QStringLiteral("不可用");
    if (status == "cancelled") return QStringLiteral("已取消");
    if (status == "disconnected") return QStringLiteral("已断开");
    if (status == "unregistered") return QStringLiteral("未注册");
    return QStringLiteral("未核对");
}

QString usageText(const QJsonObject& usage) {
    const auto total = usage.value("total").toObject();
    const auto last = usage.value("last").toObject();
    QStringList parts;
    const auto tokens = total.value("totalTokens").toInteger(-1);
    const auto input = total.value("inputTokens").toInteger(-1);
    const auto output = total.value("outputTokens").toInteger(-1);
    if (tokens >= 0) parts << QStringLiteral("累计 %1 tokens").arg(tokens);
    if (input >= 0) parts << QStringLiteral("输入 %1").arg(input);
    if (output >= 0) parts << QStringLiteral("输出 %1").arg(output);
    const auto window = usage.value("modelContextWindow").toInteger(-1);
    const auto recent = last.value("totalTokens").toInteger(-1);
    if (recent >= 0) parts << QStringLiteral("上次 %1").arg(recent);
    if (window > 0) parts << QStringLiteral("上下文窗口 %1").arg(window);
    return parts.join(QStringLiteral("  ·  "));
}
}

Workspace::Workspace(IProjectModule& projects, ISessionModule& sessions, IToolRunModule& tools, IModelSettings& models)
    : projects_(projects), sessions_(sessions), tools_(tools), models_(models) {
    setAttribute(Qt::WA_StyledBackground);
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0,0,0,0);
    layout->setSpacing(0);
    auto* bar = new QWidget;
    bar->setObjectName("workbar");
    bar->setAttribute(Qt::WA_StyledBackground);
    auto* top = new QHBoxLayout(bar);
    top->setContentsMargins(15,8,15,8);
    top->setSpacing(8);
    auto* logo = new QLabel;
    logo->setPixmap(QIcon(":/workbench/sprout.svg").pixmap(29,29));
    top->addWidget(logo);
    brand_ = label("brandName","GameSprout Agent");
    top->addWidget(brand_);
    auto* toggle = button("toggleNavigation", QStringLiteral("项目导航"));
    top->addWidget(toggle);
    toggleSidebar_ = button("toggleAgentSidebar",QStringLiteral("活动与思考"));
    toggleSidebar_->setCheckable(true);
    toggleSidebar_->setChecked(true);
    toggleSidebar_->setToolTip(QStringLiteral("显示或隐藏当前会话的活动及公开思考摘要"));
    top->addWidget(toggleSidebar_);
    connection_ = label("connectionStatus");
    connection_->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
    connection_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    top->addWidget(connection_,1);
    reconnect_ = button("reconnectButton", QStringLiteral("重新连接"));
    refreshThreads_ = button("refreshThreadsButton", QStringLiteral("刷新"));
    auto* settings = button("workbenchSettings", QStringLiteral("模型服务"));
    for (auto* b : {refreshThreads_,reconnect_,settings}) top->addWidget(b);
    layout->addWidget(bar);

    refresh_ = new QTimer(this);
    refresh_->setSingleShot(true);
    refresh_->setInterval(16);
    connect(refresh_, &QTimer::timeout, this, &Workspace::render);
    split_ = new QSplitter(Qt::Horizontal);
    split_->setObjectName("workspaceSplit");
    split_->setChildrenCollapsible(false);
    split_->setHandleWidth(3);
    layout->addWidget(split_,1);
    buildNavigation();
    buildConversation();
    buildSidebar();
    split_->setStretchFactor(0,0);
    split_->setStretchFactor(1,1);
    split_->setStretchFactor(2,0);
    split_->setSizes({260,850,344});
    connect(toggleSidebar_,&QPushButton::clicked,this,&Workspace::showSidebar);
    connect(toggle,&QPushButton::clicked,this,[this] {
        const bool show = navigation_->isHidden();
        if (narrow_ && show) showSidebar(false);
        navigation_->setVisible(show);
    });
    connect(refreshThreads_,&QPushButton::clicked,this,[this] {
        if (canNavigate(sessions_.Snapshot())) sessions_.Refresh();
    });
    connect(reconnect_,&QPushButton::clicked,this,[this] {
        auto* box = new QMessageBox(QMessageBox::Warning,QStringLiteral("重新连接 Codex"),
            QStringLiteral("重新连接会断开所有项目的原生连接，可能中断其他正在运行的会话或Agent。"
                           "请确认任务状态后再继续。工作台不会自动重发输入。"),
            QMessageBox::Yes | QMessageBox::Cancel,this);
        box->setObjectName("confirmReconnect");
        box->setAttribute(Qt::WA_DeleteOnClose);
        box->setDefaultButton(QMessageBox::Cancel);
        box->button(QMessageBox::Yes)->setText(QStringLiteral("重新连接"));
        box->button(QMessageBox::Cancel)->setText(QStringLiteral("取消"));
        connect(box,&QDialog::finished,this,[this](int decision) {
            if (decision == QMessageBox::Yes) {
                sessions_.Reconnect();
                render();
            }
        });
        box->open();
    });
    connect(settings,&QPushButton::clicked,this,&Workspace::showModels);
}

bool Workspace::mount() {
    projectSubscription_ = projects_.Subscribe([this] { projectsChanged_ = true; schedule(); });
    sessionSubscription_ = sessions_.Subscribe([this] {
        queuePress_.check();
        requests_->recheck();
        schedule();
    });
    modelSubscription_ = models_.SubscribeModelSettings([this] { modelsChanged_ = true; schedule(); });
    render();
    return projectSubscription_ && sessionSubscription_ && modelSubscription_;
}

void Workspace::detach() {
    projectPending_ = false;
    refresh_->stop();
    if (projectSubscription_) projects_.Unsubscribe(projectSubscription_);
    if (sessionSubscription_) sessions_.Unsubscribe(sessionSubscription_);
    if (modelSubscription_) models_.UnsubscribeModelSettings(modelSubscription_);
    projectSubscription_ = sessionSubscription_ = modelSubscription_ = 0;
    if (preview_) preview_->reject();
    if (historyDialog_) historyDialog_->reject();
    if (sessionDialog_) sessionDialog_->reject();
}

void Workspace::schedule() {
    if (!refresh_->isActive()) refresh_->start();
}

bool Workspace::current(const QJsonObject& state) const {
    return projects_.ActiveProjectId() == projectId_ && state.value("projectId").toString() == projectId_
        && state.value("threadId").toString() == threadId_;
}

void Workspace::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    if (!brand_ || !sidebar_) return;
    brand_->setVisible(width() >= 900);
    const bool narrowSidebar = width() < 1100;
    if (narrowSidebar != narrow_) {
        narrow_ = narrowSidebar;
        showSidebar(!narrow_);
    }
    const bool narrow = width() < 710;
    if (narrow != compact_) {
        compact_ = narrow;
        navigation_->setVisible(!narrow);
    }
}

void Workspace::showSidebar(bool visible) {
    if (narrow_ && visible && !navigation_->isHidden()) {
        restoreNavigation_ = true;
        navigation_->hide();
    } else if ((!visible || !narrow_) && restoreNavigation_) {
        restoreNavigation_ = false;
        if (!compact_) navigation_->show();
    }
    thinking_->deferLayout(!visible);
    sidebar_->setVisible(visible);
    toggleSidebar_->setChecked(visible);
    split_->refresh();
}

bool Workspace::canNavigate(const QJsonObject& state) const {
    return projects_.ProjectsReady() && !projectPending_ && !state.value("creatingThread").toBool()
        && !state.value("permissionChanging").toBool();
}

QString Workspace::activityLabel(Activity activity,bool compact) {
    switch (activity) {
    case Activity::Approval: return compact ? QStringLiteral("待审批") : QStringLiteral("等待审批");
    case Activity::Input: return compact ? QStringLiteral("待回答") : QStringLiteral("等待你的回答");
    case Activity::Optional: return compact ? QStringLiteral("可回答") : QStringLiteral("有可选问题 · 不阻塞执行");
    case Activity::Authentication: return compact ? QStringLiteral("鉴权中") : QStringLiteral("正在恢复模型服务鉴权");
    case Activity::Reviewing: return compact ? QStringLiteral("审核中") : QStringLiteral("Codex 正在自动审核");
    case Activity::StrictReview: return compact ? QStringLiteral("严格审核") : QStringLiteral("当前回合要求严格审核");
    }
    return {};
}

void Workspace::discardEmptyDraft(const std::pair<QString,QString>& key) {
    if (key.first == projectId_ && key.second == threadId_) return;
    const auto it = drafts_.find(key);
    if (it != drafts_.end() && it->pending == Draft::Pending::None && !it->guiding &&
        it->text.isEmpty() && it->skillPath.isEmpty() && it->skillName.isEmpty() &&
        it->steerError.isEmpty() && it->sendError.isEmpty()) drafts_.erase(it);
}

void Workspace::updateMessages(const QJsonObject& state,bool switched,bool busy) {
    const auto revision = state.value("messagesRevision").toInteger(-1);
    const auto messages = state.value("messages").toArray();
    const bool changed = switched || revision < 0 || revision != messagesRevision_ || messages.size() != messageSlots_.size();
    if (!changed && busy == lastBusy_) return;
    bool reset = switched || messagesRevision_ < 0 || messages.size() < messageSlots_.size() ||
        (changed && state.value("messagesBaseRevision").toInteger(-1) != messagesRevision_);
    QList<ChatTranscript::Change> chat, summary;
    // Nonnegative entries index chat. A complemented index identifies a public
    // reasoning row, so an interleaved stream never shifts either projection.
    const auto append = [this](const QJsonValue& value,bool thinking) {
        auto& rows = thinking ? summaryRows_ : conversationRows_;
        messageSlots_.append(thinking ? ~rows.size() : rows.size());
        rows.append(value);
    };
    if (!reset && changed) {
        const auto appends = state.value("messageAppends").toObject();
        qsizetype previous = -1;
        for (const auto& position : state.value("messageChanges").toArray()) {
            const auto i = position.toInteger(-1);
            if (i <= previous || i > messageSlots_.size() || i >= messages.size()) { reset = true; break; }
            previous = i;
            const auto value = messages.at(i);
            const bool thinking = value.toObject().value("role") == "reasoning";
            QString fragment;
            if (i == messageSlots_.size()) append(value,thinking);
            else {
                const auto slot = messageSlots_.at(i);
                if ((slot < 0) != thinking) { reset = true; break; }
                fragment = appends.value(QString::number(i)).toString();
                if (thinking) summaryRows_.replace(~slot,value);
                else conversationRows_.replace(slot,value);
            }
            const auto slot = messageSlots_.at(i);
            (thinking ? summary : chat).append(ChatTranscript::Change{thinking ? ~slot : slot,std::move(fragment)});
        }
        if (messageSlots_.size() != messages.size() || (chat.isEmpty() && summary.isEmpty())) reset = true;
    }
    if (reset) {
        messageSlots_.clear();
        messageSlots_.reserve(messages.size());
        summaryRows_ = {};
        conversationRows_ = {};
        for (const auto& value : messages) append(value,value.toObject().value("role") == "reasoning");
    }
    if (reset || !chat.isEmpty() || lastBusy_ != busy)
        history_->display(conversationRows_,switched,busy,reset ? nullptr : &chat);
    if (reset || !summary.isEmpty())
        thinking_->display(summaryRows_,switched,false,reset ? nullptr : &summary);
    lastBusy_ = busy;
    messagesRevision_ = revision;
}

QJsonObject Workspace::threadRow(const QString& id) const {
    const auto index = threadIndices_.value(id,-1);
    return index < 0 ? QJsonObject{} : threads_.at(index).toObject();
}

void Workspace::updateNavigation(const QJsonObject& state,bool aligned,bool switched) {
    const auto revision = aligned ? state.value("threadsRevision").toInteger(-1) : -1;
    const auto requests = aligned ? state.value("requests").toArray() : QJsonArray{};
    if (revision >= 0 && revision == threadsRevision_ && !switched && !projectsChanged_ &&
        requestRows_ == requests) return;
    const auto threads = aligned ? state.value("threads").toArray() : QJsonArray{};
    requestRows_ = requests;
    threadsRevision_ = revision;
    QHash<QString,Activity> waiting;
    for (const auto& value : requests) {
        const auto request = value.toObject();
        const auto id = request.value("params").toObject().value("threadId").toString();
        if (id.isEmpty()) continue;
        const auto method = request.value("method").toString();
        if (request.value("isBlocking") == false) {
            if (!waiting.contains(id)) waiting.insert(id,Activity::Optional);
        } else if (method == "item/tool/requestUserInput" || method == "mcpServer/elicitation/request")
            waiting.insert(id,Activity::Input);
        else waiting.insert(id,Activity::Approval);
    }
    for (const auto& value : threads) {
        const auto row = value.toObject();
        const auto id = row["id"].toString();
        if (waiting.contains(id) && waiting.value(id) != Activity::Optional) continue;
        if (row["authRecovery"].toBool()) waiting.insert(id,Activity::Authentication);
        else if (row["autoReview"].toBool()) waiting.insert(id,Activity::Reviewing);
        else if (row["waitingOnUserInput"].toBool() && !waiting.contains(id)) waiting.insert(id,Activity::Input);
        else if (row["waitingOnApproval"].toBool()) waiting.insert(id,Activity::Approval);
        else if (row["strictReview"].toBool()) waiting.insert(id,Activity::StrictReview);
    }
    bool changed = projectsChanged_ || switched || threads.size() != threads_.size() || waiting != waiting_;
    bool reordered = threads.size() != threads_.size();
    for (qsizetype i=0; !reordered && i<threads.size(); ++i) {
        const auto row = threads.at(i).toObject();
        const auto old = threads_.at(i).toObject();
        if (row == old) continue;
        if (old["id"] != row["id"]) reordered = true;
        if (!changed) for (const auto* key : {"parentThreadId","title","isSubAgent","status","operationPending","canAcceptDirectInput","unread"})
            if (old.value(key) != row.value(key)) { changed = true; break; }
    }
    if (reordered) {
        threadIndices_.clear();
        for (qsizetype i=0; i<threads.size(); ++i)
            threadIndices_.insert(threads.at(i).toObject().value("id").toString(),i);
    }
    threads_ = threads;
    if (changed || reordered) {
        projectsChanged_ = false;
        waiting_ = std::move(waiting);
        updateTree(state.value("creatingThread").toBool());
        const auto thread = threadId_;
        const auto project = projectId_;
        const auto selected = threadRow(thread);
        selectedTitle_ = selected.value("title").toString().simplified();
        subAgent_ = selected.value("isSubAgent").toBool();
        readOnly_ = !thread.isEmpty() && (subAgent_ || !selected.value("canAcceptDirectInput").toBool());
        if (selectedTitle_ == thread) selectedTitle_.clear();
        if (selectedTitle_.isEmpty()) {
            selectedTitle_ = project.isEmpty() ? QStringLiteral("欢迎使用 GameSprout Agent") :
                             thread.isEmpty() ? QStringLiteral("选择或新建会话") : QStringLiteral("新会话");
        }
        title_->setText(selectedTitle_);
        title_->setToolTip(selectedTitle_.toHtmlEscaped());
    }
}

void Workspace::render() {
    const auto state = sessions_.Snapshot();
    const bool creating = state.value("creatingThread").toBool();
    const bool projectReady = projects_.ProjectsReady();
    const bool navigate = canNavigate(state);
    if (navigation_->isEnabled() != navigate) projectsChanged_ = true;
    navigation_->setEnabled(navigate);
    refreshThreads_->setEnabled(navigate);
    reconnect_->setEnabled(!creating && !projectPending_);
    const auto project = projects_.ActiveProjectId();
    const bool aligned = state.value("projectId").toString() == project;
    const bool unavailable = aligned && state.value("rootUnavailable").toBool();
    if (unavailable) {
        if (preview_) preview_->reject();
        if (historyDialog_) historyDialog_->reject();
    }
    const auto thread = aligned ? state.value("threadId").toString() : QString{};
    const bool switched = projectId_ != project || threadId_ != thread;
    // dialogCurrent rejects replies while a project update is pending, even on rename.
    if (sessionDialog_ && (switched || unavailable || projectPending_ || !state.value("ready").toBool()))
        sessionDialog_->reject();
    if (switched) {
        const auto previous = std::pair{projectId_,threadId_};
        if (preview_) preview_->reject();
        if (historyDialog_ && projectId_ != project) historyDialog_->reject();
        if (!projectId_.isEmpty() && !threadId_.isEmpty()) {
            auto& prior = drafts_[{projectId_,threadId_}];
            prior.text = input_->toPlainText();
            prior.position = input_->textCursor().position();
        }
        projectId_ = project;
        threadId_ = thread;
        discardEmptyDraft(previous);
        const QSignalBlocker lock(input_);
        const auto draft = drafts_.value({projectId_,threadId_});
        input_->setPlainText(draft.text);
        auto cursor = input_->textCursor();
        cursor.setPosition(qBound(0,draft.position,int(draft.text.size())));
        input_->setTextCursor(cursor);
        if (compact_ && !thread.isEmpty()) navigation_->hide();
    }
    updateNavigation(state,aligned,switched);
    const auto selected = threadRow(thread);
    // An intermediate listing (or a lost root) cannot establish absence.
    // Prune folded entries only after the host has verified the entire tree.
    if (aligned && !unavailable && state.value("canRemoveProject").toBool()) {
        const auto folded = collapsedThreads_.find(project);
        if (folded != collapsedThreads_.end()) {
            folded->removeIf([this](const QString& id) { return !threadIndices_.contains(id); });
            if (folded->isEmpty()) collapsedThreads_.erase(folded);
        }
    }
    const bool ready = state.value("ready").toBool();
    const bool busy = aligned && state.value("busy").toBool();
    const bool hasThread = aligned && !thread.isEmpty();
    const auto recovery = hasThread ? state.value("steerRecovery").toObject() : QJsonObject{};
    const auto issue = hasThread ? state.value("recoveryIssue").toObject() : QJsonObject{};
    reviewIssue_->setVisible(!issue.isEmpty());
    reviewIssue_->setEnabled(ready && !unavailable && !projectPending_);
    if (sessionDialog_ && sessionDialog_->property("issueToken").isValid() &&
        sessionDialog_->property("issueToken").toString() != issue.value("token").toString())
        sessionDialog_->reject();
    if (recoveryDialog_ && (switched || recovery != reviewedRecovery_)) recoveryDialog_->reject();
    const auto mcp = state.value("mcpStatus").toObject();
    const bool matched = hasThread && mcp.value("threadId") == thread;
    const auto mcpState = !ready ? QStringLiteral("disconnected") :
                          matched ? mcp.value("status").toString() : QString{};
    const auto labelText = QStringLiteral("REA MCP ") + (hasThread ? mcpStateLabel(mcpState) : QStringLiteral("未选会话"));
    QString detail = QStringLiteral("会话通过 Codex 的 REA MCP 服务使用分析和指南工具。"
                                    "本地预览无需模型或已加载的会话。");
    if (matched && ready) {
        const auto message = mcp.value("message").toString();
        if (!message.isEmpty()) detail += "\n" + message;
        if (mcpState == "ready")
            for (const auto& tool : mcp.value("tools").toArray()) detail += "\n" + tool.toString();
        for (const auto& entry : mcp.value("servers").toArray()) {
            const auto peer = entry.toObject();
            const auto name = peer.value("name").toString();
            if (name.isEmpty() || name == "rea") continue;
            const auto peerState = peer.value("status").toString();
            detail += QStringLiteral("\n\n%1 MCP %2").arg(name, mcpStateLabel(peerState));
            if (peerState == "ready")
                for (const auto& tool : peer.value("tools").toArray()) detail += "\n" + tool.toString();
        }
    }
    if (hasThread && (mcpState == "failed" || mcpState == "disconnected" || mcpState == "cancelled"))
        detail += QStringLiteral("\n请先核对其他会话的运行情况，再用“重新连接”恢复服务。原调用不会自动重发。");
    if (labelText != mcpStatus_->text() || detail != mcpStatus_->accessibleDescription()) {
        mcpStatus_->setText(labelText);
        mcpStatus_->setAccessibleDescription(detail);
        mcpStatus_->setToolTip(detail.toHtmlEscaped());
        rea_->setToolTip((labelText + "\n" + detail).toHtmlEscaped());
        if (preview_) preview_->setMcpStatus(labelText, detail);
    }
    mcpStatus_->setVisible(hasThread);
    updateActivities(selected,busy,ready);
    auto target = selected;
    if (threadPopup_) {
        target = threadRow(menuTarget_);
        if (menuProject_ != project || target.value("title").toString().simplified() != menuTitle_) target = {};
    }
    const bool available = !unavailable && navigate && ready && !target.isEmpty() &&
        !target.value("isSubAgent").toBool() && !target.value("operationPending").toBool();
    renameThread_->setEnabled(available && target.value("canRename").toBool());
    deleteThread_->setEnabled(available && target.value("canDelete").toBool());
    deleteThread_->setToolTip(deleteThread_->isEnabled() ? QStringLiteral("删除所选会话…")
        : QStringLiteral("请先处理在途任务或审批，再选择可删除的会话。"));
    archive_->setEnabled(available && target.value("canArchive").toBool());
    fork_->setEnabled(available && target.value("canFork").toBool());
    compactThread_->setEnabled(available && target.value("canCompact").toBool());
    markRead_->setEnabled(available && target.value("canSetRead").toBool() &&
        target.value("readRevision") == menuReadRevision_ && !menuReadRevision_.isEmpty() &&
        target.value("unread").toBool() == menuUnread_);
    terminals_->setEnabled(available && target.value("id") == thread);
    terminals_->setToolTip(terminals_->isEnabled() ? QStringLiteral("查看当前会话的后台终端") :
                                                    QStringLiteral("请先打开此会话。"));
    const auto error = state.value("error").toString();
    const auto profile = state.value("profileId").toString();
    if (modelsChanged_ || switched || profile != profileId_) {
        modelsChanged_ = false;
        profileId_ = profile;
        updateModels(profileId_);
    }
    // An existing thread's requested sandbox is not its effective permission.
    // Only an empty workspace can show the choice for a future thread.
    const bool checkingPermission = creating || state.value("permissionPending").toBool();
    const bool showPermission = aligned && !unavailable && ready && projectReady && !project.isEmpty() &&
        !subAgent_ && !checkingPermission && (!hasThread || state.value("permissionConfirmed").toBool());
    mode_ = showPermission ? state.value("permission").toString() : QString{};
    const auto reviewer = state.value("approvalsReviewer").toString();
    reviewer_->setVisible(hasThread && showPermission && mode_ != "danger-full-access");
    const auto sandbox = state["effectiveSandbox"].toObject();
    const bool custom = NativePermissions::isCustom(mode_);
    QString policy = reviewer == "user" ? QStringLiteral("由你审批") :
                     reviewer == "auto_review" ? QStringLiteral("自动审核") : QStringLiteral("审核人未确认");
    if (custom && hasThread) policy += !sandbox["networkAccess"].isBool() ? QStringLiteral(" · 网络未核实") :
        sandbox["networkAccess"].toBool() ? QStringLiteral(" · 可联网") : QStringLiteral(" · 禁止联网");
    reviewer_->setText(policy);
    reviewer_->setToolTip(policy);
    {
        const QSignalBlocker lock(permission_);
        if (permission_->count() > 3 && permission_->itemData(3) != mode_) permission_->removeItem(3);
        if (custom && permission_->findData(mode_) < 0) {
            permission_->addItem(mode_.mid(8),mode_);
            permission_->setItemData(permission_->count()-1,
                QStringLiteral("原生权限配置 · %1").arg(mode_.mid(8)).toHtmlEscaped(),Qt::ToolTipRole);
        }
        const auto placeholder = subAgent_ ? QStringLiteral("仅供查看") :
            !aligned || checkingPermission ? QStringLiteral("权限核对中") :
            hasThread ? QStringLiteral("权限未确认") : QStringLiteral("会话权限");
        permission_->setPlaceholderText(placeholder);
        permission_->setCurrentIndex(permission_->findData(mode_));
        permission_->setToolTip(permission_->currentIndex() < 0 ? placeholder :
            permission_->currentData(Qt::ToolTipRole).toString());
    }
    const auto skills = aligned && !unavailable ? state.value("skills").toArray() : QJsonArray{};
    const auto warning = aligned ? state.value("skillWarning").toString() : QString{};
    if (switched || skills != skills_ || skillWarning_ != warning) {
        skillWarning_ = warning;
        updateSkills(skills);
    }
    queueTurn_ = state.value("activeTurnId").toString();
    queueFingerprint_ = state.value("queueFingerprint").toString();
    updateQueue(hasThread ? state.value("queued").toArray() : QJsonArray{},switched);
    auto& draft = drafts_[{projectId_,threadId_}];
    const bool submitting = draft.pending != Draft::Pending::None;
    updateMessages(aligned ? state : QJsonObject{},switched,busy);
    requests_->display(aligned ? state : QJsonObject{});
    earlier_->setVisible(hasThread && state.value("hasMore").toBool());
    latest_->setVisible(!history_->Following());
    usage_->setText(aligned ? usageText(state.value("usage").toObject()) : QString{});
    usage_->setVisible(!usage_->text().isEmpty());
    const auto reroute = state.value("modelReroute").toObject();
    const auto actual = reroute.value("toModel").toString();
    const bool routed = hasThread && reroute.value("threadId") == thread && !actual.isEmpty() &&
        (!busy || reroute.value("turnId") == state.value("activeTurnId"));
    reroute_->setVisible(routed);
    reroute_->setText(routed ? QStringLiteral("实际模型 · ") + actual : QString{});
    reroute_->setToolTip(routed ? QStringLiteral("Codex 已调整该回合使用的模型\n%1 → %2")
        .arg(reroute.value("fromModel").toString(),actual).toHtmlEscaped() : QString{});

    connection_->setText(ready ? QStringLiteral("●  Codex 已连接") : QStringLiteral("○  Codex 未连接"));
    AgentModelProfile resolved;
    QString modelError;
    const auto selectedProfile = model_->currentData().toString();
    const bool usable = model_->currentIndex() < 0 || models_.ResolveModelProfile(selectedProfile,resolved,modelError);
    const bool projectActions = navigate && aligned && !unavailable && !project.isEmpty();
    create_->setEnabled(projectActions && ready && !checkingPermission && usable);
    create_->setToolTip(modelError);
    rename_->setEnabled(projectActions);
    searchHistory_->setEnabled(projectActions && state.value("canSearch").toBool());
    archivedThreads_->setEnabled(projectActions && state.value("canListArchived").toBool());
    manageSkills_->setEnabled(projectActions && ready);
    permissions_->setEnabled(projectActions && ready);
    remove_->setEnabled(canRemoveProject(state));
    remove_->setToolTip(!project.isEmpty() && !remove_->isEnabled()
        ? QStringLiteral("请等会话列表和 Agent 状态核对完毕，并先处理进行中的任务或审批。")
        : QStringLiteral("删除项目记录，保留本地目录和原生会话历史。"));
    sessionTools_->setVisible(aligned && !project.isEmpty() && !subAgent_);
    sessionTools_->setEnabled(projectActions && ready && !creating);
    const auto goal = state.value("goal").toObject();
    const bool activeGoal = hasThread && ready && state.value("goalKnown").toBool() &&
        goal.value("threadId") == thread && goal.value("status") == "active";
    const auto toolsTip = !ready ? QStringLiteral("连接已断开，目标和 Hooks 状态未知。") :
        QStringLiteral("管理会话目标、只读消息板与 Hooks");
    if (sessionTools_->toolTip() != toolsTip) sessionTools_->setToolTip(toolsTip);
    const auto stopTip = activeGoal ? QStringLiteral("中断当前回合，并请求暂停活动目标。") :
                                      QStringLiteral("请求中断当前回合。");
    if (stop_->toolTip() != stopTip) stop_->setToolTip(stopTip);
    if (toolsPanel_ && toolsPanel_->isVisible() && !switched && ready) toolsPanel_->display(state);
    const bool editable = hasThread && !unavailable && !readOnly_ && !projectPending_;
    const bool selectable = projectActions && !busy && !subAgent_ && !checkingPermission;
    const bool changeSettings = hasThread && state.value("canChangeSettings").toBool();
    model_->setEnabled(selectable && model_->count() > 0);
    permission_->setEnabled(selectable && permission_->currentIndex() >= 0 && (!hasThread || changeSettings));
    skill_->setEnabled(editable && skill_->count() > 1);
    input_->setReadOnly(!editable);
    input_->setPlaceholderText(readOnly_ ? QStringLiteral("此会话仅供查看") :
        !hasThread ? QStringLiteral("先选择或新建会话") : busy ? QStringLiteral("发送后排队，当前回合结束后自动开始 · Ctrl + Enter 发送")
        : QStringLiteral("给 Codex 发消息     Ctrl + Enter 发送"));
    canSend_ = editable && showPermission && !submitting && state.value("canSend").toBool();
    send_->setToolTip(busy ? QStringLiteral("发送到当前会话的待发队列（Ctrl + Enter）") :
                             QStringLiteral("发送消息（Ctrl + Enter）"));
    canSteer_ = editable && showPermission && !submitting && state.value("canSteer").toBool();
    recover_->setVisible(hasThread && issue.isEmpty() && (!recovery.isEmpty() || !draft.steerError.isEmpty()));
    recover_->setText(recovery.isEmpty() ? QStringLiteral("引导详情") : QStringLiteral("取回消息…"));
    recover_->setToolTip((recovery.isEmpty() ? draft.steerError : recovery.value("reason").toString()).toHtmlEscaped());
    steerNow_->setVisible(editable && busy);
    steerTurn_ = editable && busy && showPermission && !submitting &&
                 recover_->isHidden() && state.value("canSteerNow").toBool()
        ? state.value("activeTurnId").toString() : QString{};
    canReorder_ = hasThread && state.value("canReorderQueued").toBool();
    updateQueueActions();
    const bool startable = editable && showPermission && !submitting && state.value("canStartQueued").toBool();
    startQueued_->setVisible(startable);
    startQueued_->setEnabled(startable);
    steer_->setVisible(!startable);
    plan_->setVisible(hasThread && !subAgent_);
    plan_->setEnabled(editable && showPermission && changeSettings);
    plan_->setChecked(state.value("planMode").toBool());
    removeQueued_->setEnabled(aligned && !projectPending_ && state.value("canRemoveQueued").toBool() &&
                              !queue_->currentData().toString().isEmpty());
    updateInputActions();
    stopTurn_ = editable && busy && ready ? state.value("activeTurnId").toString() : QString{};
    stop_->setVisible(editable && busy);
    stop_->setEnabled(!stopTurn_.isEmpty());
    // Local preview uses the verified project. Only draft insertion needs an editable thread.
    rea_->setEnabled(aligned && !project.isEmpty() && !unavailable && !subAgent_ && !projectPending_ && !creating);
    if (preview_) preview_->setDraftEnabled(editable);

    QString status = projects_.ProjectError();
    if (status.isEmpty()) status = error;
    if (status.isEmpty()) status = modelError;
    if (status.isEmpty() && !models_.ModelSettingsLoadError().isEmpty()) status = models_.ModelSettingsLoadError();
    if (status.isEmpty()) {
        if (projectPending_) status = QStringLiteral("正在更新原生项目…");
        else if (!projectReady) status = QStringLiteral("正在同步原生项目列表…");
        else if (creating) status = QStringLiteral("正在创建会话，请稍候再切换项目。");
        else if (project.isEmpty()) status = QStringLiteral("从左侧添加一个本地项目，再新建会话。");
        else if (model_->count() == 0) status = QStringLiteral("请先在右上角配置模型服务。");
        else if (!ready) status = QStringLiteral("正在连接 Codex…");
        else if (hasThread && waiting_.contains(thread)) status = activityLabel(waiting_.value(thread));
        else if (!requests_->isHidden()) status = QStringLiteral("等待你的决定");
        else if (subAgent_) status = busy ? QStringLiteral("Agent 正在运行 · 仅供查看") : QStringLiteral("Agent · 只读会话");
        else if (checkingPermission) status = QStringLiteral("正在与 Codex 核对会话权限…");
        else if (!hasThread) status = QStringLiteral("选择左侧会话查看历史，或右键点击项目新建会话。");
        else if (!state.value("resumeReason").toString().isEmpty()) status = state.value("resumeReason").toString();
        else if (!state.value("goalError").toString().isEmpty()) status = state.value("goalError").toString();
        else if (!showPermission) status = QStringLiteral("会话权限未确认，请检查模型设置和连接状态。");
        else if (readOnly_) status = QStringLiteral("会话未开放输入，请核对模型配置和连接状态。");
        else if (busy) status = QStringLiteral("正在处理 · 新消息将自动排队");
        else if (!canSend_) status = QStringLiteral("正在同步会话…");
        else if (mode_ == "danger-full-access") status = QStringLiteral("完全访问 · 执行操作时不再请求审批");
        else status = QStringLiteral("就绪");
    }
    if (hasThread && draft.pending == Draft::Pending::Send)
        status = QStringLiteral("正在等待 Codex 确认消息…");
    else if (hasThread && draft.pending == Draft::Pending::Steer)
        status = QStringLiteral("正在引导当前回合…");
    else if (hasThread && state.value("steerConfirming").toBool())
        status = QStringLiteral("引导已受理，等待原生消息回执");
    else if (recovery.value("state") == "submission")
        status = QStringLiteral("消息发送结果未确认，请核对会话和待发队列");
    else if (recovery.value("state") == "direct")
        status = QStringLiteral("请核对立即引导结果，未自动重发");
    else if (!recovery.isEmpty())
        status = recovery.value("state") == "withdrawn" ? QStringLiteral("已撤回，待核对引导结果")
                                                       : QStringLiteral("撤回未确认，请核对队列与会话");
    else if (hasThread && !draft.steerError.isEmpty())
        status = QStringLiteral("引导未完成，请核对队列");
    else if (hasThread && !draft.sendError.isEmpty())
        status = draft.sendError;
    else if (startable && error.isEmpty())
        status = QStringLiteral("待发消息已保留，可从队首启动");
    if (!issue.isEmpty()) status = issue.value("kind") == "scope" ?
        QStringLiteral("恢复记录归属异常，请人工核对。") : QStringLiteral("输入恢复记录损坏，请人工核对。");
    if (unavailable)
        status = QStringLiteral("项目目录不可用，仅可从工作台移除项目。") + error;
    else if (!warning.isEmpty() && error.isEmpty() && !submitting && recovery.isEmpty() && requests_->isHidden())
        status += QStringLiteral(" · 技能列表未就绪");
    status_->setText(status);
    if (!warning.isEmpty()) status += "\n" + warning;
    status_->setToolTip(status.toHtmlEscaped());
}

void Workspace::showModels() {
    auto* dialog = new ModelSettingsDialog(models_,this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->open();
}

void Workspace::showRea() {
    AgentProject project;
    QString error;
    if (!rea_->isEnabled() || (preview_ && preview_->isVisible())) return;
    if (!current(sessions_.Snapshot()) || !projects_.CheckProjectRoot(projectId_,project,error)) {
        status_->setText(error.isEmpty() ? QStringLiteral("请重新选择项目。") : error);
        return;
    }
    auto* dialog = new ReaAnalysisDialog(project,&tools_,this);
    dialog->setMcpStatus(mcpStatus_->text(),mcpStatus_->accessibleDescription());
    preview_ = dialog;
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setDraftEnabled(!threadId_.isEmpty() && !input_->isReadOnly());
    connect(dialog,&QDialog::accepted,this,[this,dialog,thread=threadId_] {
        if (preview_ != dialog || thread.isEmpty() || threadId_ != thread || dialog->projectId() != projectId_ ||
            projectPending_ || input_->isReadOnly() ||
            !current(sessions_.Snapshot())) return;
        auto cursor = input_->textCursor();
        cursor.movePosition(QTextCursor::End);
        if (cursor.position()) cursor.insertBlock();
        cursor.insertText(dialog->request());
        input_->setTextCursor(cursor);
        input_->setFocus();
    });
    dialog->open();
}
