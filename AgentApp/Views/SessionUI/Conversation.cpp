#include "Workspace.h"
#include "Widgets.h"
#include "RequestPanel.h"
#include "InputComposition.h"
#include "Transcript.h"
#include "IModelSettings.h"
#include "ISessionModule.h"
#include "../../Modules/Shared/NativePermissions.h"

#include <QAbstractItemView>
#include <QCheckBox>
#include <QDialog>
#include <QKeyEvent>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSplitter>
#include <QVBoxLayout>

using namespace UiParts;

void Workspace::buildConversation() {
    conversation_ = new QWidget;
    conversation_->setObjectName("conversation");
    conversation_->setAttribute(Qt::WA_StyledBackground);
    auto* layout = new QVBoxLayout(conversation_);
    layout->setContentsMargins(20,14,20,16);
    layout->setSpacing(8);
    auto* top = new QHBoxLayout;
    title_ = label("sessionTitle");
    title_->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
    top->addWidget(title_,1);
    earlier_ = button("loadEarlierButton",QStringLiteral("更早记录"));
    top->addWidget(earlier_);
    sessionTools_ = button("sessionToolsButton",QStringLiteral("目标与协作"));
    sessionTools_->setAccessibleName(QStringLiteral("会话目标、消息板与 Hooks"));
    top->addWidget(sessionTools_);
    connect(sessionTools_,&QPushButton::clicked,this,&Workspace::showSessionTools);
    plan_ = new QCheckBox(QStringLiteral("计划模式"));
    plan_->setObjectName("planMode");
    plan_->setToolTip(QStringLiteral("让 Codex 先制定计划，关闭后再进入执行模式。"));
    top->addWidget(plan_);
    rea_ = button("reaAnalysisButton",QStringLiteral("REA 分析"));
    top->addWidget(rea_);
    layout->addLayout(top);
    usage_ = label("contextUsage");
    usage_->setWordWrap(true);
    auto* context = new QHBoxLayout;
    context->addWidget(usage_,1);
    reviewer_ = label("sessionReviewer");
    context->addWidget(reviewer_);
    reroute_ = label("sessionModelReroute");
    reroute_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    reroute_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    context->addWidget(reroute_,2);
    mcpStatus_ = label("reaMcpStatus");
    context->addWidget(mcpStatus_,0,Qt::AlignRight);
    layout->addLayout(context);
    history_ = new ChatTranscript;
    history_->readOutput = [this](const QString& turn,const QString& item) {
        const auto state = sessions_.Snapshot();
        if (current(state) && state.value("ready").toBool() && !state.value("rootUnavailable").toBool())
            sessions_.ReadOutput(turn,item);
    };
    layout->addWidget(history_,1);
    requests_ = new RequestPanel(sessions_);
    layout->addWidget(requests_);
    queueBar_ = new QWidget;
    auto* queueActions = new QHBoxLayout(queueBar_);
    queueActions->setContentsMargins(0,0,0,0);
    queueActions->addWidget(label("muted",QStringLiteral("待发送")));
    queue_ = choices("queuedMessages",QStringLiteral("Codex 排队消息"));
    queueActions->addWidget(queue_,1);
    editQueued_ = button("manageQueuedButton",QStringLiteral("管理"));
    editQueued_->setToolTip(QStringLiteral("编辑选中的待发消息或调整顺序"));
    queueActions->addWidget(editQueued_);
    steer_ = button("steerQueuedButton",QStringLiteral("引导"));
    queueActions->addWidget(steer_);
    startQueued_ = button("startQueuedButton",QStringLiteral("启动待发"));
    startQueued_->setToolTip(QStringLiteral("停止回合后待发消息仍会保留。只启动队首消息，后续由 Codex 按序处理。"));
    queueActions->addWidget(startQueued_);
    removeQueued_ = button("removeQueuedButton",QStringLiteral("移出队列"));
    queueActions->addWidget(removeQueued_);
    layout->addWidget(queueBar_);
    auto* row = new QHBoxLayout;
    status_ = label("sessionStatus");
    status_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    status_->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
    status_->setMinimumHeight(30);
    row->addWidget(status_,1);
    latest_ = button("conversationLatest",QStringLiteral("回到最新"));
    row->addWidget(latest_);
    recover_ = button("queueRecoveryButton",QStringLiteral("取回消息…"));
    row->addWidget(recover_);
    reviewIssue_ = button("reviewRecoveryIssue",QStringLiteral("人工核对…"));
    row->addWidget(reviewIssue_);
    stop_ = button("interruptButton",QStringLiteral("停止"));
    row->addWidget(stop_);
    layout->addLayout(row);
    history_->followChanged = [this](bool follow) { latest_->setVisible(!follow); };
    input_ = new QPlainTextEdit;
    input_->setObjectName("messageInput");
    input_->setMinimumHeight(62);
    input_->setMaximumHeight(108);
    input_->setTabChangesFocus(true);
    input_->installEventFilter(this);
    new InputComposition(input_);
    layout->addWidget(input_);
    auto* controls = new QHBoxLayout;
    controls->setSpacing(6);
    permission_ = choices("sessionPermission",QStringLiteral("会话权限"));
    permission_->addItem(QStringLiteral("只读"),"read-only");
    permission_->addItem(QStringLiteral("工作区可写"),"workspace-write");
    permission_->addItem(QStringLiteral("完全访问权限"),"danger-full-access");
    permission_->setItemData(0, QStringLiteral("只读沙箱，超出范围时按请求审批。"),Qt::ToolTipRole);
    permission_->setItemData(1, QStringLiteral("工作区可写，超出范围时按请求审批。"),Qt::ToolTipRole);
    permission_->setItemData(2, QStringLiteral("不使用沙箱，不再请求审批。"),Qt::ToolTipRole);
    model_ = choices("sessionModelProfile",QStringLiteral("会话模型"));
    skill_ = choices("sessionSkill",QStringLiteral("指定技能（可选）"));
    updateSkills({});
    controls->addWidget(permission_,3);
    controls->addWidget(model_,7);
    controls->addWidget(skill_,3);
    steerNow_ = button("steerNowButton",QStringLiteral("立即引导"));
    steerNow_->setToolTip(QStringLiteral("把输入框里的消息直接交给当前回合。不会移除或改动待发队列。"));
    send_ = button("sendButton",QStringLiteral("发送"),true);
    auto* submit = new QHBoxLayout;
    submit->setSpacing(6);
    submit->addStretch();
    for (auto* b : {steerNow_,send_}) submit->addWidget(b);
    composer_ = new QBoxLayout(QBoxLayout::LeftToRight);
    composer_->setSpacing(6);
    composer_->addLayout(controls,1);
    composer_->addLayout(submit);
    layout->addLayout(composer_);
    conversation_->installEventFilter(this);
    split_->addWidget(conversation_);

    connect(earlier_,&QPushButton::clicked,this,[this] {
        const auto state = sessions_.Snapshot();
        if (!current(state) || !state.value("hasMore").toBool()) return;
        history_->PauseFollowing();
        sessions_.More();
    });
    connect(latest_,&QPushButton::clicked,history_,&ChatTranscript::FollowEnd);
    connect(rea_,&QPushButton::clicked,this,&Workspace::showRea);
    connect(input_,&QPlainTextEdit::textChanged,this,[this] {
        if (!threadId_.isEmpty()) {
            auto& draft = drafts_[{projectId_,threadId_}];
            ++draft.revision;
            draft.sendError.clear();
        }
        updateInputActions();
    });
    connect(steerNow_,&QPushButton::clicked,this,&Workspace::steerNow);
    connect(recover_,&QPushButton::clicked,this,&Workspace::reviewRecovery);
    connect(reviewIssue_,&QPushButton::clicked,this,&Workspace::reviewRecoveryIssue);
    connect(plan_,&QCheckBox::clicked,this,[this](bool enabled) {
        const auto state = sessions_.Snapshot();
        if (current(state) && !readOnly_ && state.value("canChangeSettings").toBool())
            sessions_.SetPlanMode(enabled);
        render();
    });
    connect(queue_,&QComboBox::currentIndexChanged,this,[this] {
        queuePress_.cancel();
        updateQueueActions();
    });
    const auto selected = [this] { return queueTarget(false); };
    queuePress_.bind(editQueued_,selected,[this](const QJsonObject&) { editQueued(); });
    queuePress_.bind(steer_,selected,[this](const QJsonObject& target) { steerQueued(target); });
    queuePress_.bind(startQueued_,[this] { return queueTarget(true); },[this](const QJsonObject& target) {
        if (!sessions_.Snapshot().value("canStartQueued").toBool()) { schedule(); return; }
        startQueued_->setEnabled(false);
        sessions_.StartQueued(threadId_,target["id"].toString(),target["entryFingerprint"].toString());
    });
    queuePress_.bind(removeQueued_,selected,[this](const QJsonObject& target) {
        if (!sessions_.Snapshot().value("canRemoveQueued").toBool()) { schedule(); return; }
        removeQueued_->setEnabled(false);
        sessions_.RemoveQueued(threadId_,target["id"].toString(),target["entryFingerprint"].toString());
    });
    connect(send_,&QPushButton::clicked,this,&Workspace::send);
    // A native queue can advance between pointer press and release, or before
    // the next coalesced render. Never retarget an old press to another turn.
    connect(stop_,&QPushButton::pressed,this,[this] {
        pressedThread_ = threadId_;
        pressedTurn_ = stopTurn_;
    });
    connect(stop_,&QPushButton::clicked,this,[this] {
        const auto state = sessions_.Snapshot();
        if (!current(state) || readOnly_ || pressedTurn_.isEmpty() || pressedThread_ != threadId_ ||
            pressedTurn_ != stopTurn_ || state.value("activeTurnId") != pressedTurn_) { schedule(); return; }
        sessions_.Stop(pressedThread_,pressedTurn_);
    });
    connect(permission_,&QComboBox::currentIndexChanged,this,[this] {
        selectPermission(permission_->currentData().toString(),false);
    });
    connect(model_,&QComboBox::currentIndexChanged,this,[this] {
        const auto id = model_->currentData().toString();
        if (current(sessions_.Snapshot()) && model_->currentIndex() >= 0 && !subAgent_) {
            if (threadId_.isEmpty() || id == profileId_) sessions_.SetProfile(id);
            else {
                const QSignalBlocker lock(model_);
                model_->setCurrentIndex(model_->findData(profileId_));
                chooseThreadModel(id);
            }
        }
        modelsChanged_ = true;
        schedule();
    });
    connect(skill_,&QComboBox::currentIndexChanged,this,[this](int index) {
        if (threadId_.isEmpty()) return;
        auto& draft = drafts_[{projectId_,threadId_}];
        ++draft.revision;
        draft.skillPath = skill_->currentData().toString();
        draft.skillName = index > 0 ? skill_->itemData(index,Qt::UserRole + 1).toString() : QString{};
        skill_->setToolTip(skill_->currentData(Qt::ToolTipRole).toString());
        updateInputActions();
    });
}

