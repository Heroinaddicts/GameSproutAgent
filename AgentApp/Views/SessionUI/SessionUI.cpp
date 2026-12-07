#include "SessionUI.h"
#include "IConsoleUI.h"
#include "IProjectModule.h"
#include "ProjectToolPresentation.h"
#include "CommandPresentation.h"
#include "AgentPresentation.h"
#include "SessionDirectoryPresentation.h"
#include "CollaborationPresentation.h"

#include <QAction>
#include <QActionGroup>
#include <QClipboard>
#include <QGuiApplication>
#include <QMenu>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QTextCursor>
#include <utility>

namespace {
QString Speaker(const QString& role) {
    if (role == QStringLiteral("user")) return QStringLiteral("你");
    if (role == QStringLiteral("assistant")) return QStringLiteral("Qwen");
    if (role == QStringLiteral("system")) return QStringLiteral("系统");
    if (role == QStringLiteral("dispatch_receipt")) return QStringLiteral("宿主派单回执");
    return role;
}

void AppendMessage(QTextCursor& cursor, const AgentChatMessage& message, bool first) {
    if (!first) {
        cursor.insertBlock();
        cursor.insertBlock();
    }
    QTextCharFormat heading;
    heading.setFontWeight(QFont::Bold);
    cursor.insertText(Speaker(message.role), heading);
    cursor.insertBlock();
    cursor.insertText(message.text, QTextCharFormat{});
}
}

bool SessionUI::Initialize(AgentApp::AgentViewApi* api) {
    dispatchReceipts_ = api->GetAgentModule<ISessionDispatchReceipts>("SessionModule");
    if (!AgentGetModule(api, budgets_, ContextBudgetModule)) return false;
    if (!AgentGetModule(api, approvals_, ApprovalModule) || !AgentGetModule(api, runs_, AgentRunModule)
        || !AgentGetModule(api, tasks_, AgentTaskModule)) return false;
    if (!AgentGetModule(api, projects_, ProjectModule) || !AgentGetModule(api, sessions_, SessionModule)
        || !AgentGetModule(api, tools_, ToolRunModule)) return false;
    panel_ = new QWidget;
    ui_.setupUi(panel_);
    CreateApprovalMenu();
    ui_.contextBudget->addItem(QStringLiteral("服务默认"), 0);
    for (const int k : {8,16,32,64,128}) ui_.contextBudget->addItem(QStringLiteral("%1K").arg(k),k*1024);
    ui_.contextBudget->setToolTip(QStringLiteral("档位从下一次模型请求生效，包括工具结果回传"));
    QObject::connect(ui_.contextBudget, &QComboBox::currentIndexChanged, panel_, [this] {
        QString error;
        if (!displayedSession_.isEmpty() &&
            !budgets_->SetTarget(displayedSession_, ui_.contextBudget->currentData().toInt(), error, displayedRole_)) {
            RefreshBudget();
            ui_.contextUsage->setText(error);
        }
    });
    ui_.toolHistory->hide();
    ui_.viewCommandButton->hide();
    mounted_ = api->SetCentralPage("SessionUI", panel_);
    if (!mounted_) return false;
    ui_.unsentSelector->hide();
    ui_.recoverUnsentButton->hide();
    QObject::connect(ui_.recoverUnsentButton, &QPushButton::clicked, panel_, [this] { RecoverUnsent(); });
    QObject::connect(ui_.messageInput, &QPlainTextEdit::textChanged, panel_, [this] { UpdateComposerActions(); });
    QObject::connect(ui_.sendButton, &QPushButton::clicked, panel_, [this] { Send(); });
    QObject::connect(ui_.interruptButton, &QPushButton::clicked, panel_, [this] { Interrupt(); });
    auto* submit = new QAction(panel_);
    submit->setShortcuts({QKeySequence(Qt::CTRL | Qt::Key_Return), QKeySequence(Qt::CTRL | Qt::Key_Enter)});
    submit->setShortcutContext(Qt::WidgetWithChildrenShortcut);
    ui_.messageInput->addAction(submit);
    QObject::connect(submit, &QAction::triggered, panel_, [this] {
        if (ui_.sendButton->isEnabled()) Send();
    });
    return true;
}

