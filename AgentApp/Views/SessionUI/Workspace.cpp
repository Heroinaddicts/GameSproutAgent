#include "Workspace.h"
#include "Widgets.h"
#include "Transcript.h"
#include "RequestPanel.h"
#include "ModelSettingsDialog.h"
#include "ReaAnalysisDialog.h"
#include "IModelSettings.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include "IToolRunModule.h"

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
    connect(refreshThreads_,&QPushButton::clicked,this,[this] { sessions_.Refresh(); });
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
    sessionSubscription_ = sessions_.Subscribe([this] { schedule(); });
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
    sidebar_->setVisible(visible);
    toggleSidebar_->setChecked(visible);
}

void Workspace::render() {
    const auto state = sessions_.Snapshot();
    const bool creating = state.value("creatingThread").toBool();
    const bool projectReady = projects_.ProjectsReady();
    const bool navigate = projectReady && !creating && !projectPending_;
    if (navigation_->isEnabled() != navigate) projectsChanged_ = true;
    navigation_->setEnabled(navigate);
    refreshThreads_->setEnabled(navigate);
    reconnect_->setEnabled(!creating && !projectPending_);
    const auto project = projects_.ActiveProjectId();
    const bool aligned = state.value("projectId").toString() == project;
    const auto thread = aligned ? state.value("threadId").toString() : QString{};
    const bool switched = projectId_ != project || threadId_ != thread;
    if (switched) {
        if (preview_) preview_->reject();
        if (historyDialog_ && projectId_ != project) historyDialog_->reject();
        if (!projectId_.isEmpty() && !threadId_.isEmpty()) {
            auto& prior = drafts_[{projectId_,threadId_}];
            prior.text = input_->toPlainText();
            prior.position = input_->textCursor().position();
        }
        projectId_ = project;
        threadId_ = thread;
        const QSignalBlocker lock(input_);
        const auto draft = drafts_.value({projectId_,threadId_});
        input_->setPlainText(draft.text);
        auto cursor = input_->textCursor();
        cursor.setPosition(qBound(0,draft.position,int(draft.text.size())));
        input_->setTextCursor(cursor);
        if (compact_ && !thread.isEmpty()) navigation_->hide();
    }
    const auto threads = aligned ? state.value("threads").toArray() : QJsonArray{};
    QSet<QString> waiting;
    for (const auto& request : state.value("requests").toArray())
        waiting.insert(request.toObject().value("params").toObject().value("threadId").toString());
    QJsonObject selected;
    bool changed = projectsChanged_ || switched || threads.size() != threads_.size() || waiting != waiting_;
    for (qsizetype i=0; i<threads.size(); ++i) {
        const auto row = threads.at(i).toObject();
        if (row.value("id") == thread) selected = row;
        if (changed || row == threads_.at(i)) continue;
        const auto old = threads_.at(i).toObject();
        for (const auto* key : {"id","parentThreadId","title","isSubAgent","status","operationPending","canAcceptDirectInput"})
            if (old.value(key) != row.value(key)) { changed = true; break; }
    }
    threads_ = threads;
    if (changed) {
        projectsChanged_ = false;
        waiting_ = waiting;
        updateTree(threads,creating);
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

    const bool ready = state.value("ready").toBool();
    const bool busy = aligned && state.value("busy").toBool();
    const bool hasThread = aligned && !thread.isEmpty();
    updateActivities(selected,busy,ready);
    const bool available = navigate && ready && hasThread && !subAgent_ && !selected.value("operationPending").toBool();
    renameThread_->setEnabled(available && selected.value("canRename").toBool());
    deleteThread_->setEnabled(available && selected.value("canDelete").toBool());
    deleteThread_->setToolTip(deleteThread_->isEnabled() ? QStringLiteral("删除当前会话…")
        : QStringLiteral("请先处理在途任务或审批，再选择可删除的会话。"));
    archive_->setEnabled(deleteThread_->isEnabled());
    fork_->setEnabled(deleteThread_->isEnabled() && state.value("canSend").toBool());
    compactThread_->setEnabled(fork_->isEnabled());
    const auto messages = aligned ? state.value("messages").toArray() : QJsonArray{};
    const auto error = state.value("error").toString();
    const auto profile = state.value("profileId").toString();
    if (modelsChanged_ || switched || profile != profileId_) {
        modelsChanged_ = false;
        profileId_ = profile;
        updateModels(profileId_);
    }
    mode_ = state.value("permission").toString();
    {
        const QSignalBlocker lock(permission_);
        permission_->setCurrentIndex(permission_->findData(mode_));
    }
    const auto skills = aligned ? state.value("skills").toArray() : QJsonArray{};
    if (switched || skills != skills_) updateSkills(skills);
    updateQueue(hasThread ? state.value("queued").toArray() : QJsonArray{},switched);
    auto& draft = drafts_[{projectId_,threadId_}];
    if (hasThread && draft.receiptBeforeSend >= 0) {
        const auto receipt = state.value("inputReceipt").toInteger();
        if (receipt > draft.receiptBeforeSend && draft.revision == draft.sentRevision) {
            const QSignalBlocker textLock(input_), skillLock(skill_);
            input_->clear();
            skill_->setCurrentIndex(0);
            skill_->setToolTip(skill_->currentData(Qt::ToolTipRole).toString());
            draft.text.clear();
            draft.skillPath.clear();
            draft.skillName.clear();
            draft.position = 0;
            draft.receiptBeforeSend = -1;
        } else if (receipt != draft.receiptBeforeSend || !ready || state.value("canSend").toBool() ||
                   state.value("canSteer").toBool() || state.value("canQueue").toBool()) {
            draft.receiptBeforeSend = -1;
        }
    }
    if (switched || projected_ != messages) {
        projected_ = messages;
        conversationRows_ = {};
        summaryRows_ = {};
        for (const auto& entry : messages) {
            if (entry.toObject().value("role") == "reasoning") summaryRows_.append(entry);
            else conversationRows_.append(entry);
        }
    }
    history_->display(conversationRows_,switched,busy);
    thinking_->display(summaryRows_,switched,false);
    requests_->display(aligned ? state : QJsonObject{});
    earlier_->setVisible(hasThread && state.value("hasMore").toBool());
    latest_->setVisible(!history_->Following());
    usage_->setText(aligned ? usageText(state.value("usage").toObject()) : QString{});
    usage_->setVisible(!usage_->text().isEmpty());

    connection_->setText(ready ? QStringLiteral("●  Codex 已连接") : QStringLiteral("○  Codex 未连接"));
    AgentModelProfile resolved;
    QString modelError;
    const auto selectedProfile = model_->currentData().toString();
    const bool usable = selectedProfile.isEmpty() || models_.ResolveModelProfile(selectedProfile,resolved,modelError);
    create_->setEnabled(navigate && aligned && ready && !project.isEmpty() && usable);
    create_->setToolTip(modelError);
    rename_->setEnabled(navigate && !project.isEmpty());
    remove_->setEnabled(canRemoveProject(state));
    remove_->setToolTip(!project.isEmpty() && !remove_->isEnabled()
        ? QStringLiteral("请等会话列表和 Agent 状态核对完毕，并先处理进行中的任务或审批。")
        : QStringLiteral("删除项目记录，保留本地目录和原生会话历史。"));
    const bool editable = hasThread && !readOnly_ && !projectPending_;
    const bool selectable = navigate && aligned && !project.isEmpty() && !busy && !subAgent_;
    model_->setEnabled(selectable && model_->count() > 0);
    permission_->setEnabled(selectable && (!hasThread || state.value("canSend").toBool()));
    skill_->setEnabled(editable && skill_->count() > 1);
    input_->setReadOnly(!editable);
    input_->setPlaceholderText(readOnly_ ? QStringLiteral("此会话仅供查看") :
        !hasThread ? QStringLiteral("先选择或新建会话") : busy ? QStringLiteral("发送后排队，当前回合结束后自动开始 · Ctrl + Enter 发送")
        : QStringLiteral("给 Codex 发消息     Ctrl + Enter 发送"));
    queueInput_ = busy;
    canSend_ = editable && state.value(busy ? "canQueue" : "canSend").toBool();
    send_->setToolTip(busy ? QStringLiteral("发送到当前会话的待发队列（Ctrl + Enter）") :
                             QStringLiteral("发送消息（Ctrl + Enter）"));
    canSteer_ = editable && state.value("canSteer").toBool();
    recover_->setVisible(hasThread && !draft.steerError.isEmpty());
    recover_->setText(draft.recovery.isEmpty() ? QStringLiteral("引导详情") : QStringLiteral("取回消息…"));
    recover_->setToolTip(draft.steerError.toHtmlEscaped());
    updateQueueActions();
    plan_->setVisible(hasThread && !subAgent_);
    plan_->setEnabled(canSend_ && !busy);
    plan_->setChecked(state.value("planMode").toBool());
    removeQueued_->setEnabled(aligned && !projectPending_ && state.value("canRemoveQueued").toBool() &&
                              !queue_->currentData().toString().isEmpty());
    updateInputActions();
    stop_->setVisible(editable && busy);
    stop_->setEnabled(ready && busy && editable);
    rea_->setEnabled(!project.isEmpty() && !readOnly_);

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
        else if (!hasThread) status = QStringLiteral("选择左侧会话查看历史，或右键点击项目新建会话。");
        else if (!requests_->isHidden()) status = QStringLiteral("等待你的决定");
        else if (subAgent_) status = busy ? QStringLiteral("Agent 正在运行 · 仅供查看") : QStringLiteral("Agent · 只读会话");
        else if (readOnly_) status = QStringLiteral("会话未开放输入，请核对模型配置和连接状态。");
        else if (busy) status = QStringLiteral("正在处理 · 新消息将自动排队");
        else if (!canSend_) status = QStringLiteral("正在同步会话…");
        else if (mode_ == "danger-full-access") status = QStringLiteral("完全访问 · 执行操作时不再请求审批");
        else status = QStringLiteral("就绪");
    }
    if (hasThread && !draft.steerError.isEmpty())
        status = draft.recovery.isEmpty() ? QStringLiteral("引导未完成，请核对队列") : QStringLiteral("引导未确认，请核对会话后取回消息");
    status_->setText(status);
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
    if (!current(sessions_.Snapshot()) || !projects_.CheckProjectRoot(projectId_,project,error)) {
        status_->setText(error.isEmpty() ? QStringLiteral("请重新选择项目。") : error);
        return;
    }
    auto* dialog = new ReaAnalysisDialog(project,&tools_,this);
    preview_ = dialog;
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    auto* insert = dialog->findChild<QPushButton*>("reaInsertButton");
    if (insert) insert->setEnabled(!threadId_.isEmpty() && !readOnly_);
    connect(dialog,&QDialog::accepted,this,[this,dialog,thread=threadId_] {
        if (threadId_ != thread || dialog->projectId() != projectId_ || input_->isReadOnly() ||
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