void Workspace::updateInputActions() {
    const bool text = !input_->toPlainText().trimmed().isEmpty();
    send_->setEnabled(canSend_ && text);
    steerNow_->setEnabled(!steerTurn_.isEmpty() && text);
}

void Workspace::updateQueueActions() {
    const int index = queue_->currentIndex();
    editQueued_->setEnabled(index >= 0 && index < queued_.size() && !projectPending_ &&
        (queued_.at(index).toObject().value("canEdit").toBool() || (canReorder_ && queued_.size() > 1)));
    const bool restorable = index >= 0 && index < queued_.size() &&
        queued_.at(index).toObject().value("canSteer").toBool();
    queue_->setToolTip(queue_->currentData(Qt::ToolTipRole).toString());
    steer_->setEnabled(canSteer_ && restorable && recover_->isHidden());
    steer_->setToolTip(!recover_->isHidden() ? QStringLiteral("请先核对此前的引导结果") :
        !canSteer_ ? QStringLiteral("当前没有可引导的活动回合") :
        !restorable ? QStringLiteral("此消息含无法完整引导的内容，仍可移出队列") :
        QStringLiteral("将选中的待发消息移出队列，用它引导正在运行的回合。保留输入框草稿。"));
}

void Workspace::updateQueue(const QJsonArray& queued, bool switched) {
    queueBar_->setVisible(!queued.isEmpty());
    if (!switched && queued == queued_) return;
    const auto selected = switched ? QString{} : queue_->currentData().toString();
    queued_ = queued;
    const QSignalBlocker lock(queue_);
    queue_->clear();
    for (const auto& entry : queued) {
        const auto row = entry.toObject();
        auto text = row.value("text").toString();
        for (const auto& skill : row.value("skills").toArray())
            text += "\n$" + skill.toObject().value("name").toString();
        const int i = queue_->count();
        queue_->addItem(QStringLiteral("%1 / %2    %3").arg(i+1).arg(queued.size()).arg(text.simplified().left(160)),
                        row.value("id").toString());
        queue_->setItemData(i,text.toHtmlEscaped(),Qt::ToolTipRole);
    }
    if (const int i = queue_->findData(selected); i >= 0) queue_->setCurrentIndex(i);
    queue_->view()->setMaximumWidth(qMax(220,conversation_->width()-40));
}

