#include "SessionUI.h"
#include "IProjectModule.h"

#include <QAction>
#include <QClipboard>
#include <QGuiApplication>
#include <QScrollBar>
#include <QTextCursor>

namespace {
QString Speaker(const QString& role) {
    if (role == QStringLiteral("user")) return QStringLiteral("你");
    if (role == QStringLiteral("assistant")) return QStringLiteral("Qwen");
    if (role == QStringLiteral("system")) return QStringLiteral("系统");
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
    if (!AgentGetModule(api, projects_, ProjectModule) || !AgentGetModule(api, sessions_, SessionModule)) return false;
    panel_ = new QWidget;
    ui_.setupUi(panel_);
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

bool SessionUI::Launch(AgentApp::AgentViewApi*) {
    projectSubscription_ = projects_->Subscribe([this] { RefreshSelection(); });
    sessionSubscription_ = sessions_->Subscribe([this](const QString& id) {
        if (id.isEmpty()) {
            RefreshSelection();
            return;
        }
        const auto state = sessions_->Conversation(id);
        RememberUnsent(id, state);
        if (id == displayedSession_) RefreshConversation(state);
    });
    RefreshSelection();
    return projectSubscription_ && sessionSubscription_;
}

void SessionUI::RefreshSelection() {
    const auto projectId = projects_->ActiveProjectId();
    const auto active = sessions_->ActiveSessionId(projectId);
    if (displayedSession_ != active) {
        if (!displayedSession_.isEmpty()) {
            const auto draft = ui_.messageInput->toPlainText();
            if (draft.isEmpty()) drafts_.remove(displayedSession_);
            else drafts_.insert(displayedSession_, draft);
        }
        displayedSession_ = active;
        rendered_.clear();
        ui_.messageHistory->clear();
        ui_.messageInput->setPlainText(drafts_.value(active));
        ui_.messageInput->moveCursor(QTextCursor::End);
        RefreshUnsentList();
    }
    QString title = QStringLiteral("对话");
    for (const auto& session : sessions_->Sessions(projectId)) {
        if (session.id == active) {
            title = session.name;
            break;
        }
    }
    ui_.sessionTitle->setText(title);
    const auto state = active.isEmpty() ? AgentConversation{} : sessions_->Conversation(active);
    RememberUnsent(active, state);
    RefreshConversation(state);
}

void SessionUI::RefreshConversation(const AgentConversation& state) {
    const bool selected = !displayedSession_.isEmpty();
    RenderMessages(state.messages);
    QString status = state.error;
    if (!selected) {
        status = projects_->ActiveProjectId().isEmpty() ? QStringLiteral("请先打开项目工作区。")
                                                        : QStringLiteral("请在左侧新建或选择会话。");
    } else if (status.isEmpty() && state.busy) {
        status = state.canInterrupt ? QStringLiteral("正在等待 Qwen 回复…") : QStringLiteral("正在处理会话…");
    }
    ui_.sessionStatus->setText(status);
    ui_.sessionStatus->setVisible(!status.isEmpty());
    ui_.messageInput->setEnabled(selected);
    ui_.interruptButton->setEnabled(selected && state.canInterrupt);
    canSend_ = selected && !state.busy;
    UpdateComposerActions();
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
    if (projectSubscription_) projects_->Unsubscribe(projectSubscription_);
    if (sessionSubscription_) sessions_->Unsubscribe(sessionSubscription_);
    projectSubscription_ = sessionSubscription_ = 0;
    if (mounted_) api->RemoveCentralPage(panel_);
    else delete panel_;
    mounted_ = false;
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
