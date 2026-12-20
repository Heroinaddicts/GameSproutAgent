#include "CollaborationUI.h"
#include "SessionErrorText.h"
#include "DispatchRecordCard.h"
#include "CollaborationPresentation.h"
#include "WorkflowDetails.h"
#include "IAgentTaskModule.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include "SessionDirectoryPresentation.h"

#include <QAction>
#include <QDockWidget>
#include <QInputDialog>
#include <QMessageBox>
#include <QSignalBlocker>
#include <QUuid>

namespace P = CollaborationPresentation;
namespace {
struct WorkProgress { QString owner,label,detail; };
QString progressOwner(const CollaborationRequest& request) {
    const bool atRequester=request.status=="delivered" || request.status=="signed" || request.status=="withdrawn";
    return atRequester ? request.requesterId : request.responderId;
}
WorkProgress progressFor(const CollaborationRequest& request,const ISessionModule& sessions) {
    if (WorkflowPresentation::requesterAction(request, request.requesterId) == "resume")
        return {request.requesterId, QStringLiteral("等待复核解锁"), {}};
    WorkProgress p;
    p.owner=progressOwner(request);
    const auto work=sessions.CollaborationWork(p.owner);
    p.label=request.status=="open" ? QStringLiteral("已派单") : P::requestState(request,work);
    QStringList details;
    for (const auto& w : work) {
        if (w.number!=request.number || w.revision!=request.revision) continue;
        if (w.phase=="blocked" && !w.userStopped && !w.continueBlockReason.isEmpty()) {
            p.label=QStringLiteral("当前无法继续 · ")+P::state(request.status);
            details.append(w.continueBlockReason);
            const auto previous=sessionErrorText(w.detail);
            if (!previous.isEmpty() && previous!=w.continueBlockReason)
                details.append(QStringLiteral("上次执行 · ")+previous);
        } else if ((w.phase=="blocked" || w.phase=="waiting") && !w.detail.isEmpty())
            details.append(w.phase=="blocked" ? sessionErrorText(w.detail) : w.detail);
    }
    p.detail=details.join('\n');
    return p;
}
}

bool CollaborationUI::Initialize(AgentApp::AgentViewApi* api) {
    if (!AgentGetModule(api, projects_, ProjectModule) || !AgentGetModule(api, sessions_, SessionModule)
        || !AgentGetModule(api, tasks_, AgentTaskModule) || !AgentGetModule(api, changes_, ChangeSetModule)
        || !AgentGetModule(api, collaboration_, CollaborationModule)) return false;
    panel_ = new QWidget;
    ui_.setupUi(panel_);
    dock_ = api->AddDock("CollaborationUI", panel_, AgentApp::AgentDockArea::Right);
    if (!dock_) return false;
    Hide();
    SetError({});
    QObject::connect(ui_.collaborationRequests, &QComboBox::activated, panel_, [this] {
        CancelEdit(); ShowDetails(); MarkRead();
    });
    QObject::connect(ui_.showOrderHistory, &QPushButton::clicked, panel_, [this] {
        if (const auto* order = Current()) OpenRecordCard(actorId_, order->number, {}, true);
    });
    QObject::connect(ui_.deliveryVersions, &QComboBox::currentIndexChanged, panel_, [this] { ShowDelivery(); });
    preview_.Bind(*changes_, *ui_.deliveryFiles, *ui_.deliveryPreview, DeliveryPreview::Selection::FirstFile);
    QObject::connect(dock_, &QDockWidget::visibilityChanged, panel_, [this](bool visible) {
        if (visible) ShowDelivery();
        else preview_.Clear();
    });
    const auto bind = [this](QPushButton* button, const QString& action) {
        // A newer delivery can arrive between pressing and releasing the same button.
        QObject::connect(button, &QPushButton::pressed, panel_, [this] {
            const auto* r = Current();
            pressedActor_ = actorId_;
            pressedNumber_ = r ? r->number : 0;
            pressedRevision_ = r ? r->revision : 0;
        });
        QObject::connect(button, &QPushButton::clicked, panel_, [this, action] {
            const auto* r = Current();
            if (pressedActor_ != actorId_ || (action != "create" && (!r
                || pressedNumber_ != r->number || pressedRevision_ != r->revision))) {
                SetError(QStringLiteral("请求已更新，请核对当前版本后再次操作。"));
                return;
            }
            StartAction(action);
        });
    };
    bind(ui_.newCollaboration, "create");
    bind(ui_.withdrawRequest, "withdraw");
    BindWorkflowButton(ui_.workflowAction);
    QObject::connect(ui_.cancelRequestEdit, &QPushButton::clicked, panel_, [this] { CancelEdit(); });
    QObject::connect(ui_.requestRecipient, &QComboBox::currentIndexChanged, panel_, [this](int index) {
        ui_.submitRequest->setEnabled(index >= 0);
    });
    QObject::connect(ui_.submitRequest, &QPushButton::clicked, panel_, [this] { Submit(); });
    return true;
}