QJsonObject Workspace::queueTarget(bool head) const {
    const auto state = sessions_.Snapshot();
    const int index = head ? 0 : queue_->currentIndex();
    if (projectPending_ || !current(state) || !state["ready"].toBool() || !state["queueReady"].toBool() ||
        index < 0 || index >= queued_.size() || state["queued"].toArray() != queued_ ||
        state["activeTurnId"].toString() != queueTurn_ || queueFingerprint_.isEmpty() ||
        state["queueFingerprint"] != queueFingerprint_) return {};
    const auto row = queued_.at(index).toObject();
    if (row["id"].toString().isEmpty() || row["entryFingerprint"].toString().isEmpty() ||
        queue_->itemData(index).toString() != row["id"].toString()) return {};
    return {{"projectId",projectId_},{"threadId",threadId_},{"turnId",queueTurn_},{"id",row["id"]},
            {"entryFingerprint",row["entryFingerprint"]},{"queueFingerprint",queueFingerprint_}};
}

void Workspace::steerQueued(const QJsonObject& target) {
    const auto state = sessions_.Snapshot();
    const auto id = queue_->currentData().toString();
    const auto index = queue_->currentIndex();
    if (!current(state) || readOnly_ || projectPending_ || id.isEmpty() || index < 0 || index >= queued_.size() ||
        state.value("queued").toArray() != queued_ || !state.value("canSteer").toBool() ||
        !state.value("steerRecovery").toObject().isEmpty() ||
        !queued_.at(index).toObject().value("canSteer").toBool() || !recover_->isHidden() ||
        state.value("permission") != mode_ || state.value("profileId") != profileId_) { schedule(); return; }
    const auto entry = queued_.at(index).toObject();
    const auto turn = state.value("activeTurnId").toString();
    const auto guide = [this,id,target,turn,project=projectId_,thread=threadId_,mode=mode_,profile=profileId_] {
        const auto now = sessions_.Snapshot();
        if (project != projectId_ || thread != threadId_ || !current(now)) return;
        if (projectPending_ || turn.isEmpty() || now.value("activeTurnId") != turn ||
            !now.value("canSteer").toBool() || !now.value("steerRecovery").toObject().isEmpty() ||
            now.value("permission") != mode || now.value("profileId") != profile ||
            queueTarget(false) != target) {
            drafts_[{project,thread}].steerError = QStringLiteral("原回合或排队消息已经变化，未执行引导。");
            schedule();
            return;
        }
        steer_->setEnabled(false);
        removeQueued_->setEnabled(false);
        drafts_[{project,thread}].guiding = true;
        sessions_.SteerQueued(thread,turn,id,target["entryFingerprint"].toString(),
            [self=QPointer<Workspace>(this),project,thread](QJsonObject recovery,QString error) {
            if (!self || !self->sessionSubscription_) return;
            auto draft = self->drafts_.find({project,thread});
            if (draft != self->drafts_.end()) draft->guiding = false;
            // Persistent recovery is owned by the session. A late callback
            // cannot recreate a record already resolved by a native receipt.
            if (recovery.isEmpty() && !error.isEmpty() && draft != self->drafts_.end()) {
                draft->steerError = error;
            }
            self->discardEmptyDraft({project,thread});
            self->schedule();
        });
        render();
    };
    if (entry.value("skills").toArray().isEmpty()) { guide(); return; }
    confirmSteerSkill(false,entry.value("text").toString(),guide);
}

