#include "CollaborationUI.h"
#include "CollaborationPresentation.h"
#include "IAgentTaskModule.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include "SessionDirectoryPresentation.h"

#include <QDateTime>
#include <QDockWidget>
#include <QSignalBlocker>
#include <QUuid>

namespace P = CollaborationPresentation;

bool CollaborationUI::Initialize(AgentApp::AgentViewApi* api) {
    if (!AgentGetModule(api, projects_, ProjectModule) || !AgentGetModule(api, sessions_, SessionModule)
        || !AgentGetModule(api, tasks_, AgentTaskModule) || !AgentGetModule(api, changes_, ChangeSetModule)
        || !AgentGetModule(api, collaboration_, CollaborationModule)) return false;
    panel_ = new QWidget;
    ui_.setupUi(panel_);
    dock_ = api->AddDock("CollaborationUI", panel_, AgentApp::AgentDockArea::Right);
    if (!dock_) return false;
    timeline_ = new QPlainTextEdit;
    timeline_->setObjectName("collaborationTimeline");
    timeline_->setWindowTitle(QStringLiteral("协作时间线"));
    timeline_->setAccessibleName(timeline_->windowTitle());
    timeline_->setPlaceholderText(QStringLiteral("选择请求查看收件、交付和签收记录"));
    timeline_->setReadOnly(true);
    timelineDock_ = api->AddDock("CollaborationTimeline", timeline_, AgentApp::AgentDockArea::Bottom);
    if (!timelineDock_) return false;
    Hide();
    SetError({});
    QObject::connect(ui_.collaborationRequests, &QComboBox::activated, panel_, [this] {
        CancelEdit(); ShowDetails(); MarkRead();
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
    bind(ui_.acceptRequest, "accept");
    bind(ui_.deliverRequest, "deliver");
    bind(ui_.returnRequest, "return");
    bind(ui_.signRequest, "sign");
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
        if (automatic_ && r && (id == r->requesterId || id == r->responderId)) ShowProgress();
    });
    collaborationSub_ = collaboration_->Subscribe([this](const QString& project, qint64) {
        if (project == projectId_) Refresh();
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
    const bool responder = r && r->responderId == actorId_;
    automatic_ = false;
    if (r) {
        const auto sessions = sessions_->Sessions(projectId_);
        bool fromMain = false, toChild = false;
        for (const auto& s : sessions) {
            if (s.id == r->requesterId) fromMain = s.parentSessionId.isEmpty();
            if (s.id == r->responderId) toChild = s.parentSessionId == r->requesterId;
        }
        automatic_ = fromMain && toChild;
    }
    ShowProgress();
    ui_.acceptRequest->setVisible(!automatic_ && responder && r->status == "open");
    ui_.deliverRequest->setVisible(!automatic_ && responder && (r->status == "accepted" || r->status == "returned"));
    ui_.returnRequest->setVisible(!automatic_ && requester && r->status == "delivered");
    ui_.signRequest->setVisible(!automatic_ && requester && r->status == "delivered");
    ui_.withdrawRequest->setVisible(requester && r->status != "signed" && r->status != "withdrawn");
    ui_.collaborationDetails->clear();
    timeline_->clear();
    timelineDock_->setWindowTitle(r ? QStringLiteral("协作时间线 · #%1").arg(r->number) : QStringLiteral("协作时间线"));
    int previous = displayedNumber_ && r && displayedNumber_ == r->number ? ui_.deliveryVersions->currentData().toInt() : 0;
    const int oldLatest = ui_.deliveryVersions->itemData(ui_.deliveryVersions->count() - 1).toInt();
    displayedNumber_ = r ? r->number : 0;
    {
        QSignalBlocker guard(ui_.deliveryVersions);
        ui_.deliveryVersions->clear();
        if (r) {
            QString details = QStringLiteral("#%1  %2\n%3 → %4  ·  %5\n\n验收条件\n%6")
                .arg(r->number).arg(r->title, SessionName(r->requesterId), SessionName(r->responderId), P::state(r->status), r->acceptance);
            if (!r->taskId.isEmpty())
                for (const auto& task : tasks_->Records(r->requesterId))
                    if (task.id == r->taskId) { details += QStringLiteral("\n\n关联任务\n") + task.spec.title; break; }
            ui_.collaborationDetails->setPlainText(details);
            QStringList events;
            for (const auto& event : r->history) {
                auto line = QDateTime::fromMSecsSinceEpoch(event.createdMs).toString("MM-dd HH:mm:ss") + "  "
                    + SessionName(event.actorId) + " · " + P::action(event.action);
                if (event.deliveryVersion > 0) line += QStringLiteral(" R%1").arg(event.deliveryVersion);
                line += event.received ? QStringLiteral(" · 对方已收件") : QStringLiteral(" · 对方未收件");
                if (!event.note.isEmpty()) line += "\n" + event.note;
                events.prepend(line);
                if (event.action == "deliver")
                    ui_.deliveryVersions->addItem(QStringLiteral("交付 R%1").arg(event.deliveryVersion), event.deliveryVersion);
            }
            timeline_->setPlainText(events.join("\n\n"));
            int index = previous && previous != oldLatest ? ui_.deliveryVersions->findData(previous) : -1;
            ui_.deliveryVersions->setCurrentIndex(index >= 0 ? index : ui_.deliveryVersions->count() - 1);
        }
    }
    ShowDelivery();
}

void CollaborationUI::ShowProgress() {
    const auto* r = Current();
    ui_.collaborationProgress->setVisible(automatic_ && r);
    if (!automatic_ || !r) return;
    const bool atRequester = r->status == "delivered" || r->status == "signed" || r->status == "withdrawn";
    const auto owner = atRequester ? r->requesterId : r->responderId;
    const auto work = sessions_->CollaborationWork(owner);
    QString status = r->status == "open" ? QStringLiteral("已派单") : P::requestState(*r, work);
    for (const auto& w : work) {
        if (w.number == r->number && w.revision == r->revision && w.phase == "blocked" && !w.detail.isEmpty())
            status += "\n" + w.detail;
    }
    ui_.collaborationProgress->setText(QStringLiteral("自动协作 · %1 · %2").arg(SessionName(owner), status));
}

void CollaborationUI::ShowDelivery() {
    const auto* r = Current();
    const int version = ui_.deliveryVersions->currentData().toInt();
    ui_.deliveryVersions->setVisible(version > 0);
    ui_.deliveryNote->setVisible(version > 0);
    const bool latest = r && version == r->deliveryVersion;
    for (auto* button : {ui_.signRequest,ui_.returnRequest}) {
        button->setEnabled(latest);
        button->setToolTip(latest ? QString() : QStringLiteral("选择最新交付版本后处理"));
    }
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
    const auto& file = files_[i];
    const auto metadata = QStringLiteral("%1 字节 · SHA-256 %2").arg(file.content.size()).arg(file.sha256);
    ui_.deliveryPreview->setToolTip(metadata);
    if (file.content.contains('\0') || !file.content.isValidUtf8()) {
        ui_.deliveryPreview->setPlainText(QStringLiteral("二进制或非 UTF-8 文件\n") + metadata);
        return;
    }
    constexpr qsizetype previewBytes = 64 * 1024;
    QString text = QString::fromUtf8(file.content.first(qMin(file.content.size(), previewBytes)));
    if (file.content.size() > previewBytes) text += QStringLiteral("\n… 预览已截取");
    ui_.deliveryPreview->setPlainText(text);
}

void CollaborationUI::Inspect(const QString& sessionId, qint64 number) {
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
    if (!r) return;
    const auto number = r->number;
    const auto events = r->history; // Acknowledge may synchronously rebuild the view.
    for (const auto& e : events) if (e.actorId != actorId_ && !e.received) {
        QString error;
        if (!collaboration_->Acknowledge(projectId_, actorId_, number, e.revision, error)) { SetError(error); return; }
    }
}

void CollaborationUI::StartAction(const QString& action) {
    const auto* r = Current();
    if (actorId_.isEmpty() || (action != "create" && !r)) return;
    if (action == "sign" || action == "return") {
        if (ui_.deliveryVersions->currentData().toInt() != r->deliveryVersion) return;
    }
    editing_ = action;
    editingNumber_ = action == "create" ? 0 : r->number;
    editingRevision_ = action == "create" ? 0 : r->revision;
    operationId_ = QUuid::createUuid().toString(QUuid::WithoutBraces);
    SetError({});
    ui_.requestTitle->clear(); ui_.requestNote->clear(); ui_.requestFiles->clear();
    if (action != "create" && action != "deliver" && action != "return") { Submit(); return; }
    const bool create = action == "create";
    ui_.requestRecipient->setVisible(create);
    ui_.requestTitle->setVisible(create);
    ui_.dependentTask->setVisible(create);
    ui_.requestFiles->setVisible(action == "deliver");
    if (create) {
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
    }
    const auto label = P::action(action);
    ui_.requestNote->setPlaceholderText(create ? QStringLiteral("验收条件") : action == "deliver" ? QStringLiteral("本次交付说明") : QStringLiteral("退回原因"));
    ui_.composeTitle->setText(create ? QStringLiteral("从 %1 发起请求").arg(SessionName(actorId_))
        : QStringLiteral("%1 #%2 · %3").arg(label).arg(r->number).arg(r->title));
    ui_.submitRequest->setText(label);
    ui_.collaborationRequests->setEnabled(false); ui_.newCollaboration->setEnabled(false);
    ui_.collaborationPages->setCurrentWidget(ui_.composePage);
    if (create) ui_.requestTitle->setFocus(); else ui_.requestNote->setFocus();
}

void CollaborationUI::CancelEdit() {
    editing_.clear();
    ui_.collaborationPages->setCurrentWidget(ui_.requestPage);
    ui_.collaborationRequests->setEnabled(true);
    ui_.newCollaboration->setEnabled(!actorId_.isEmpty() && sessions_->Sessions(projectId_).size() > 1);
    SetError({});
}

void CollaborationUI::Submit() {
    if (editing_.isEmpty()) return;
    if (projectId_ != projects_->ActiveProjectId() || actorId_ != sessions_->ActiveSessionId(projectId_)) { Refresh(); return; }
    CollaborationRequest result;
    QString error;
    const auto note = ui_.requestNote->toPlainText().trimmed();
    bool ok;
    if (editing_ == "create") {
        ok = collaboration_->Create(projectId_, actorId_, ui_.requestRecipient->currentData().toString(),
            ui_.requestTitle->text().trimmed(), note, ui_.dependentTask->currentData().toString(), operationId_, result, error);
    } else {
        QStringList paths;
        for (const auto& path : ui_.requestFiles->toPlainText().split('\n'))
            if (!path.trimmed().isEmpty()) paths << path.trimmed();
        ok = collaboration_->Apply(projectId_, actorId_, editingNumber_, editingRevision_, editing_, note, paths, operationId_, result, error);
    }
    if (!ok) { SetError(error); return; }
    Inspect(actorId_, result.number);
}

void CollaborationUI::SetError(const QString& error) {
    ui_.collaborationError->setText(error);
    ui_.collaborationError->setVisible(!error.isEmpty());
}

void CollaborationUI::Show() {
    if (timelineDock_) { timelineDock_->show(); timelineDock_->raise(); }
    if (dock_) { dock_->show(); dock_->raise(); }
    MarkRead();
}
void CollaborationUI::Hide() {
    if (dock_) dock_->hide();
    if (timelineDock_) timelineDock_->hide();
}

void CollaborationUI::Release(AgentApp::AgentViewApi* api) noexcept {
    if (collaborationSub_) collaboration_->Unsubscribe(collaborationSub_);
    if (sessionSub_) sessions_->Unsubscribe(sessionSub_);
    if (projectSub_) projects_->Unsubscribe(projectSub_);
    if (timelineDock_) api->RemoveDock(timelineDock_); else delete timeline_;
    if (dock_) api->RemoveDock(dock_); else delete panel_;
    panel_ = nullptr; timeline_ = nullptr; dock_ = nullptr; timelineDock_ = nullptr;
}
