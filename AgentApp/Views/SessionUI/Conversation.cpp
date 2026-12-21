#include "Workspace.h"
#include "Widgets.h"
#include "RequestPanel.h"
#include "InputComposition.h"
#include "Transcript.h"
#include "IModelSettings.h"
#include "ISessionModule.h"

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
    plan_ = new QCheckBox(QStringLiteral("计划模式"));
    plan_->setObjectName("planMode");
    plan_->setToolTip(QStringLiteral("让 Codex 先制定计划，关闭后再进入执行模式。"));
    top->addWidget(plan_);
    rea_ = button("reaAnalysisButton",QStringLiteral("REA 分析"));
    top->addWidget(rea_);
    layout->addLayout(top);
    usage_ = label("contextUsage");
    usage_->setWordWrap(true);
    layout->addWidget(usage_);
    history_ = new ChatTranscript;
    layout->addWidget(history_,1);
    requests_ = new RequestPanel(sessions_);
    layout->addWidget(requests_);
    queueBar_ = new QWidget;
    auto* queueActions = new QHBoxLayout(queueBar_);
    queueActions->setContentsMargins(0,0,0,0);
    queueActions->addWidget(label("muted",QStringLiteral("待发送")));
    queue_ = choices("queuedMessages",QStringLiteral("Codex 排队消息"));
    queueActions->addWidget(queue_,1);
    steer_ = button("steerQueuedButton",QStringLiteral("引导"));
    queueActions->addWidget(steer_);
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
    controls->addWidget(model_,5);
    controls->addWidget(skill_,3);
    stop_ = button("interruptButton",QStringLiteral("停止"));
    send_ = button("sendButton",QStringLiteral("发送"),true);
    for (auto* b : {stop_,send_}) controls->addWidget(b);
    layout->addLayout(controls);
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
        if (!threadId_.isEmpty()) ++drafts_[{projectId_,threadId_}].revision;
        updateInputActions();
    });
    connect(steer_,&QPushButton::clicked,this,&Workspace::steerQueued);
    connect(recover_,&QPushButton::clicked,this,&Workspace::reviewRecovery);
    connect(plan_,&QCheckBox::clicked,this,[this](bool enabled) {
        const auto state = sessions_.Snapshot();
        if (current(state) && !readOnly_ && !state.value("busy").toBool() && state.value("canSend").toBool())
            sessions_.SetPlanMode(enabled);
        render();
    });
    connect(queue_,&QComboBox::currentIndexChanged,this,&Workspace::updateQueueActions);
    connect(removeQueued_,&QPushButton::clicked,this,[this] {
        const auto state = sessions_.Snapshot();
        const auto id = queue_->currentData().toString();
        if (id.isEmpty() || projectPending_ || !current(state) || !state.value("canRemoveQueued").toBool() ||
            state.value("queued").toArray() != queued_) {
            schedule();
            return;
        }
        removeQueued_->setEnabled(false);
        sessions_.RemoveQueued(id);
    });
    connect(send_,&QPushButton::clicked,this,&Workspace::send);
    connect(stop_,&QPushButton::clicked,this,[this] {
        const auto state = sessions_.Snapshot();
        if (current(state) && !readOnly_ && state.value("busy").toBool()) sessions_.Stop();
    });
    connect(permission_,&QComboBox::currentIndexChanged,this,[this] {
        selectPermission(permission_->currentData().toString(),false);
    });
    connect(model_,&QComboBox::currentIndexChanged,this,[this] {
        const auto id = model_->currentData().toString();
        if (current(sessions_.Snapshot()) && !id.isEmpty() && !subAgent_) {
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
}

void Workspace::updateQueueActions() {
    const int index = queue_->currentIndex();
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

void Workspace::steerQueued() {
    const auto state = sessions_.Snapshot();
    const auto id = queue_->currentData().toString();
    const auto index = queue_->currentIndex();
    if (!current(state) || readOnly_ || projectPending_ || id.isEmpty() || index < 0 || index >= queued_.size() ||
        state.value("queued").toArray() != queued_ || !state.value("canSteer").toBool() ||
        !queued_.at(index).toObject().value("canSteer").toBool() || !recover_->isHidden() ||
        state.value("permission") != mode_ || state.value("profileId") != profileId_) { schedule(); return; }
    const auto entry = queued_.at(index).toObject();
    const auto turn = state.value("activeTurnId").toString();
    const auto guide = [this,id,entry,turn,project=projectId_,thread=threadId_,mode=mode_,profile=profileId_] {
        const auto now = sessions_.Snapshot();
        if (project != projectId_ || thread != threadId_ || !current(now)) return;
        if (projectPending_ || turn.isEmpty() || now.value("activeTurnId") != turn ||
            !now.value("canSteer").toBool() || now.value("permission") != mode || now.value("profileId") != profile ||
            queue_->currentData().toString() != id || !now.value("queued").toArray().contains(entry)) {
            drafts_[{project,thread}].steerError = QStringLiteral("原回合或排队消息已经变化，未执行引导。");
            schedule();
            return;
        }
        steer_->setEnabled(false);
        removeQueued_->setEnabled(false);
        sessions_.SteerQueued(id,[self=QPointer<Workspace>(this),project,thread](QJsonObject recovery,QString error) {
            if (!self || !self->sessionSubscription_) return;
            auto draft = self->drafts_.find({project,thread});
            if (!error.isEmpty() && draft != self->drafts_.end()) {
                draft->steerError = error;
                draft->recovery = std::move(recovery);
            }
            self->schedule();
        });
        render();
    };
    if (entry.value("skills").toArray().isEmpty()) { guide(); return; }
    auto* prompt = new QMessageBox(QMessageBox::Warning,QStringLiteral("引导当前回合"),
        QStringLiteral("当前回合只会收到文字，不会新加载所选技能。要使用技能，请保持排队。"),
        QMessageBox::Yes | QMessageBox::Cancel,this);
    prompt->setObjectName("confirmSkillSteer");
    prompt->setAttribute(Qt::WA_DeleteOnClose);
    prompt->setTextFormat(Qt::PlainText);
    prompt->setInformativeText(entry.value("text").toString().simplified().left(160));
    prompt->button(QMessageBox::Yes)->setText(QStringLiteral("仍然引导"));
    prompt->button(QMessageBox::Cancel)->setText(QStringLiteral("保持排队"));
    prompt->setDefaultButton(QMessageBox::Cancel);
    connect(prompt,&QDialog::finished,this,[guide](int decision) {
        if (decision == QMessageBox::Yes) guide();
    });
    prompt->open();
}

void Workspace::reviewRecovery() {
    const auto draft = drafts_.value({projectId_,threadId_});
    if (draft.steerError.isEmpty() || !current(sessions_.Snapshot())) return;
    auto* dialog = new QDialog(this);
    dialog->setObjectName("queueRecoveryDialog");
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(QStringLiteral("核对引导结果"));
    auto* layout = new QVBoxLayout(dialog);
    auto* reason = label("queueRecoveryReason",draft.steerError);
    reason->setWordWrap(true);
    layout->addWidget(reason);
    const auto text = draft.recovery.value("text").toString();
    const auto skills = draft.recovery.value("skills").toArray();
    int selected = 0;
    if (!draft.recovery.isEmpty()) {
        auto* hint = label("muted",QStringLiteral("此消息已移出队列。请先核对当前回合是否收到，工作台不会自动重发。"));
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
    close->setVisible(!draft.recovery.isEmpty());
    restore->setVisible(!draft.recovery.isEmpty());
    const auto empty = [this] { return !input_->isReadOnly() && input_->toPlainText().isEmpty() && skill_->currentIndex() <= 0; };
    restore->setEnabled(empty() && selected >= 0);
    if (!draft.recovery.isEmpty() && !restore->isEnabled()) {
        auto* note = label("muted",!empty() ? QStringLiteral("请先保留现有草稿，输入框为空时可取回。") :
            QStringLiteral("无法完整选回原技能，请复制内容并核对技能。"));
        note->setWordWrap(true);
        layout->insertWidget(layout->count()-1,note);
    }
    const auto finish = [this,dialog,empty,selected,text,skills,project=projectId_,thread=threadId_](bool insert) {
        if (project != projectId_ || thread != threadId_ || !current(sessions_.Snapshot())) { dialog->reject(); return; }
        if (insert) {
            if (!empty() || selected < 0) return;
            if (selected > 0 && (skill_->itemData(selected) != skills.first().toObject().value("path").toString() ||
                skill_->itemData(selected,Qt::UserRole+1) != skills.first().toObject().value("name").toString())) return;
            skill_->setCurrentIndex(selected);
            input_->setPlainText(text);
        }
        auto& draft = drafts_[{project,thread}];
        draft.recovery = {};
        draft.steerError.clear();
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
        activityText_.clear();
        activities_->hide();
        activityState_->setText(QStringLiteral("选择会话或 Agent 查看活动"));
        return;
    }
    const auto items = row.value("activities").toArray();
    const auto progress = row.value("progress").toString().trimmed();
    const auto status = row.value("status").toString();
    const auto flags = row.value("activeFlags").toArray();
    QString state;
    if (!ready) state = QStringLiteral("已断开 · 等待重新连接");
    else if (flags.contains("waitingOnUserInput")) state = QStringLiteral("等待你的回答");
    else if (flags.contains("waitingOnApproval")) state = QStringLiteral("等待审批");
    else if (waiting_.contains(threadId_)) state = QStringLiteral("等待你的决定");
    else if (status == "systemError") state = QStringLiteral("发生异常");
    else if (!items.isEmpty()) state = QStringLiteral("%1 项进行中").arg(items.size());
    else if (busy || status == "active") state = QStringLiteral("等待下一步进展");
    else state = runningAgents_ || waitingAgents_ ? QStringLiteral("本会话空闲") : QStringLiteral("空闲");
    if (ready && runningAgents_) state += QStringLiteral(" · %1 个 Agent 运行中").arg(runningAgents_);
    if (ready && waitingAgents_) state += QStringLiteral(" · %1 个 Agent 待处理").arg(waitingAgents_);
    activityState_->setText(state);
    QStringList lines;
    if (ready) for (const auto& value : items) {
        const auto item = value.toObject();
        const auto title = item.value("title").toString().toHtmlEscaped();
        const auto detail = item.value("detail").toString().toHtmlEscaped();
        lines << QStringLiteral("<b style='color:#18684a'>%1</b><br>%2")
                     .arg(title,detail);
    }
    if (!progress.isEmpty()) lines << QStringLiteral("<b>最近进展</b><br>") +
        progress.toHtmlEscaped().replace('\n',"<br>");
    const auto html = lines.join("<br><br>");
    activities_->setVisible(!html.isEmpty());
    if (activityId_ == threadId_ && html == activityText_) return;
    const int y = activityId_ == threadId_ ? activities_->verticalScrollBar()->value() : 0;
    activityId_ = threadId_;
    activityText_ = html;
    activities_->setHtml(html);
    activities_->setMaximumHeight(qBound(60,int(lines.size()*3+1)*activities_->fontMetrics().lineSpacing()+6,264));
    activities_->verticalScrollBar()->setValue(y);
}

bool Workspace::eventFilter(QObject* watched, QEvent* event) {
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
    for (const auto& profile : settings.profiles) {
        auto text = profile.name + QStringLiteral(" · ") + profile.model;
        if (profile.id == settings.defaultId) text.prepend(QStringLiteral("默认 · "));
        model_->addItem(text,profile.id);
        model_->setItemData(model_->count()-1,text.toHtmlEscaped(),Qt::ToolTipRole);
    }
    const auto index = model_->findData(selected.isEmpty() && threadId_.isEmpty() ? settings.defaultId : selected);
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
    skill_->addItem(skills.isEmpty() ? QStringLiteral("暂无可用技能") : QStringLiteral("技能（可选）"),QString{});
    const auto hint = QStringLiteral("技能是一套可复用的操作说明。选中后随这条消息交给 Codex，普通对话可留空。")
        + (skills.isEmpty() ? QStringLiteral("\n当前项目暂无可用技能，可直接发送消息。") : QString{});
    skill_->setItemData(0,hint,Qt::ToolTipRole);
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
    if (!current(state) || mode.isEmpty()) { schedule(); return; }
    if (creating && model_->count() == 0) { showModels(); return; }
    const auto profile = model_->currentData().toString();
    if (creating && profile.isEmpty()) { chooseThreadModel(); return; }
    const auto apply = [this,mode,creating,project=projectId_,thread=threadId_,profile] {
        const auto now = sessions_.Snapshot();
        if (project != projectId_ || thread != threadId_ || !current(now)) return;
        if (creating) startThread(profile,mode);
        else if (!subAgent_ && !now.value("busy").toBool()) sessions_.SetPermission(mode);
        schedule();
    };
    if (mode != "danger-full-access") { apply(); return; }
    {
        const QSignalBlocker lock(permission_);
        permission_->setCurrentIndex(permission_->findData(mode_));
    }
    auto* box = new QMessageBox(QMessageBox::Warning,QStringLiteral("完全访问权限"),
        QStringLiteral("允许 Codex 在此会话中不受沙箱限制地执行命令、读写本机文件和访问网络？"
                       "操作不再逐项审批，可能影响项目外文件和系统。"),
        QMessageBox::Yes | QMessageBox::Cancel,this);
    box->setObjectName("confirmFullAccess");
    box->setDefaultButton(QMessageBox::Cancel);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->button(QMessageBox::Yes)->setText(QStringLiteral("允许完全访问"));
    box->button(QMessageBox::Cancel)->setText(QStringLiteral("取消"));
    connect(box,&QDialog::finished,this,[apply](int result) { if (result == QMessageBox::Yes) apply(); });
    box->open();
}

void Workspace::send() {
    const auto state = sessions_.Snapshot();
    const auto text = input_->toPlainText();
    if (!current(state) || state.value("busy").toBool() != queueInput_ ||
        !state.value(queueInput_ ? "canQueue" : "canSend").toBool() ||
        projectPending_ || readOnly_ || text.trimmed().isEmpty() ||
        mode_ != state.value("permission").toString() || profileId_ != state.value("profileId").toString()) {
        schedule();
        return;
    }
    auto& draft = drafts_[{projectId_,threadId_}];
    QJsonArray selected;
    if (!draft.skillPath.isEmpty()) {
        for (const auto& value : state.value("skills").toArray()) {
            const auto skill = value.toObject();
            if (skill.value("path") != draft.skillPath || skill.value("name") != draft.skillName) continue;
            selected.append(QJsonObject{{"name",draft.skillName},{"path",draft.skillPath}});
            break;
        }
        if (selected.isEmpty()) {
            status_->setText(QStringLiteral("所选技能不可用，请重新选择或清除技能。"));
            return;
        }
    }
    draft.submitted(state);
    canSend_ = false;
    send_->setEnabled(false);
    if (queueInput_) sessions_.Enqueue(text,selected);
    else sessions_.Send(text,selected);
    schedule();
}