void Workspace::confirmSteerSkill(bool immediate, const QString& text, std::function<void()> proceed) {
    auto* prompt = new QMessageBox(QMessageBox::Warning,QStringLiteral("引导当前回合"),
        immediate ? QStringLiteral("当前回合不会新加载所选技能的说明。如需加载，请保留草稿并点击“发送”排到下一轮。")
                  : QStringLiteral("当前回合不会新加载所选技能的说明。如需加载，请保持排队。"),
        QMessageBox::Yes | QMessageBox::Cancel,this);
    prompt->setObjectName(immediate ? "confirmSteerNowSkill" : "confirmSkillSteer");
    prompt->setAttribute(Qt::WA_DeleteOnClose);
    prompt->setTextFormat(Qt::PlainText);
    prompt->setInformativeText(text.simplified().left(160));
    prompt->button(QMessageBox::Yes)->setText(QStringLiteral("仍然引导"));
    prompt->button(QMessageBox::Cancel)->setText(immediate ? QStringLiteral("保留草稿") : QStringLiteral("保持排队"));
    prompt->setDefaultButton(QMessageBox::Cancel);
    connect(prompt,&QDialog::finished,this,[proceed=std::move(proceed)](int decision) {
        if (decision == QMessageBox::Yes) proceed();
    });
    prompt->open();
}