bool SessionUI::Launch(AgentApp::AgentViewApi* api) {
    if (!AgentGetView(api, console_, ConsoleUI)) return false;
    QObject::connect(ui_.viewCommandButton, &QPushButton::clicked, panel_, [this] {
        if (!commandRequestId_.isEmpty()) console_->ShowCommand(displayedSession_, commandRequestId_);
    });
    runSubscription_ = runs_->Subscribe([this](const QString& id) {
        if (id == displayedSession_) RefreshConversation(sessions_->Conversation(id));
    });
    budgetSubscription_ = budgets_->Subscribe([this](const QString& id) {
        if (id == displayedSession_) RefreshBudget();
    });
    approvalSubscription_ = approvals_->Subscribe([this](const QString& id) {
        if (id != displayedSession_) return;
        const auto state = sessions_->Conversation(id);
        RefreshCommandStatus(state.lastTurnId);
        RefreshConversation(state);
    });
    if (!approvalSubscription_) return false;
    toolSubscription_ = tools_->Subscribe([this](const QString& id) {
        if (displayedSession_ == id) {
            RefreshTools();
            RefreshConversation(sessions_->Conversation(id));
        }
    });
    projectSubscription_ = projects_->Subscribe([this] { RefreshSelection(); });
    sessionSubscription_ = sessions_->Subscribe([this](const QString& id) {
        if (id.isEmpty()) {
            RefreshSelection();
            return;
        }
        const auto state = sessions_->Conversation(id);
        RememberUnsent(id, state);
        if (id == displayedSession_) {
            if (state.busy) RefreshConversation(state);
            else RefreshSelection();
        }
    });
    RefreshSelection();
    return projectSubscription_ && sessionSubscription_ && toolSubscription_ && runSubscription_;
}

void SessionUI::RefreshSelection() {
    const auto projectId = projects_->ActiveProjectId();
    const auto active = sessions_->ActiveSessionId(projectId);
    if (displayedSession_ != active) {
        ui_.approvalModeButton->menu()->hide();
        if (!displayedSession_.isEmpty()) {
            const auto draft = ui_.messageInput->toPlainText();
            if (draft.isEmpty()) drafts_.remove(displayedSession_);
            else drafts_.insert(displayedSession_, draft);
        }
        displayedSession_ = active;
        RefreshCommandStatus(sessions_->Conversation(active).lastTurnId);
        RefreshTools();
        rendered_.clear();
        ui_.messageHistory->clear();
        ui_.messageInput->setPlainText(drafts_.value(active));
        ui_.messageInput->moveCursor(QTextCursor::End);
        RefreshUnsentList();
    }
    QString title = QStringLiteral("对话");
    QString scope;
    auto mode = AgentApprovalMode::Ask;
    for (const auto& session : sessions_->Sessions(projectId)) {
        if (session.id == active) {
            title = session.name;
            displayedRole_ = session.parentSessionId.isEmpty() ? AgentContextRole::ProjectLead : AgentContextRole::ComponentLead;
            scope = QStringLiteral("职责：%1　%2").arg(session.responsibility, SessionDirectoryPresentation::details(session));
            mode = session.approvalMode;
            break;
        }
    }
    ui_.sessionTitle->setText(title);
    ui_.sessionScope->setText(scope);
    ui_.sessionScope->setVisible(!scope.isEmpty());
    ShowApprovalMode(mode);
    RefreshBudget();
    const auto state = active.isEmpty() ? AgentConversation{} : sessions_->Conversation(active);
    RememberUnsent(active, state);
    RefreshConversation(state);
}

void SessionUI::RefreshBudget() {
    const bool selected = !displayedSession_.isEmpty();
    ui_.contextBudget->setEnabled(selected);
    ui_.contextUsage->setVisible(selected);
    const auto s = budgets_->Snapshot(displayedSession_, displayedRole_);
    const QSignalBlocker blocker(ui_.contextBudget);
    ui_.contextBudget->setCurrentIndex(ui_.contextBudget->findData(s.targetTokens));
    QString text = s.targetTokens ? QStringLiteral("有效 %1 · 输出预留 %2").arg(s.effectiveTokens).arg(s.reserveTokens)
                                  : QStringLiteral("使用模型服务窗口");
    if (s.requests || s.lastOutputTokens)
        text += QStringLiteral(" · 最近输入 %1 / 输出 %2").arg(s.lastInputTokens).arg(s.lastOutputTokens);
    ui_.contextUsage->setText(text + (s.lastDecision.isEmpty() ? QString() : QStringLiteral(" · ") + s.lastDecision));
}

