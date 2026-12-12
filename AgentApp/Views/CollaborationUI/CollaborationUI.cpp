#include "CollaborationUI.h"
#include "SessionErrorText.h"
#include "DispatchRecordCard.h"
#include "CollaborationPresentation.h"
#include "IAgentTaskModule.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include "SessionDirectoryPresentation.h"

#include <QAction>
#include <QDockWidget>
#include <QSignalBlocker>
#include <QUuid>

namespace P = CollaborationPresentation;
namespace {
struct WorkProgress { QString owner,label,detail; };
WorkProgress progressFor(const CollaborationRequest& request,const ISessionModule& sessions) {
    const bool atRequester=request.status=="delivered" || request.status=="signed" || request.status=="withdrawn";
    WorkProgress p;
    p.owner=atRequester ? request.requesterId : request.responderId;
    const auto work=sessions.CollaborationWork(p.owner);
    p.label=request.status=="open" ? QStringLiteral("已派单") : P::requestState(request,work);
    QStringList details;
    for (const auto& w : work)
        if (w.number==request.number && w.revision==request.revision && (w.phase=="blocked" || w.phase=="waiting") && !w.detail.isEmpty())
            details.append(w.phase=="blocked" ? sessionErrorText(w.detail) : w.detail);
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
    QObject::connect(ui_.deliveryFiles, &QComboBox::currentIndexChanged, panel_, [this] { ShowFile(); });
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
    QObject::connect(ui_.cancelRequestEdit, &QPushButton::clicked, panel_, [this] { CancelEdit(); });
    QObject::connect(ui_.submitRequest, &QPushButton::clicked, panel_, [this] { Submit(); });
    return true;
}

bool CollaborationUI::Launch(AgentApp::AgentViewApi*) {
    projectSub_ = projects_->Subscribe([this] { Refresh(); });
    sessionSub_ = sessions_->Subscribe([this](const QString& id) {
        if (id.isEmpty()) { Refresh(); return; }
        const auto* r = Current();
        if (r && (id == r->requesterId || id == r->responderId)) ShowProgress();
        if (card_ && card_->isVisible()) {
            if (sessions_->ActiveSessionId(projectId_)!=actorId_) { card_->reject(); return; }
            for (const auto& order : records_) if (order.number==card_->Number() && (id==order.requesterId || id==order.responderId)) {
                const auto p=progressFor(order,*sessions_);
                card_->SetProgress(p.label,p.detail);
                break;
            }
        }
    });
    collaborationSub_ = collaboration_->Subscribe([this](const QString& project, qint64 number) {
        if (project != projectId_) return;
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
        loadedSnapshot_.clear();
        files_.clear();
        CancelEdit();
    }
    records_ = actor.isEmpty() ? QList<CollaborationRequest>{} : collaboration_->Requests(project, actor);
    ui_.collaborationSession->setText(actor.isEmpty() ? QStringLiteral("选择项目会话") : SessionName(actor));
    const bool canCreate = !actor.isEmpty() && sessions_->Sessions(project).size() > 1;
    ui_.newCollaboration->setEnabled(canCreate && editing_.isEmpty());
    ui_.newCollaboration->setToolTip(canCreate ? QString() : QStringLiteral("在同一个项目中创建并选择会话，至少需要两个会话"));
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
    ui_.withdrawRequest->setVisible(requester && r->status != "signed" && r->status != "withdrawn");
    ui_.collaborationDetails->clear();
    ui_.showOrderHistory->setVisible(r != nullptr);
    int previous = displayedNumber_ && r && displayedNumber_ == r->number ? ui_.deliveryVersions->currentData().toInt() : 0;
    const int oldLatest = ui_.deliveryVersions->itemData(ui_.deliveryVersions->count() - 1).toInt();
    displayedNumber_ = r ? r->number : 0;
    {
        QSignalBlocker guard(ui_.deliveryVersions);
        ui_.deliveryVersions->clear();
        if (r) {
            QString details = QStringLiteral("#%1  %2\n%3 → %4  ·  %5\n\n验收条件\n%6")
                .arg(r->number).arg(r->title, SessionName(r->requesterId), SessionName(r->responderId), P::state(r->status), r->acceptance);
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
    if (snapshot != loadedSnapshot_ || (snapshot.isEmpty() && ui_.deliveryFiles->count())) {
        loadedSnapshot_ = snapshot;
        QString error;
        files_ = snapshot.isEmpty() ? QList<ChangeSetFile>{} : changes_->Files(projectId_, snapshot, error);
        QSignalBlocker guard(ui_.deliveryFiles);
        ui_.deliveryFiles->clear();
        for (const auto& file : files_) ui_.deliveryFiles->addItem(file.path);
        if (!error.isEmpty()) {
            loadedSnapshot_.clear(); SetError(error);
        }
    }
    ui_.deliveryFiles->setVisible(!files_.isEmpty());
    ui_.deliveryPreview->setVisible(!files_.isEmpty());
    ShowFile();
}

void CollaborationUI::ShowFile() {
    const auto i = ui_.deliveryFiles->currentIndex();
    if (i < 0 || i >= files_.size()) { ui_.deliveryPreview->clear(); return; }
    ShowArchivedFile(*ui_.deliveryPreview,files_[i]);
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
        if (!card_) card_=new DispatchRecordCard(dock_->parentWidget()->window(),*changes_);
        QString taskTitle;
        if (!order.taskId.isEmpty())
            for (const auto& task : tasks_->Records(order.requesterId))
                if (task.id==order.taskId) { taskTitle=task.spec.title; break; }
        card_->Present(order,SessionName(order.requesterId),SessionName(order.responderId),turn,taskTitle,showHistory);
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
        const auto p=progressFor(order,*sessions_);
        card_->SetProgress(p.label,p.detail);
        return;
    }
    card_->reject();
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

void CollaborationUI::StartAction(const QString& action) {
    if (replayActive_) return;
    const auto* r = Current();
    if (actorId_.isEmpty() || (action != "create" && !r)) return;
    editing_ = action;
    editingNumber_ = action == "create" ? 0 : r->number;
    editingRevision_ = action == "create" ? 0 : r->revision;
    operationId_ = QUuid::createUuid().toString(QUuid::WithoutBraces);
    SetError({});
    if (action == "withdraw") { Submit(); return; }
    ui_.requestTitle->clear();
    ui_.requestNote->clear();
    ui_.requestRecipient->clear();
    for (const auto& s : sessions_->Sessions(projectId_)) {
        if (s.id == actorId_) continue;
        const auto label = s.relativeDirectories.size() > 1
            ? QStringLiteral("%1 · %2").arg(s.name, SessionDirectoryPresentation::summary(s)) : s.name;
        ui_.requestRecipient->addItem(label, s.id);
        ui_.requestRecipient->setItemData(ui_.requestRecipient->count() - 1,
            QStringLiteral("职责：%1\n%2").arg(s.responsibility, SessionDirectoryPresentation::details(s))
                .toHtmlEscaped().replace('\n', QStringLiteral("<br>")), Qt::ToolTipRole);
    }
    ui_.dependentTask->clear();
    ui_.dependentTask->addItem(QStringLiteral("无关联任务"), QString());
    for (const auto& task : tasks_->Records(actorId_)) ui_.dependentTask->addItem(task.spec.title, task.id);
    ui_.requestNote->setPlaceholderText(QStringLiteral("验收条件"));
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
    ui_.newCollaboration->setEnabled(!actorId_.isEmpty() && sessions_->Sessions(projectId_).size() > 1);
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