bool CollaborationUI::Launch(AgentApp::AgentViewApi*) {
    const auto refreshContext = [this] {
        Refresh();
        if (card_ && card_->isVisible()) {
            const auto p=progressFor(card_->Record(),*sessions_);
            card_->SetProgress(p.label,p.detail);
        }
    };
    projectSub_ = projects_->Subscribe(refreshContext);
    sessionSub_ = sessions_->Subscribe([this,refreshContext](const QString& id) {
        if (id.isEmpty()) { refreshContext(); return; }
        const auto* r = Current();
        if (r && id==progressOwner(*r)) ShowProgress();
        if (card_ && card_->isVisible()) {
            if (sessions_->ActiveSessionId(projectId_)!=actorId_) { card_->reject(); return; }
            const auto& order=card_->Record();
            if (id==progressOwner(order)) {
                const auto p=progressFor(order,*sessions_);
                card_->SetProgress(p.label,p.detail);
            }
        }
    });
    collaborationSub_ = collaboration_->Subscribe([this](const QString& project, qint64 number) {
        if (!number || project != projectId_) return;
        Refresh();
        if (card_ && card_->isVisible() && card_->Number()==number) RefreshCard();
    });
    Refresh();
    return projectSub_ && sessionSub_ && collaborationSub_;
}

const CollaborationRequest* CollaborationUI::Current() const {
    const auto i = ui_.collaborationRequests->currentIndex();
    return i >= 0 && i < records_.size() ? &records_[i] : nullptr;
}

QString CollaborationUI::SessionName(const QString& id) const {
    for (const auto& s : sessions_->Sessions(projectId_))
        if (s.id == id) return s.name;
    return {};
}

void CollaborationUI::Refresh() {
    const auto project = projects_->ActiveProjectId();
    const auto actor = sessions_->ActiveSessionId(project);
    qint64 selected = ui_.collaborationRequests->currentData().toLongLong();
    if (projectId_ != project || actorId_ != actor) {
        if (card_) card_->reject();
        if (projectId_ != project) selected = 0;
        projectId_ = project;
        actorId_ = actor;
        displayedNumber_ = 0;
        preview_.Clear();
        CancelEdit();
    }
    records_ = actor.isEmpty() ? QList<CollaborationRequest>{} : collaboration_->Requests(project, actor);
    ui_.collaborationSession->setText(actor.isEmpty() ? QStringLiteral("选择项目会话") : SessionName(actor));
    RefreshRecipients();
    {
        QSignalBlocker guard(ui_.collaborationRequests);
        ui_.collaborationRequests->clear();
        for (const auto& r : records_)
            ui_.collaborationRequests->addItem(QStringLiteral("#%1 · %2 · %3").arg(r.number).arg(P::direction(r, actor), r.title), r.number);
        int index = ui_.collaborationRequests->findData(selected);
        if (index < 0 && !records_.isEmpty()) index = 0;
        ui_.collaborationRequests->setCurrentIndex(index);
    }
    ShowDetails();
}