void SessionUI::RefreshConversation(const AgentConversation& state) {
    const bool selected = !displayedSession_.isEmpty();
    if (commandTurn_ != state.lastTurnId) RefreshCommandStatus(state.lastTurnId);
    const auto receipts = dispatchReceipts_ ? dispatchReceipts_->DispatchReceipts(displayedSession_) : QList<SessionDispatchReceipt>{};
    if (receipts.isEmpty()) {
        RenderMessages(state.messages);
    } else {
        auto transcript = state.messages;
        for (auto it=receipts.crbegin(); it!=receipts.crend(); ++it) {
            QStringList lines{QStringLiteral("本回合实际派出 %1 单").arg(it->tickets.size())};
            for (const auto& ticket : it->tickets)
                lines << QStringLiteral("#%1 → %2 · %3").arg(ticket.number).arg(ticket.recipient,CollaborationPresentation::state(ticket.status));
            if (!it->unconfirmedRecipients.isEmpty())
                lines << QStringLiteral("未取得工单回执：%1").arg(it->unconfirmedRecipients.join(QStringLiteral("、")));
            transcript.insert(it->afterMessage + 1, AgentChatMessage{"dispatch_receipt",lines.join('\n')});
        }
        RenderMessages(transcript);
    }
    QString status = state.error;
    if (!selected) {
        status = projects_->ActiveProjectId().isEmpty() ? QStringLiteral("请先打开项目工作区。")
                                                        : QStringLiteral("请在左侧新建或选择会话。");
    } else if (status.isEmpty()) {
        const auto activity = turnTools_.constFind(state.lastTurnId);
        int delegated = 0;
        const auto tasks = tasks_->Records(displayedSession_);
        for (const auto& task : tasks)
            if (task.parentTurnId == state.lastTurnId) ++delegated;
        if (state.busy) {
            status = state.canInterrupt ? QStringLiteral("正在等待 Qwen 回复…") : QStringLiteral("正在处理会话…");
            if (delegated) status = AgentPresentation::mainState(state, tasks, runs_->Records(displayedSession_));
            if (activity != turnTools_.cend() && !activity->activeAction.isEmpty())
                status = QStringLiteral("正在%1").arg(activity->activeAction);
            if (!commandActivity_.isEmpty()) status = commandActivity_;
            const auto wait = AgentPresentation::executionWait(state.executionPhase);
            if (!wait.isEmpty()) status = state.waitingGoal.isEmpty() ? wait : wait + " · " + state.waitingGoal;
        } else if (state.queueCancelled) {
            status = QStringLiteral("已取消排队，本次请求尚未送达模型");
        } else if (!state.lastTurnId.isEmpty()) {
            if (state.interrupted) status = QStringLiteral("本轮已停止");
            else if (delegated) status = QStringLiteral("本轮已结束 · %1 个子任务，详情见会话树").arg(delegated);
            else if (!commandSummary_.isEmpty()) status = QStringLiteral("本轮已结束");
            else if (activity == turnTools_.cend()) status = QStringLiteral("本轮已结束 · 无项目文件读取记录");
            else if (!activity->read) {
                if (activity->searched) status = QStringLiteral("本轮已搜索项目，未单独读取文件正文");
                else if (activity->listed) status = QStringLiteral("本轮已列出目录，未读取文件正文");
                else status = QStringLiteral("本轮已结束 · 项目工具未成功执行");
            } else status = QStringLiteral("本轮已结束 · 已读取项目文件");
            if (!commandSummary_.isEmpty()) status += QStringLiteral(" · ") + commandSummary_;
        }
    }
    ui_.sessionStatus->setText(status);
    ui_.sessionStatus->setVisible(!status.isEmpty());
    ui_.viewCommandButton->setVisible(selected && !state.busy && !commandRequestId_.isEmpty());
    ui_.messageInput->setEnabled(selected);
    const bool queued = state.executionPhase == "queued";
    ui_.interruptButton->setText(queued ? QStringLiteral("取消排队") : QStringLiteral("停止"));
    ui_.interruptButton->setEnabled(selected && (queued || state.canInterrupt));
    canSend_ = selected && !state.busy;
    if (!canSend_) ui_.approvalModeButton->menu()->hide();
    ui_.approvalModeButton->setEnabled(canSend_);
    approvalModes_->setEnabled(canSend_);
    UpdateComposerActions();
}