void Workspace::reviewRecovery() {
    const auto snapshot = sessions_.Snapshot();
    if (!current(snapshot) || recoveryDialog_) return;
    const auto draft = drafts_.value({projectId_,threadId_});
    const auto recovery = snapshot.value("steerRecovery").toObject();
    if (draft.steerError.isEmpty() && recovery.isEmpty()) return;
    auto* dialog = new QDialog(this);
    recoveryDialog_ = dialog;
    reviewedRecovery_ = recovery;
    connect(dialog,&QDialog::finished,this,[this] {
        recoveryDialog_ = nullptr;
        reviewedRecovery_ = {};
    });
    dialog->setObjectName("queueRecoveryDialog");
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(recovery.value("state") == "submission" ?
        QStringLiteral("核对消息发送结果") : QStringLiteral("核对引导结果"));
    auto* layout = new QVBoxLayout(dialog);
    auto* reason = label("queueRecoveryReason",recovery.isEmpty() ? draft.steerError : recovery.value("reason").toString());
    reason->setWordWrap(true);
    layout->addWidget(reason);
    const auto text = recovery.value("text").toString();
    const auto skills = recovery.value("skills").toArray();
    int selected = 0;
    if (!recovery.isEmpty()) {
        auto* hint = label("muted",QStringLiteral("取回只会放入草稿。确认没有重复后，再决定是否发送。"));
        hint->setWordWrap(true);
        layout->addWidget(hint);
        auto* body = new QPlainTextEdit;
        body->setObjectName("queuedRecoveryText");
        body->setReadOnly(true);
        body->setPlainText(text);
        layout->addWidget(body,1);
        for (const auto& entry : skills) {
            const auto item = entry.toObject();
            const auto name = item.value("name").toString(), path = item.value("path").toString();
            auto* skill = label("queuedRecoverySkill","$" + name + " · " + path);
            skill->setTextInteractionFlags(Qt::TextSelectableByMouse);
            skill->setWordWrap(true);
            layout->addWidget(skill);
            selected = skill_->findData(path);
            if (skills.size() > 1 || selected <= 0 || skill_->itemData(selected,Qt::UserRole+1) != name) selected = -1;
        }
    }
    auto* buttons = new QHBoxLayout;
    auto* handled = button("dismissRecoveryButton",QStringLiteral("已核对，关闭提示"));
    auto* restore = button("restoreQueuedButton",QStringLiteral("放入输入框"),true);
    auto* close = button("closeRecoveryButton",QStringLiteral("稍后处理"));
    buttons->addWidget(handled);
    buttons->addStretch();
    buttons->addWidget(close);
    buttons->addWidget(restore);
    layout->addLayout(buttons);
    close->setVisible(!recovery.isEmpty());
    restore->setVisible(!recovery.isEmpty());
    const auto empty = [this] { return !input_->isReadOnly() && input_->toPlainText().isEmpty() && skill_->currentIndex() <= 0; };
    restore->setEnabled(empty() && selected >= 0);
    if (!recovery.isEmpty() && !restore->isEnabled()) {
        auto* note = label("muted",!empty() ? QStringLiteral("请先保留现有草稿，输入框为空时可取回。") :
            QStringLiteral("无法完整选回原技能，请复制内容并核对技能。"));
        note->setWordWrap(true);
        layout->insertWidget(layout->count()-1,note);
    }
    const auto finish = [this,dialog,reason,empty,selected,text,skills,recovery,project=projectId_,thread=threadId_](bool insert) {
        const auto now = sessions_.Snapshot();
        if (project != projectId_ || thread != threadId_ || !current(now) ||
            now.value("steerRecovery").toObject() != recovery) { dialog->reject(); return; }
        if (insert) {
            if (!empty() || selected < 0) return;
            if (selected > 0 && (skill_->itemData(selected) != skills.first().toObject().value("path").toString() ||
                skill_->itemData(selected,Qt::UserRole+1) != skills.first().toObject().value("name").toString())) return;
        }
        if (!recovery.isEmpty() && !sessions_.DismissSteerRecovery(recovery.value("id").toString())) {
            reason->setText(QStringLiteral("未能保存核对结果。请检查当前会话和数据目录，消息仍保留。"));
            return;
        }
        if (insert) {
            skill_->setCurrentIndex(selected);
            input_->setPlainText(text);
        }
        drafts_[{project,thread}].steerError.clear();
        dialog->accept();
        schedule();
    };
    connect(close,&QPushButton::clicked,dialog,&QDialog::reject);
    connect(handled,&QPushButton::clicked,dialog,[finish] { finish(false); });
    connect(restore,&QPushButton::clicked,dialog,[finish] { finish(true); });
    dialog->resize(510,dialog->sizeHint().height());
    dialog->open();
}

void Workspace::buildSidebar() {
    sidebar_ = new QWidget;
    sidebar_->setObjectName("agentSidebar");
    sidebar_->setAttribute(Qt::WA_StyledBackground);
    sidebar_->setMinimumWidth(244);
    auto* layout = new QVBoxLayout(sidebar_);
    layout->setContentsMargins(15,17,15,15);
    layout->setSpacing(12);
    layout->addWidget(label("sectionTitle",QStringLiteral("正在做什么")));
    activityPanel_ = new QWidget;
    activityPanel_->setObjectName("agentActivityPanel");
    activityPanel_->setAttribute(Qt::WA_StyledBackground);
    auto* panel = new QVBoxLayout(activityPanel_);
    panel->setContentsMargins(13,11,13,12);
    panel->setSpacing(8);
    activityState_ = label("agentActivityState");
    activityState_->setWordWrap(true);
    panel->addWidget(activityState_);
    activities_ = new QTextBrowser;
    activities_->setObjectName("agentActivities");
    activities_->setMinimumSize(80,36);
    activities_->setOpenLinks(false);
    activities_->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    activities_->document()->setDocumentMargin(0);
    panel->addWidget(activities_);
    layout->addWidget(activityPanel_);
    layout->addSpacing(4);
    auto* heading = new QHBoxLayout;
    heading->addWidget(label("sectionTitle",QStringLiteral("思考摘要")));
    heading->addWidget(label("thinkingTitle",QStringLiteral("Thinking")));
    heading->addStretch();
    auto* latest = button("thinkingLatest",QStringLiteral("最新"));
    latest->hide();
    heading->addWidget(latest);
    layout->addLayout(heading);
    thinking_ = new ChatTranscript;
    thinking_->setObjectName("agentThinking");
    thinking_->setAccessibleName(QStringLiteral("当前会话的公开思考摘要"));
    thinking_->setPlaceholderText(QStringLiteral("模型提供公开思考摘要后，会随会话进展显示在这里。"));
    thinking_->followChanged = [latest](bool follow) { latest->setVisible(!follow); };
    connect(latest,&QPushButton::clicked,thinking_,&ChatTranscript::FollowEnd);
    layout->addWidget(thinking_,1);
    split_->addWidget(sidebar_);
}