void CollaborationUI::ShowDetails() {
    const auto* r = Current();
    const bool requester = r && r->requesterId == actorId_;
    ShowProgress();
    UpdateWorkflowButton(ui_.workflowAction, r);
    ui_.withdrawRequest->setVisible(requester && r->status != "signed" && r->status != "withdrawn");
    ui_.collaborationDetails->clear();
    ui_.showOrderHistory->setVisible(r != nullptr);
    int previous = displayedNumber_ && r && displayedNumber_ == r->number ? ui_.deliveryVersions->currentData().toInt() : 0;
    const int oldLatest = ui_.deliveryVersions->itemData(ui_.deliveryVersions->count() - 1).toInt();
    if (displayedNumber_ != (r ? r->number : 0)) preview_.Clear();
    displayedNumber_ = r ? r->number : 0;
    {
        QSignalBlocker guard(ui_.deliveryVersions);
        ui_.deliveryVersions->clear();
        if (r) {
            QString details = QStringLiteral("#%1  %2\n%3 → %4  ·  %5")
                .arg(r->number).arg(r->title, SessionName(r->requesterId), SessionName(r->responderId), P::state(r->status));
            for (const auto& entry : WorkflowPresentation::details(*r))
                details += QStringLiteral("\n\n") + entry.title + '\n' + entry.body;
            details += QStringLiteral("\n\n验收条件\n") + r->acceptance;
            if (r->parentNumber) details += QStringLiteral("\n\n上游工单 #%1").arg(r->parentNumber);
            if (!r->taskId.isEmpty())
                for (const auto& task : tasks_->Records(r->requesterId))
                    if (task.id == r->taskId) { details += QStringLiteral("\n\n关联任务\n") + task.spec.title; break; }
            ui_.collaborationDetails->setPlainText(details);
            for (const auto& event : r->history) {
                if (event.action == "deliver")
                    ui_.deliveryVersions->addItem(QStringLiteral("交付 R%1").arg(event.deliveryVersion), event.deliveryVersion);
            }
            int index = previous && previous != oldLatest ? ui_.deliveryVersions->findData(previous) : -1;
            ui_.deliveryVersions->setCurrentIndex(index >= 0 ? index : ui_.deliveryVersions->count() - 1);
        }
    }
    ShowDelivery();
}

void CollaborationUI::ShowProgress() {
    const auto* r = Current();
    ui_.collaborationProgress->setVisible(r != nullptr);
    if (!r) return;
    const auto p=progressFor(*r,*sessions_);
    auto text=QStringLiteral("自动协作 · %1 · %2").arg(SessionName(p.owner),p.label);
    if (!p.detail.isEmpty()) text+="\n"+p.detail;
    ui_.collaborationProgress->setText(text);
}

void CollaborationUI::ShowDelivery() {
    const auto* r = Current();
    const int version = ui_.deliveryVersions->currentData().toInt();
    ui_.deliveryVersions->setVisible(version > 0);
    ui_.deliveryNote->setVisible(version > 0);
    QString snapshot, note;
    if (r && version)
        for (const auto& e : r->history) if (e.action == "deliver" && e.deliveryVersion == version) {
            snapshot = e.snapshotId; note = e.note; break;
        }
    ui_.deliveryNote->setPlainText(note);
    if (dock_->isVisible()) preview_.Load(projectId_, snapshot);
}

void CollaborationUI::OpenRecord(const QString& session,qint64 number,const QString& turn) {
    OpenRecordCard(session,number,turn,false);
}

void CollaborationUI::OpenRecordCard(const QString& session,qint64 number,const QString& turn,bool showHistory) {
    if (replayActive_) return;
    if (session.isEmpty() || session!=actorId_ || projects_->ActiveProjectId()!=projectId_ ||
        sessions_->ActiveSessionId(projectId_)!=session) return;
    const auto orders=collaboration_->Requests(projectId_,session);
    for (const auto& order : orders) if (order.number==number) {
        if (!card_) {
            card_=new DispatchRecordCard(dock_->parentWidget()->window(),*changes_);
            BindWorkflowButton(card_->WorkflowButton());
        }
        QString taskTitle;
        if (!order.taskId.isEmpty())
            for (const auto& task : tasks_->Records(order.requesterId))
                if (task.id==order.taskId) { taskTitle=task.spec.title; break; }
        card_->Present(order,SessionName(order.requesterId),SessionName(order.responderId),turn,taskTitle,showHistory);
        UpdateWorkflowButton(card_->WorkflowButton(), &order);
        const auto p=progressFor(order,*sessions_);
        card_->SetProgress(p.label,p.detail);
        card_->open();
        MarkRead(order);
        return;
    }
}