void SessionUI::RefreshCommandStatus(const QString& turnId) {
    commandTurn_ = turnId;
    commandActivity_.clear();
    commandSummary_.clear();
    commandRequestId_.clear();
    if (turnId.isEmpty() || displayedSession_.isEmpty()) return;

    QString thread;
    for (const auto& session : sessions_->Sessions(projects_->ActiveProjectId())) {
        if (session.id == displayedSession_) { thread = session.threadId; break; }
    }
    if (thread.isEmpty()) return;
    QList<ProjectCommandRecord> records;
    for (const auto& r : approvals_->Records(displayedSession_))
        if (r.threadId == thread && r.turnId == turnId) records.append(r);
    if (records.isEmpty()) return;
    commandActivity_ = CommandPresentation::activity(records);

    int executed = 0, nonzero = 0;
    const ProjectCommandRecord* latestCommand = nullptr;
    const ProjectCommandRecord* latestNonzero = nullptr;
    for (const auto& r : std::as_const(records)) {
        // A network checkpoint can share a terminal item. Its exit code confirms execution.
        if (r.kind != "command" && !(r.kind == "network" && r.exitCode)) continue;
        latestCommand = &r;
        if (!r.exitCode) continue;
        ++executed;
        if (*r.exitCode != 0) { ++nonzero; latestNonzero = &r; }
    }
    const auto* detail = latestNonzero ? latestNonzero : latestCommand;
    if (detail) commandRequestId_ = detail->requestId;
    if (executed) {
        commandSummary_ = QStringLiteral("执行 %1 条命令").arg(executed);
        if (nonzero)
            commandSummary_ += QStringLiteral("，%1 条非零退出（最近非零退出码 %2）").arg(nonzero).arg(*latestNonzero->exitCode);
        if (!latestCommand->exitCode)
            commandSummary_ += QStringLiteral(" · 最近命令%1").arg(CommandPresentation::status(*latestCommand));
    } else {
        const auto& r = latestCommand ? *latestCommand : records.last();
        commandSummary_ = (r.kind == "autoReview" ? QString{} : CommandPresentation::operation(r)) + CommandPresentation::status(r);
    }
}

void SessionUI::RefreshTools() {
    const auto records = tools_->Records(displayedSession_);
    turnTools_.clear();
    auto* list = ui_.toolHistory;
    const bool follow = list->verticalScrollBar()->value() >= list->verticalScrollBar()->maximum() - 1;
    const auto runs = runs_->Records(displayedSession_);
    const auto tasks = tasks_->Records(displayedSession_);
    for (qsizetype i = 0; i < records.size(); ++i) {
        const auto& r = records[i];
        auto& activity = turnTools_[r.call.turnId];
        if (r.status == "running") activity.activeAction = ProjectToolPresentation::action(r.call);
        if (r.status == "completed") {
            activity.listed |= r.call.name == "list_directory";
            activity.searched |= r.call.name == "search_text";
            activity.read |= r.call.name == "read_file";
        }
        auto* item = list->item(i);
        if (!item) item = new QListWidgetItem(list);
        item->setText(QStringLiteral("%1 · %2 · %3").arg(AgentPresentation::owner(r.call.threadId, runs, tasks),
                      ProjectToolPresentation::status(r.status), ProjectToolPresentation::action(r.call)));
        item->setData(Qt::UserRole, r.call.callId);
        item->setToolTip(r.summary.toHtmlEscaped().replace('\n', QStringLiteral("<br>")));
    }
    while (list->count() > records.size()) delete list->takeItem(list->count() - 1);
    list->setVisible(!records.isEmpty());
    if (follow) list->scrollToBottom();
}

void SessionUI::RenderMessages(const QList<AgentChatMessage>& messages) {
    // 已显示的前缀沿用原文档，只在切换会话或执行端订正旧记录时重建。
    qsizetype common = 0;
    while (common < rendered_.size() && common < messages.size() &&
           messages[common].role == rendered_[common].role && messages[common].text == rendered_[common].text)
        ++common;
    if (common == rendered_.size() && common == messages.size()) return;

    auto* scroll = ui_.messageHistory->verticalScrollBar();
    const bool follow = scroll->value() >= scroll->maximum() - 1;
    const bool extendsLast = common + 1 == rendered_.size() && common < messages.size() &&
                             messages[common].role == rendered_[common].role &&
                             messages[common].text.startsWith(rendered_[common].text);
    if (common < rendered_.size() && !extendsLast) {
        ui_.messageHistory->clear();
        common = 0;
    }
    QTextCursor cursor(ui_.messageHistory->document());
    cursor.movePosition(QTextCursor::End);
    cursor.beginEditBlock();
    if (extendsLast) {
        cursor.insertText(messages[common].text.mid(rendered_[common].text.size()), QTextCharFormat{});
        ++common;
    }
    for (qsizetype i = common; i < messages.size(); ++i) AppendMessage(cursor, messages[i], i == 0);
    cursor.endEditBlock();
    if (follow) scroll->setValue(scroll->maximum());
    rendered_ = messages;
}

