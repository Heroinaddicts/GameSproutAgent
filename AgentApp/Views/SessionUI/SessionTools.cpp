#include "SessionTools.h"
#include "BoardPage.h"
#include "Workspace.h"
#include "Widgets.h"
#include <QDialog>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QRegularExpression>
#include <QRegularExpressionValidator>
#include <QVBoxLayout>

using namespace UiParts;

namespace {
QString goalTitle(const QString& status) {
    if (status == "active") return QStringLiteral("进行中");
    if (status == "paused") return QStringLiteral("已暂停");
    if (status == "blocked") return QStringLiteral("受阻");
    if (status == "usageLimited") return QStringLiteral("用量受限");
    if (status == "budgetLimited") return QStringLiteral("目标预算受限");
    if (status == "complete") return QStringLiteral("已完成");
    return QStringLiteral("状态未知");
}

// Changes in accounting alone do not invalidate an in-progress edit.
bool sameGoal(const QJsonObject& a,const QJsonObject& b) {
    for (const auto* name : {"threadId","createdAt","objective","status","tokenBudget"})
        if (a.value(name) != b.value(name)) return false;
    return true;
}
}

void Workspace::showSessionTools() {
    const auto state = sessions_.Snapshot();
    if (!sessionTools_->isEnabled() || sessionDialog_ || !current(state) || !canNavigate(state) ||
        state.value("rootUnavailable").toBool() || !state.value("ready").toBool() || subAgent_) return;
    auto* dialog = sessionDialog("sessionToolsDialog",QStringLiteral("目标与协作"));
    auto* layout = new QVBoxLayout(dialog);
    layout->setContentsMargins(16,14,16,14);
    auto* title = label("sectionTitle",threadId_.isEmpty() ? QStringLiteral("当前项目") : selectedTitle_);
    title->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
    layout->addWidget(title);
    toolsPanel_ = new SessionTools(sessions_,threadId_,[this,dialog] {
        return dialogCurrent(dialog,sessions_.Snapshot());
    });
    layout->addWidget(toolsPanel_,1);
    auto* close = button("closeSessionTools",QStringLiteral("关闭"));
    layout->addWidget(close,0,Qt::AlignRight);
    connect(close,&QPushButton::clicked,dialog,&QDialog::reject);
    dialog->resize(610,498);
    dialog->show();
    toolsPanel_->display(state);
    toolsPanel_->openPage(toolsPanel_->currentIndex());
}

SessionTools::SessionTools(ISessionModule& sessions,const QString& thread,std::function<bool()> valid)
    : sessions_(sessions), thread_(thread), valid_(std::move(valid)) {
    setObjectName("sessionToolsTabs");
    buildGoal();
    board_ = new BoardPage(*this);
    addTab(board_,QStringLiteral("消息板"));
    buildHooks();
    if (thread_.isEmpty()) {
        setTabEnabled(0,false);
        setTabEnabled(1,false);
        setCurrentIndex(2);
    }
    connect(this,&QTabWidget::currentChanged,this,&SessionTools::openPage);
}

void SessionTools::request(const QString& method,QJsonObject params,ISessionModule::Reply done) {
    if (!valid_()) return;
    params.insert("threadId",thread_);
    sessions_.NativeAction(method,std::move(params),
        [self=QPointer<SessionTools>(this),done=std::move(done)](QJsonObject result,QString error) {
            if (self && self->valid_()) done(std::move(result),std::move(error));
        });
}

void SessionTools::readBoard(const QString& operation,QJsonObject arguments,ISessionModule::Reply done) {
    request("thread/messageBoard/read",{{"operation",operation},{"arguments",arguments}},
        [done=std::move(done)](QJsonObject reply,QString error) {
            done(reply.value("result").toObject(),std::move(error));
        });
}