void Workspace::updateActivities(const QJsonObject& row, bool busy, bool ready) {
    if (row.isEmpty()) {
        activityId_.clear();
        activities_->clear();
        activityItems_ = {};
        activityProgress_.clear();
        activities_->hide();
        activityState_->setText(QStringLiteral("选择会话或 Agent 查看活动"));
        return;
    }
    const auto items = row.value("activities").toArray();
    const auto progress = row.value("progress").toString().trimmed();
    const auto status = row.value("status").toString();
    QString state;
    if (!ready) state = QStringLiteral("已断开 · 等待重新连接");
    else if (waiting_.contains(threadId_)) state = activityLabel(waiting_.value(threadId_));
    else if (status == "systemError") state = QStringLiteral("发生异常");
    else if (!items.isEmpty()) state = QStringLiteral("%1 项进行中").arg(items.size());
    else if (busy || status == "active") state = QStringLiteral("等待下一步进展");
    else state = runningAgents_ || waitingAgents_ ? QStringLiteral("本会话空闲") : QStringLiteral("空闲");
    if (ready && runningAgents_) state += QStringLiteral(" · %1 个 Agent 运行中").arg(runningAgents_);
    if (ready && waitingAgents_) state += QStringLiteral(" · %1 个 Agent 待处理").arg(waitingAgents_);
    activityState_->setText(state);
    const auto visible = ready ? items : QJsonArray{};
    if (activityId_ == threadId_ && activityItems_ == visible && activityProgress_ == progress) return;
    const int y = activityId_ == threadId_ ? activities_->verticalScrollBar()->value() : 0;
    activityId_ = threadId_;
    activityItems_ = visible;
    activityProgress_ = progress;
    QStringList lines;
    for (const auto& value : visible) {
        const auto item = value.toObject();
        const auto title = item.value("title").toString().toHtmlEscaped();
        const auto detail = item.value("detail").toString().toHtmlEscaped();
        lines << QStringLiteral("<b style='color:#18684a'>%1</b><br>%2")
                     .arg(title,detail);
    }
    if (!progress.isEmpty()) lines << QStringLiteral("<b>最近进展</b><br>") +
        progress.toHtmlEscaped().replace('\n',"<br>");
    activities_->setVisible(!lines.isEmpty());
    activities_->setHtml(lines.join("<br><br>"));
    activities_->setMaximumHeight(qBound(60,int(lines.size()*3+1)*activities_->fontMetrics().lineSpacing()+6,264));
    activities_->verticalScrollBar()->setValue(y);
}