void SessionUI::RememberUnsent(const QString& sessionId, const AgentConversation& state) {
    if (state.unsentText.isEmpty() || state.unsentRevision <= seenUnsentRevision_.value(sessionId)) return;
    seenUnsentRevision_.insert(sessionId, state.unsentRevision);
    auto& messages = unsent_[sessionId];
    if (messages.contains(state.unsentText)) return;
    messages.append(state.unsentText);
    if (sessionId == displayedSession_) RefreshUnsentList();
}

void SessionUI::RefreshUnsentList() {
    auto* box = ui_.unsentSelector;
    box->clear();
    const auto messages = unsent_.value(displayedSession_);
    for (const auto& message : messages) {
        const auto preview = box->fontMetrics().elidedText(message.simplified(), Qt::ElideRight, 320);
        box->addItem(QStringLiteral("未确认送达 · %1").arg(preview));
    }
    if (!messages.isEmpty()) box->setCurrentIndex(box->count() - 1);
    box->setVisible(!messages.isEmpty());
    ui_.recoverUnsentButton->setVisible(!messages.isEmpty());
    UpdateComposerActions();
}

void SessionUI::RecoverUnsent() {
    auto it = unsent_.find(displayedSession_);
    const auto index = ui_.unsentSelector->currentIndex();
    if (it == unsent_.end() || index < 0 || index >= it->size()) return;
    if (!ui_.messageInput->toPlainText().isEmpty()) {
        QGuiApplication::clipboard()->setText(it->at(index));
        return;
    }
    ui_.messageInput->setPlainText(it->takeAt(index));
    if (it->isEmpty()) unsent_.erase(it);
    ui_.messageInput->moveCursor(QTextCursor::End);
    ui_.messageInput->setFocus();
    RefreshUnsentList();
}

void SessionUI::UpdateComposerActions() {
    const auto draft = ui_.messageInput->toPlainText();
    ui_.sendButton->setEnabled(canSend_ && !draft.trimmed().isEmpty());
    if (ui_.unsentSelector->count() > 0)
        ui_.recoverUnsentButton->setText(draft.isEmpty() ? QStringLiteral("恢复到输入框") : QStringLiteral("复制原文"));
}

void SessionUI::Send() {
    const auto id = displayedSession_;
    const auto text = ui_.messageInput->toPlainText();
    if (id.isEmpty() || text.trimmed().isEmpty() || !canSend_) return;
    QString error;
    if (sessions_->Send(id, text, error)) {
        drafts_.remove(id);
        if (displayedSession_ == id) ui_.messageInput->clear();
    } else if (displayedSession_ == id) {
        ui_.sessionStatus->setText(error);
        ui_.sessionStatus->show();
    }
}

void SessionUI::Interrupt() {
    QString error;
    if (!sessions_->Interrupt(displayedSession_, error)) {
        ui_.sessionStatus->setText(error);
        ui_.sessionStatus->show();
    }
}

void SessionUI::Show() { if (panel_) panel_->show(); }
void SessionUI::Hide() { if (panel_) panel_->hide(); }

void SessionUI::Release(AgentApp::AgentViewApi* api) noexcept {
    if (runSubscription_) runs_->Unsubscribe(runSubscription_);
    if (budgetSubscription_) budgets_->Unsubscribe(budgetSubscription_);
    if (approvalSubscription_) approvals_->Unsubscribe(approvalSubscription_);
    if (toolSubscription_) tools_->Unsubscribe(toolSubscription_);
    toolSubscription_ = 0;
    tools_ = nullptr;
    if (projectSubscription_) projects_->Unsubscribe(projectSubscription_);
    if (sessionSubscription_) sessions_->Unsubscribe(sessionSubscription_);
    projectSubscription_ = sessionSubscription_ = 0;
    if (mounted_) api->RemoveCentralPage(panel_);
    else delete panel_;
    mounted_ = false;
    console_ = nullptr;
    canSend_ = false;
    panel_ = nullptr;
    projects_ = nullptr;
    sessions_ = nullptr;
    displayedSession_.clear();
    drafts_.clear();
    unsent_.clear();
    seenUnsentRevision_.clear();
    rendered_.clear();
}