void CollaborationUI::RefreshCard() {
    for (const auto& order : records_) if (order.number==card_->Number()) {
        card_->UpdateRecord(order);
        UpdateWorkflowButton(card_->WorkflowButton(), &order);
        const auto p=progressFor(order,*sessions_);
        card_->SetProgress(p.label,p.detail);
        return;
    }
    card_->reject();
}

const CollaborationRequest* CollaborationUI::ButtonOrder(QPushButton* button) const {
    if (replayActive_ || !button->isVisible()) return nullptr;
    return button == ui_.workflowAction ? Current() : &card_->Record();
}

void CollaborationUI::UpdateWorkflowButton(QPushButton* button, const CollaborationRequest* order) {
    const auto action = order ? WorkflowPresentation::requesterAction(*order, actorId_) : QString{};
    button->setVisible(!action.isEmpty());
    if (action == "resume") {
        button->setText(QStringLiteral("复核解锁"));
        button->setToolTip(QStringLiteral("说明复核结论和新的修复思路，允许继续调试。"));
    } else if (action == "sync") {
        button->setText(QStringLiteral("同步规格"));
        button->setToolTip(QStringLiteral("将签收版本同步到 AgentApp 的项目规格记录。"));
    } else if (action == "archive") {
        button->setText(QStringLiteral("归档变更"));
        button->setToolTip(QStringLiteral("在项目规格记录中归档已同步的签收版本。"));
    }
}

void CollaborationUI::BindWorkflowButton(QPushButton* button) {
    QObject::connect(button, &QPushButton::pressed, panel_, [this, button] {
        const auto* order = ButtonOrder(button);
        pressedWorkflow_ = order ? *order : CollaborationRequest{};
    });
    QObject::connect(button, &QPushButton::clicked, panel_, [this, button] {
        const auto expected = pressedWorkflow_;
        pressedWorkflow_ = {};
        const auto action = WorkflowPresentation::requesterAction(expected, actorId_);
        if (action.isEmpty() || !ButtonOrder(button)) return;
        if (action == "resume") {
            auto* dialog = new QInputDialog(button->window());
            dialog->setAttribute(Qt::WA_DeleteOnClose);
            dialog->setWindowTitle(QStringLiteral("复核工单 #%1").arg(expected.number));
            dialog->setLabelText(QStringLiteral("三次修复后仍未通过验证。请说明复核结论和下一步方案。"));
            dialog->setOption(QInputDialog::UsePlainTextEditForTextInput);
            dialog->setOkButtonText(QStringLiteral("解锁调试"));
            dialog->setCancelButtonText(QStringLiteral("取消"));
            QObject::connect(dialog, &QInputDialog::textValueSelected, button, [this, button, expected](const QString& reason) {
                Advance(button, expected, reason.trimmed());
            });
            dialog->open();
        } else if (action == "archive") {
            auto* dialog = new QMessageBox(QMessageBox::Question, QStringLiteral("归档变更"),
                QStringLiteral("将工单 #%1 的交付 R%2 归档到 AgentApp 项目规格记录？").arg(expected.number).arg(expected.deliveryVersion),
                QMessageBox::Ok | QMessageBox::Cancel, button->window());
            dialog->setAttribute(Qt::WA_DeleteOnClose);
            dialog->button(QMessageBox::Ok)->setText(QStringLiteral("归档变更"));
            dialog->button(QMessageBox::Cancel)->setText(QStringLiteral("取消"));
            dialog->setDefaultButton(QMessageBox::Cancel);
            QObject::connect(dialog, &QMessageBox::finished, button, [this, button, expected](int result) {
                if (result == QMessageBox::Ok) Advance(button, expected, {});
            });
            dialog->open();
        } else Advance(button, expected, {});
    });
}