void SessionTools::openPage(int index) {
    if (!valid_()) return;
    if (index == 0 && !initialized_ && get_->isEnabled()) goalAction("get");
    if (index == 1) board_->activate();
    if (index == 2 && !hooksOpened_) listHooks();
}

void SessionTools::display(const QJsonObject& state) {
    if (state.value("threadId").toString() != thread_) return;
    refreshGoal(state);
    board_->setAvailable(state.value("canReadBoard").toBool());
    if (currentIndex() == 1) board_->activate();
    showHookRuns(state.value("hookRuns").toArray());
}

void SessionTools::buildGoal() {
    auto* page = new QWidget;
    auto* layout = new QVBoxLayout(page);
    layout->setSpacing(8);
    auto* header = new QHBoxLayout;
    goalState_ = label("goalState");
    header->addWidget(goalState_,1);
    get_ = button("goalRefresh",QStringLiteral("重新读取"));
    header->addWidget(get_);
    layout->addLayout(header);
    goalUsage_ = label("goalUsage");
    goalUsage_->setWordWrap(true);
    layout->addWidget(goalUsage_);
    objective_ = new QPlainTextEdit;
    objective_->setObjectName("goalObjective");
    objective_->setAccessibleName(QStringLiteral("会话目标"));
    objective_->setPlaceholderText(QStringLiteral("描述希望 Codex 最终完成的目标"));
    layout->addWidget(objective_,1);
    auto* budget = new QHBoxLayout;
    budget->addWidget(label("muted",QStringLiteral("目标预算 · tokens")));
    budgetMode_ = choices("goalBudgetMode",QStringLiteral("目标预算操作"));
    budgetMode_->addItem(QStringLiteral("保持不变"),"keep");
    budgetMode_->addItem(QStringLiteral("设置上限"),"set");
    budgetMode_->addItem(QStringLiteral("清除上限"),"clear");
    budget->addWidget(budgetMode_,1);
    budget_ = field("goalBudget",QStringLiteral("正整数"));
    budget_->setAccessibleName(QStringLiteral("预算上限"));
    budget_->setValidator(new QRegularExpressionValidator(QRegularExpression("[1-9][0-9]{0,18}"),budget_));
    budget->addWidget(budget_,1);
    layout->addLayout(budget);
    auto* hint = label("muted",QStringLiteral("目标可跨回合持续。暂停目标不会中断当前回合。停止回合也会请求暂停活动目标。"));
    hint->setWordWrap(true);
    layout->addWidget(hint);
    auto* recovery = new QHBoxLayout;
    resumeReason_ = label("goalResumeReason");
    resumeReason_->setWordWrap(true);
    recovery->addWidget(resumeReason_,1);
    resume_ = button("resumeThread",QStringLiteral("恢复会话…"));
    recovery->addWidget(resume_);
    layout->addLayout(recovery);
    goalNotice_ = label("goalNotice");
    goalNotice_->setWordWrap(true);
    layout->addWidget(goalNotice_);
    auto* actions = new QHBoxLayout;
    clear_ = button("goalClear",QStringLiteral("清除目标…"));
    toggle_ = button("goalToggle",{});
    save_ = button("goalSave",QStringLiteral("保存目标…"),true);
    actions->addWidget(clear_);
    actions->addStretch();
    actions->addWidget(toggle_);
    actions->addWidget(save_);
    layout->addLayout(actions);
    addTab(page,QStringLiteral("会话目标"));
    const auto edit = [this] {
        if (filling_) return;
        editing_ = true;
        refreshGoal(sessions_.Snapshot());
    };
    connect(objective_,&QPlainTextEdit::textChanged,this,[this,edit] {
        if (filling_) return;
        const auto text = objective_->toPlainText().trimmed();
        hasObjective_ = !text.isEmpty();
        objectiveChanged_ = text != original_.value("objective").toString();
        edit();
    });
    connect(budgetMode_,&QComboBox::currentIndexChanged,this,edit);
    connect(budget_,&QLineEdit::textChanged,this,edit);
    connect(get_,&QPushButton::clicked,this,[this] { goalAction("get"); });
    connect(save_,&QPushButton::clicked,this,[this] { goalAction("save"); });
    connect(toggle_,&QPushButton::clicked,this,[this] { goalAction(original_.value("status") == "active" ? "pause" : "resume"); });
    connect(clear_,&QPushButton::clicked,this,[this] { goalAction("clear"); });
    connect(resume_,&QPushButton::clicked,this,[this] { goalAction("load"); });
}

