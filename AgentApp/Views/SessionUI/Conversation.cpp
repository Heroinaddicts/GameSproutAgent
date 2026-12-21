#include "Workspace.h"
#include "Widgets.h"
#include "RequestPanel.h"
#include "InputComposition.h"
#include "Transcript.h"
#include "IModelSettings.h"
#include "ISessionModule.h"

#include <QAbstractItemView>
#include <QCheckBox>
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
    activityPanel_ = new QWidget;
    activityPanel_->setObjectName("agentActivityPanel");
    activityPanel_->setAttribute(Qt::WA_StyledBackground);
    auto* panel = new QVBoxLayout(activityPanel_);
    panel->setContentsMargins(12,7,12,7);
    panel->setSpacing(5);
    auto* heading = new QHBoxLayout;
    heading->addWidget(label("activityHeading",QStringLiteral("正在做什么")));
    activityState_ = label("agentActivityState");
    activityState_->setAlignment(Qt::AlignRight|Qt::AlignVCenter);
    activityState_->setWordWrap(true);
    heading->addWidget(activityState_,1);
    panel->addLayout(heading);
    activities_ = new QTextBrowser;
    activities_->setObjectName("agentActivities");
    activities_->setMinimumSize(80,36);
    activities_->setOpenLinks(false);
    activities_->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    activities_->document()->setDocumentMargin(0);
    panel->addWidget(activities_);
    layout->addWidget(activityPanel_);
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
    steer_ = button("steerButton",QStringLiteral("补充本轮"));
    enqueue_ = button("enqueueButton",QStringLiteral("排到下轮"));
    steer_->setToolTip(QStringLiteral("把输入框的文字补充给正在执行的回合"));
    enqueue_->setToolTip(QStringLiteral("加入当前会话的原生消息队列"));
    row->addWidget(steer_);
    row->addWidget(enqueue_);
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
    skill_ = choices("sessionSkill",QStringLiteral("仅本次发送的技能"));
    skill_->addItem(QStringLiteral("技能"),QString{});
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
    connect(steer_,&QPushButton::clicked,this,[this] { supplement(false); });
    connect(enqueue_,&QPushButton::clicked,this,[this] { supplement(true); });
    connect(plan_,&QCheckBox::clicked,this,[this](bool enabled) {
        const auto state = sessions_.Snapshot();
        if (current(state) && !readOnly_ && !state.value("busy").toBool() && state.value("canSend").toBool())
            sessions_.SetPlanMode(enabled);
        render();
    });
    connect(queue_,&QComboBox::currentIndexChanged,this,[this] {
        queue_->setToolTip(queue_->currentData(Qt::ToolTipRole).toString());
    });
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
        updateInputActions();
    });
}

void Workspace::updateInputActions() {
    const bool text = !input_->toPlainText().trimmed().isEmpty();
    send_->setEnabled(canSend_ && text);
    steer_->setEnabled(canSteer_ && text && skill_->currentIndex() <= 0);
    enqueue_->setEnabled(canQueue_ && text && skill_->currentIndex() <= 0);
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
        const auto text = row.value("text").toString();
        const int i = queue_->count();
        queue_->addItem(QStringLiteral("%1 / %2    %3").arg(i+1).arg(queued.size()).arg(text.simplified().left(160)),
                        row.value("id").toString());
        queue_->setItemData(i,text.toHtmlEscaped(),Qt::ToolTipRole);
    }
    if (const int i = queue_->findData(selected); i >= 0) queue_->setCurrentIndex(i);
    queue_->setToolTip(queue_->currentData(Qt::ToolTipRole).toString());
    queue_->view()->setMaximumWidth(qMax(220,conversation_->width()-40));
}

void Workspace::supplement(bool queue) {
    const auto state = sessions_.Snapshot();
    const auto text = input_->toPlainText();
    if (!current(state) || readOnly_ || projectPending_ || text.trimmed().isEmpty() || skill_->currentIndex() > 0 ||
        !state.value(queue ? "canQueue" : "canSteer").toBool() ||
        state.value("permission") != mode_ || state.value("profileId") != profileId_) { schedule(); return; }
    drafts_[{projectId_,threadId_}].submitted(state);
    canSteer_ = canQueue_ = false;
    updateInputActions();
    if (queue) sessions_.Enqueue(text);
    else sessions_.Steer(text);
    schedule();
}

void Workspace::updateActivities(const QJsonObject& row, bool busy, bool ready) {
    activityPanel_->setVisible(!row.isEmpty());
    if (row.isEmpty()) {
        activityId_.clear();
        activities_->clear();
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
        lines << QStringLiteral("<b style='color:#18684a'>%1</b>&nbsp;&nbsp;%2")
                     .arg(title,detail);
    }
    if (!progress.isEmpty()) lines << QStringLiteral("<b>最近进展</b>&nbsp;&nbsp;") +
        progress.toHtmlEscaped().replace('\n',"<br>");
    const auto html = lines.join("<br>");
    activities_->setVisible(!html.isEmpty());
    if (activityId_ == threadId_ && html == activityText_) return;
    const int y = activityId_ == threadId_ ? activities_->verticalScrollBar()->value() : 0;
    activityId_ = threadId_;
    activityText_ = html;
    activities_->setHtml(html);
    activities_->setMaximumHeight(qBound(48,int(lines.size()+1)*activities_->fontMetrics().lineSpacing()+6,144));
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
    skill_->addItem(QStringLiteral("技能"),QString{});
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
        skill_->setItemData(index,(skill.value("description").toString()+"\n"+path).toHtmlEscaped(),Qt::ToolTipRole);
        if (draft.skillPath == path && draft.skillName == name) selected = index;
    }
    if (!draft.skillPath.isEmpty() && !selected) {
        selected = skill_->count();
        skill_->addItem(QStringLiteral("技能已失效，请重选"),draft.skillPath);
        skill_->setItemData(selected,draft.skillName,Qt::UserRole+1);
    }
    skill_->setCurrentIndex(selected);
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
    if (!current(state) || !state.value("canSend").toBool() || readOnly_ || text.trimmed().isEmpty() ||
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
    sessions_.Send(text,selected);
    schedule();
}