void CollaborationUI::Advance(QPushButton* button, const CollaborationRequest& expected, const QString& reason) {
    const auto* order = ButtonOrder(button);
    if (!order || projects_->ActiveProjectId() != expected.projectId ||
        sessions_->ActiveSessionId(expected.projectId) != expected.requesterId) return;
    const auto action = WorkflowPresentation::requesterAction(expected, actorId_);
    QString error;
    // Workflow steps do not increment the delivery revision. Check both before acting on a dialog.
    if (action.isEmpty() || order->number != expected.number || order->revision != expected.revision ||
        order->workflow != expected.workflow) {
        error = QStringLiteral("工单已更新，请核对当前步骤后重试。");
    } else if (action == "resume" && reason.isEmpty()) {
        error = QStringLiteral("请填写复核结论和下一步方案。");
    } else {
        QJsonObject data;
        if (action == "resume") data["reason"] = reason;
        CollaborationRequest result;
        SetError({});
        if (collaboration_->AdvanceWorkflow(expected.projectId, expected.requesterId, expected.number, expected.revision,
                                            action, data, result, error)) return;
    }
    if (button == ui_.workflowAction) SetError(error);
    else {
        auto* message = new QMessageBox(QMessageBox::Warning, QStringLiteral("无法推进工单"), error, QMessageBox::Ok, card_);
        message->setAttribute(Qt::WA_DeleteOnClose);
        message->setTextFormat(Qt::PlainText);
        message->open();
    }
}

void CollaborationUI::Inspect(const QString& sessionId, qint64 number) {
    if (replayActive_) return;
    Refresh();
    if (actorId_.isEmpty() || sessionId != actorId_) return;
    const int index = ui_.collaborationRequests->findData(number);
    if (index < 0) return;
    CancelEdit();
    ui_.collaborationRequests->setCurrentIndex(index);
    ShowDetails(); Show();
}

void CollaborationUI::MarkRead() {
    const auto* r = Current();
    if (r) MarkRead(*r);
}
void CollaborationUI::MarkRead(const CollaborationRequest& request) {
    if (replayActive_) return;
    const auto number = request.number;
    const auto events = request.history; // Acknowledge may synchronously rebuild the view.
    for (const auto& e : events) if (e.actorId != actorId_ && !e.received) {
        QString error;
        if (!collaboration_->Acknowledge(projectId_, actorId_, number, e.revision, error)) { SetError(error); return; }
    }
}

void CollaborationUI::RefreshRecipients() {
    auto* recipients = ui_.requestRecipient;
    const auto selected = recipients->currentData();
    const QSignalBlocker guard(recipients);
    recipients->clear();
    if (!actorId_.isEmpty()) {
        for (const auto& s : sessions_->Sessions(projectId_)) {
            if (s.id == actorId_ || s.parentSessionId.isEmpty()) continue;
            const auto label = s.relativeDirectories.size() > 1
                ? QStringLiteral("%1 · %2").arg(s.name, SessionDirectoryPresentation::summary(s)) : s.name;
            recipients->addItem(label, s.id);
            recipients->setItemData(recipients->count() - 1,
                QStringLiteral("职责：%1\n%2").arg(s.responsibility, SessionDirectoryPresentation::details(s))
                    .toHtmlEscaped().replace('\n', QStringLiteral("<br>")), Qt::ToolTipRole);
        }
    }
    // Never redirect an open request to a different person when the roster changes.
    if (editing_ == "create") recipients->setCurrentIndex(recipients->findData(selected));
    ui_.submitRequest->setEnabled(recipients->currentIndex() >= 0);
    const auto reason = actorId_.isEmpty() ? QStringLiteral("请先选择项目会话。")
        : !recipients->count() ? QStringLiteral("暂无可接单的其他职责会话。请在本项目中添加职责会话，主会话负责协调和验收。")
        : QString{};
    ui_.recipientHint->setText(reason);
    ui_.recipientHint->setVisible(!reason.isEmpty());
    ui_.newCollaboration->setEnabled(reason.isEmpty() && editing_.isEmpty());
    ui_.newCollaboration->setToolTip(reason);
    ui_.newCollaboration->setAccessibleDescription(reason);
}