bool Workspace::eventFilter(QObject* watched, QEvent* event) {
    if (watched == conversation_ && event->type() == QEvent::Resize) {
        composer_->setDirection(conversation_->width() < 660 ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
    }
    if (watched == input_ && event->type() == QEvent::KeyPress) {
        const auto* key = static_cast<QKeyEvent*>(event);
        if ((key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter) &&
            key->modifiers().testFlag(Qt::ControlModifier)) {
            if (!key->isAutoRepeat() && send_->isEnabled()) send();
            return true;
        }
    }
    return QWidget::eventFilter(watched,event);
}

void Workspace::updateModels(const QString& selected) {
    const QSignalBlocker lock(model_);
    model_->clear();
    const auto settings = models_.ModelSettings();
    if (threadId_.isEmpty() && !settings.profiles.isEmpty()) {
        auto label = QStringLiteral("默认服务未确认");
        for (const auto& profile : settings.profiles)
            if (profile.id == settings.defaultId)
                label = QStringLiteral("跟随默认 · %1 · %2").arg(profile.name,profile.model);
        model_->addItem(label,QString{});
    }
    for (const auto& profile : settings.profiles) {
        auto text = profile.name + QStringLiteral(" · ") + profile.model;
        if (!threadId_.isEmpty() && profile.id == settings.defaultId) text.prepend(QStringLiteral("默认 · "));
        model_->addItem(text,profile.id);
        model_->setItemData(model_->count()-1,text.toHtmlEscaped(),Qt::ToolTipRole);
    }
    const auto index = model_->findData(selected);
    model_->setPlaceholderText(subAgent_ ? QStringLiteral("Agent") : model_->count() ?
        QStringLiteral("选择模型服务") : QStringLiteral("配置模型服务"));
    model_->setCurrentIndex(index);
    model_->setToolTip(index < 0 ? model_->placeholderText() : model_->currentText().toHtmlEscaped());
}

void Workspace::updateSkills(const QJsonArray& skills) {
    const QSignalBlocker lock(skill_);
    skills_ = skills;
    auto& draft = drafts_[{projectId_,threadId_}];
    skill_->clear();
    skill_->addItem(!skillWarning_.isEmpty() && skills.isEmpty() ? QStringLiteral("技能未就绪") :
                    skills.isEmpty() ? QStringLiteral("暂无可用技能") : QStringLiteral("技能（可选）"),QString{});
    const auto hint = QStringLiteral("技能是一套可复用的操作说明。选中后随这条消息交给 Codex，普通对话可留空。")
        + (!skillWarning_.isEmpty() ? "\n"+skillWarning_ :
           skills.isEmpty() ? QStringLiteral("\n当前项目暂无可用技能，可直接发送消息。") : QString{});
    skill_->setItemData(0,hint.toHtmlEscaped(),Qt::ToolTipRole);
    skill_->setAccessibleDescription(hint);
    int selected = 0;
    QHash<QString,int> counts;
    for (const auto& value : skills) ++counts[value.toObject().value("name").toString()];
    for (const auto& value : skills) {
        const auto skill = value.toObject();
        const auto name = skill.value("name").toString(), path = skill.value("path").toString();
        if (name.isEmpty() || path.isEmpty()) continue;
        QString title = "$" + name;
        if (counts.value(name) > 1) title += QStringLiteral(" · ") + path;
        const auto index = skill_->count();
        skill_->addItem(title,path);
        skill_->setItemData(index,name,Qt::UserRole+1);
        skill_->setItemData(index,(hint + QStringLiteral("\n本条消息使用 $") + name + "\n" +
            skill.value("description").toString()+"\n"+path).toHtmlEscaped(),Qt::ToolTipRole);
        if (draft.skillPath == path && draft.skillName == name) selected = index;
    }
    if (!draft.skillPath.isEmpty() && !selected) {
        selected = skill_->count();
        skill_->addItem(QStringLiteral("技能已失效，请重选"),draft.skillPath);
        skill_->setItemData(selected,draft.skillName,Qt::UserRole+1);
    }
    skill_->setCurrentIndex(selected);
    skill_->setToolTip(skill_->currentData(Qt::ToolTipRole).toString());
    skill_->view()->setMaximumWidth(qMax(250,width()/2));
}

void Workspace::selectPermission(const QString& mode, bool creating) {
    const auto state = sessions_.Snapshot();
    if (!current(state) || state.value("rootUnavailable").toBool() || state.value("permissionPending").toBool() ||
        (!creating && (!permission_->isEnabled() || mode.isEmpty()))) { schedule(); return; }
    if (creating && model_->count() == 0) { showModels(); return; }
    const auto profile = model_->currentData().toString();
    if (creating && (model_->currentIndex() < 0 || mode.isEmpty())) { chooseThreadModel(profile); return; }
    const auto apply = [this,mode,creating,project=projectId_,thread=threadId_,profile,prior=mode_] {
        const auto now = sessions_.Snapshot();
        if (project != projectId_ || thread != threadId_ || !current(now) || now.value("rootUnavailable").toBool() ||
            prior != now.value("permission").toString() || now.value("permissionPending").toBool() ||
            (!thread.isEmpty() && !now.value("permissionConfirmed").toBool()) ||
            profile != model_->currentData().toString()) { schedule(); return; }
        if (creating) startThread(profile,mode);
        else {
            if (!subAgent_ && (thread.isEmpty() || now.value("canChangeSettings").toBool()))
                sessions_.SetPermission(mode);
            render();
        }
    };
    if (NativePermissions::isCustom(mode)) {
        auto* box = new QMessageBox(QMessageBox::Warning,QStringLiteral("使用原生权限配置"),{},
                                    QMessageBox::Yes | QMessageBox::Cancel,this);
        box->setObjectName("confirmPermissionProfile");
        box->setTextFormat(Qt::PlainText);
        box->setText(QStringLiteral("应用 Codex 权限配置“%1”？").arg(mode.mid(8)));
        box->setInformativeText(QStringLiteral("此配置可能允许联网或写入文件。应用后请核对实际网络权限和审核人。"));
        box->button(QMessageBox::Yes)->setText(QStringLiteral("应用配置"));
        box->button(QMessageBox::Cancel)->setText(QStringLiteral("取消"));
        box->setDefaultButton(QMessageBox::Cancel);
        box->setAttribute(Qt::WA_DeleteOnClose);
        connect(box,&QDialog::finished,this,[apply](int result) { if (result == QMessageBox::Yes) apply(); });
        box->open();
        return;
    }
    if (mode != "danger-full-access") { apply(); return; }
    {
        const QSignalBlocker lock(permission_);
        permission_->setCurrentIndex(permission_->findData(mode_));
    }
    auto* box = new QMessageBox(QMessageBox::Warning,QStringLiteral("完全访问权限"),
        QStringLiteral("允许 Codex 在%1不受沙箱限制地执行命令、读写本机文件和访问网络？"
                       "操作不再逐项审批，可能影响项目外文件和系统。")
            .arg(creating || threadId_.isEmpty() ? QStringLiteral("新会话中") : QStringLiteral("此会话中")),
        QMessageBox::Yes | QMessageBox::Cancel,this);
    box->setObjectName("confirmFullAccess");
    box->setInformativeText(QStringLiteral("授权只适用于本项目的这个会话。重启后，核对通过会恢复完全访问权限。"
                                           "要撤销授权，请在输入框下方改选只读或工作区可写。"));
    box->setDefaultButton(QMessageBox::Cancel);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->button(QMessageBox::Yes)->setText(QStringLiteral("允许完全访问"));
    box->button(QMessageBox::Cancel)->setText(QStringLiteral("取消"));
    connect(box,&QDialog::finished,this,[apply](int result) { if (result == QMessageBox::Yes) apply(); });
    box->open();
}

bool Workspace::selectedSkills(const QJsonObject& state, QJsonArray& selected) {
    const auto& draft = drafts_[{projectId_,threadId_}];
    if (!draft.skillPath.isEmpty()) {
        for (const auto& value : state.value("skills").toArray()) {
            const auto skill = value.toObject();
            if (skill.value("path") != draft.skillPath || skill.value("name") != draft.skillName) continue;
            selected.append(QJsonObject{{"name",draft.skillName},{"path",draft.skillPath}});
            break;
        }
        if (selected.isEmpty()) {
            status_->setText(QStringLiteral("所选技能不可用，请重新选择或清除技能。"));
            return false;
        }
    }
    return true;
}

void Workspace::steerNow() {
    const auto state = sessions_.Snapshot();
    const auto key = std::make_pair(projectId_,threadId_);
    const auto text = input_->toPlainText();
    const auto turn = steerTurn_;
    if (!current(state) || turn.isEmpty() || state.value("activeTurnId") != turn ||
        !state.value("canSteerNow").toBool() || text.trimmed().isEmpty()) { schedule(); return; }
    QJsonArray skills;
    if (!selectedSkills(state,skills)) return;
    const auto apply = [this,key,text,skills,turn,mode=mode_,profile=profileId_,revision=drafts_[key].revision] {
        const auto now = sessions_.Snapshot();
        if (key.first != projectId_ || key.second != threadId_ || !current(now)) return;
        auto& draft = drafts_[key];
        QJsonArray selected;
        if (projectPending_ || readOnly_ || draft.pending != Draft::Pending::None ||
            !recover_->isHidden() || !now.value("canSteerNow").toBool() ||
            now.value("activeTurnId") != turn || steerTurn_ != turn || now.value("permission") != mode ||
            now.value("profileId") != profile || draft.revision != revision || input_->toPlainText() != text ||
            !selectedSkills(now,selected) || selected != skills) {
            status_->setText(QStringLiteral("当前回合或输入已变化，未发送引导。"));
            return;
        }
        submitDraft(text,skills,true);
    };
    if (skills.isEmpty()) apply();
    else confirmSteerSkill(true,text,apply);
}

void Workspace::send() {
    const auto state = sessions_.Snapshot();
    const auto text = input_->toPlainText();
    if (!canSend_ || !current(state) || !state.value("canSend").toBool() ||
        projectPending_ || readOnly_ || text.trimmed().isEmpty() ||
        mode_ != state.value("permission").toString() || profileId_ != state.value("profileId").toString()) {
        schedule();
        return;
    }
    QJsonArray selected;
    if (!selectedSkills(state,selected)) return;
    submitDraft(text,selected,false);
}

void Workspace::submitDraft(const QString& text, const QJsonArray& skills, bool steer) {
    const auto key = std::make_pair(projectId_,threadId_);
    auto& draft = drafts_[key];
    if (draft.pending != Draft::Pending::None) return;
    draft.sendError.clear();
    draft.pending = steer ? Draft::Pending::Steer : Draft::Pending::Send;
    canSend_ = canSteer_ = false;
    removeQueued_->setEnabled(false);
    steerTurn_.clear();
    updateQueueActions();
    updateInputActions();
    // Each callback belongs to exactly one native request and one edit revision.
    // A late receipt cannot consume even an identical retyped message.
    const auto done = [self=QPointer<Workspace>(this),key,revision=draft.revision,steer]
                      (QJsonObject result,QString error) {
        if (!self || !self->sessionSubscription_) return;
        auto original = self->drafts_.find(key);
        if (original == self->drafts_.end()) return;
        original->pending = Draft::Pending::None;
        const bool accepted = error.isEmpty() && (steer || !result.value("clientUserMessageId").toString().isEmpty());
        const bool transferred = !result.value("recoveryId").toString().isEmpty();
        if ((accepted || transferred) && original->revision == revision) {
            original->text.clear();
            original->position = 0;
            original->skillPath.clear();
            original->skillName.clear();
            if (self->projectId_ == key.first && self->threadId_ == key.second) {
                // Clear the matching editor synchronously before a new edit or
                // navigation can save the already-owned input back to the draft.
                const QSignalBlocker textLock(self->input_), skillLock(self->skill_);
                self->input_->clear();
                self->skill_->setCurrentIndex(0);
                self->skill_->setToolTip(self->skill_->currentData(Qt::ToolTipRole).toString());
            }
        } else if (!steer && !accepted && !transferred && original->revision == revision) {
            original->sendError = error.isEmpty() ? QStringLiteral("未确认消息编号，请核对会话与待发队列。") : error;
        } else if (steer && !accepted && !transferred && self->projectId_ == key.first && self->threadId_ == key.second) {
            const auto latest = self->sessions_.Snapshot();
            if (self->current(latest) && latest.value("steerRecovery").toObject().isEmpty())
                original->steerError = error;
        }
        self->discardEmptyDraft(key);
        self->schedule();
    };
    if (steer) sessions_.SteerNow(text,skills,done);
    else sessions_.Send(text,skills,done);
    schedule();
}