void SessionTools::refreshGoal(const QJsonObject& state,bool reload) {
    if (thread_.isEmpty()) return;
    const auto goal = state.value("goal").toObject();
    const bool known = state.value("goalKnown").toBool() && (goal.isEmpty() || goal.value("threadId") == thread_);
    const bool pending = sending_ || state.value("goalPending").toBool();
    const bool exists = known && !goal.isEmpty();
    const bool active = exists && goal.value("status") == "active";
    if (known && (reload || (!editing_ && (!initialized_ || !sameGoal(original_,goal))))) {
        original_ = goal;
        filling_ = true;
        objective_->setPlainText(goal.value("objective").toString());
        budgetMode_->setCurrentIndex(0);
        budget_->clear();
        filling_ = editing_ = objectiveChanged_ = false;
        hasObjective_ = exists;
        initialized_ = true;
    }
    const auto stateText = !known ? (pending ? QStringLiteral("读取中") : QStringLiteral("未核实")) :
        exists ? goalTitle(goal.value("status").toString()) : QStringLiteral("未设置");
    goalState_->setText(QStringLiteral("目标 · %1      当前回合 · %2").arg(stateText,
        state.value("busy").toBool() ? QStringLiteral("进行中") : QStringLiteral("无活动回合")));
    const auto cap = goal.value("tokenBudget");
    goalUsage_->setText(exists ? QStringLiteral("目标已用 %1 tokens   ·   预算 %2   ·   累计 %3 秒")
        .arg(goal.value("tokensUsed").toInteger()).arg(cap.isDouble() ? QString::number(cap.toInteger()) : QStringLiteral("未设上限"))
        .arg(goal.value("timeUsedSeconds").toInteger()) : QString{});
    goalUsage_->setVisible(exists);
    const bool changed = known && editing_ && !sameGoal(original_,goal);
    const bool set = known && !pending && state.value("canSetGoal").toBool();
    const bool withBudget = budgetMode_->currentData() == "set";
    const bool dirty = objectiveChanged_ || budgetMode_->currentData() != "keep";
    objective_->setReadOnly(!set);
    budgetMode_->setEnabled(set);
    budget_->setVisible(withBudget);
    budget_->setEnabled(set);
    save_->setText(exists ? QStringLiteral("保存目标…") : QStringLiteral("创建并启动…"));
    save_->setEnabled(set && !changed && dirty && hasObjective_ &&
                      (!withBudget || budget_->text().toLongLong() > 0));
    get_->setEnabled(!pending);
    toggle_->setText(active ? QStringLiteral("暂停目标") : QStringLiteral("恢复目标…"));
    toggle_->setVisible(exists);
    toggle_->setEnabled(exists && !pending && !changed && (active ? state.value("canPauseGoal").toBool() : set && !dirty));
    clear_->setEnabled(exists && !pending && !changed && state.value("canClearGoal").toBool());
    const auto reason = state.value("resumeReason").toString();
    resumeReason_->setText(reason);
    resumeReason_->setVisible(!reason.isEmpty());
    resume_->setVisible(state.value("canResumeThread").toBool());
    resume_->setEnabled(!pending);
    const auto error = state.value("goalError").toString();
    if (changed && !pending) goalNotice_->setText(QStringLiteral("目标已变化。请保留编辑内容，重新读取后再操作。"));
    else if (!error.isEmpty()) goalNotice_->setText(error);
}