void CollaborationUI::StartAction(const QString& action) {
    if (replayActive_) return;
    const auto* r = Current();
    if (actorId_.isEmpty() || (action == "create" ? !ui_.requestRecipient->count() : !r)) return;
    editing_ = action;
    editingNumber_ = action == "create" ? 0 : r->number;
    editingRevision_ = action == "create" ? 0 : r->revision;
    operationId_ = QUuid::createUuid().toString(QUuid::WithoutBraces);
    SetError({});
    if (action == "withdraw") { Submit(); return; }
    ui_.requestTitle->clear();
    ui_.requestNote->clear();
    ui_.requestRecipient->setPlaceholderText(QStringLiteral("请选择接单的职责会话"));
    ui_.requestRecipient->setCurrentIndex(0);
    ui_.dependentTask->clear();
    ui_.dependentTask->addItem(QStringLiteral("无关联任务"), QString());
    for (const auto& task : tasks_->Records(actorId_)) ui_.dependentTask->addItem(task.spec.title, task.id);
    ui_.composeTitle->setText(QStringLiteral("从 %1 发起请求").arg(SessionName(actorId_)));
    ui_.submitRequest->setText(P::action(action));
    ui_.collaborationRequests->setEnabled(false); ui_.newCollaboration->setEnabled(false);
    ui_.collaborationPages->setCurrentWidget(ui_.composePage);
    ui_.requestTitle->setFocus();
}

void CollaborationUI::CancelEdit() {
    editing_.clear();
    ui_.collaborationPages->setCurrentWidget(ui_.requestPage);
    ui_.collaborationRequests->setEnabled(true);
    ui_.newCollaboration->setEnabled(ui_.requestRecipient->count() > 0);
    SetError({});
}

void CollaborationUI::Submit() {
    if (replayActive_ || editing_.isEmpty()) return;
    if (projectId_ != projects_->ActiveProjectId() || actorId_ != sessions_->ActiveSessionId(projectId_)) { Refresh(); return; }
    CollaborationRequest result;
    QString error;
    const auto note = ui_.requestNote->toPlainText().trimmed();
    bool ok;
    if (editing_ == "create") {
        ok = collaboration_->Create(projectId_, actorId_, ui_.requestRecipient->currentData().toString(),
            ui_.requestTitle->text().trimmed(), note, ui_.dependentTask->currentData().toString(), operationId_, result, error);
    } else {
        ok = collaboration_->Apply(projectId_, actorId_, editingNumber_, editingRevision_, "withdraw", {}, {}, operationId_, result, error);
    }
    if (!ok) { SetError(error); return; }
    Inspect(actorId_, result.number);
}

void CollaborationUI::SetError(const QString& error) {
    ui_.collaborationError->setText(error);
    ui_.collaborationError->setVisible(!error.isEmpty());
}

void CollaborationUI::SetReplayActive(bool active) {
    if (!dock_ || replayActive_ == active) return;
    replayActive_ = active;
    dock_->toggleViewAction()->setEnabled(!active);
    panel_->setEnabled(!active);
    if (active) {
        pressedActor_.clear();
        Hide();
        if (card_) card_->reject();
    }
}

void CollaborationUI::Show() {
    if (replayActive_) return;
    if (dock_) { dock_->show(); dock_->raise(); }
    MarkRead();
}
void CollaborationUI::Hide() {
    if (dock_) dock_->hide();
}

void CollaborationUI::Release(AgentApp::AgentViewApi* api) noexcept {
    if (collaborationSub_) collaboration_->Unsubscribe(collaborationSub_);
    if (sessionSub_) sessions_->Unsubscribe(sessionSub_);
    if (projectSub_) projects_->Unsubscribe(projectSub_);
    delete card_; card_=nullptr;
    if (dock_) api->RemoveDock(dock_); else delete panel_;
    panel_ = nullptr; dock_ = nullptr;
}