void SessionTools::goalAction(const QString& action) {
    if (sending_ || !valid_()) return;
    const bool save = action == "save", clear = action == "clear", get = action == "get", load = action == "load";
    const auto state = sessions_.Snapshot();
    const auto baseline = state.value("goal").toObject();
    if (!get && !load && !sameGoal(original_,baseline)) {
        goalNotice_->setText(QStringLiteral("目标已变化，请重新读取。"));
        return;
    }
    QJsonObject params;
    const auto method = get ? "thread/goal/get" : load ? "thread/resume" : clear ? "thread/goal/clear" : "thread/goal/set";
    QString confirm;
    if (clear) confirm = QStringLiteral("确认清除当前会话目标和预算？");
    else if (load) confirm = QStringLiteral("确认恢复此会话？Codex 可能立即继续目标或启动待发消息，产生模型用量。");
    else if (get && editing_) confirm = QStringLiteral("重新读取会丢弃尚未保存的目标编辑，继续吗？");
    else if (save) {
        const auto text = objective_->toPlainText().trimmed();
        if (text.isEmpty()) return;
        if (text != baseline.value("objective").toString()) params.insert("objective",text);
        if (baseline.isEmpty()) params.insert("status","active");
        if (budgetMode_->currentData() == "set") {
            const auto cap = budget_->text().toLongLong();
            if (cap <= 0) return;
            params.insert("tokenBudget",cap);
        } else if (budgetMode_->currentData() == "clear") params.insert("tokenBudget",QJsonValue::Null);
        if (params.isEmpty()) return;
        confirm = QStringLiteral("确认保存目标？Codex 可能立即继续工作并产生模型用量。");
    } else if (!get) {
        params.insert("status",action == "pause" ? "paused" : "active");
        if (action == "resume") confirm = QStringLiteral("确认恢复目标？Codex 可能立即开始新的回合并产生模型用量。");
    }
    const auto apply = [this,action,method,params,baseline,queue=state.value("queueFingerprint"),
                        profile=state.value("profileId"),mode=state.value("permission")] {
        if (!valid_() || sending_) return;
        const auto live = sessions_.Snapshot();
        const auto permission = action == "load" ? "canResumeThread" : action == "clear" ? "canClearGoal" :
            action == "pause" ? "canPauseGoal" : "canSetGoal";
        const bool changed = action == "load" && (live.value("queueFingerprint") != queue ||
            live.value("profileId") != profile || live.value("permission") != mode);
        if (changed || live.value("goalPending").toBool() || (action != "get" && (!live.value(permission).toBool() ||
            !sameGoal(baseline,live.value("goal").toObject())))) {
            goalNotice_->setText(QStringLiteral("会话状态已变化，请重新核对。"));
            return;
        }
        sending_ = true;
        goalNotice_->setText(QStringLiteral("等待 Codex 确认…"));
        refreshGoal(live);
        request(method,params,[this,action](QJsonObject,QString error) {
            sending_ = false;
            goalNotice_->setText(error.isEmpty() ? QStringLiteral("已与 Codex 同步。") : error);
            refreshGoal(sessions_.Snapshot(),error.isEmpty() && (action == "save" || action == "clear" || action == "get"));
        });
    };
    if (confirm.isEmpty()) return apply();
    auto* box = new QMessageBox(QMessageBox::Question,QStringLiteral("会话目标"),confirm,QMessageBox::Yes|QMessageBox::Cancel,this);
    box->setObjectName("confirmGoalAction");
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setDefaultButton(QMessageBox::Cancel);
    box->button(QMessageBox::Yes)->setText(QStringLiteral("确认"));
    box->button(QMessageBox::Cancel)->setText(QStringLiteral("取消"));
    connect(box,&QDialog::finished,this,[apply](int decision) { if (decision == QMessageBox::Yes) apply(); });
    box->open();
}
