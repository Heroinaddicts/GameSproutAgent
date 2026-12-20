#pragma once

#include "Header.h"
#include "ICollaborationModule.h"
#include "DeliveryPreview.h"
#include "ui_CollaborationUI.h"

class IProjectModule;
class ISessionModule;
class IAgentTaskModule;
class QDockWidget;
class DispatchRecordCard;

class CollaborationUI final : public ICollaborationUI, public IDispatchRecordUI, public ICollaborationPlayback {
public:
    void SetReplayActive(bool active) override;
    void Inspect(const QString& sessionId, qint64 number) override;
    void OpenRecord(const QString& session, qint64 number, const QString& turn) override;
    void Show() override;
    void Hide() override;
private:
    bool Initialize(AgentApp::AgentViewApi* api) override;
    bool Launch(AgentApp::AgentViewApi* api) override;
    void Release(AgentApp::AgentViewApi* api) noexcept override;
    void Refresh();
    void RefreshRecipients();
    void ShowDetails();
    void ShowProgress();
    void ShowDelivery();
    void BindWorkflowButton(QPushButton* button);
    void UpdateWorkflowButton(QPushButton* button, const CollaborationRequest* order);
    const CollaborationRequest* ButtonOrder(QPushButton* button) const;
    void Advance(QPushButton* button, const CollaborationRequest& expected, const QString& reason);
    void MarkRead();
    void MarkRead(const CollaborationRequest& request);
    void RefreshCard();
    void OpenRecordCard(const QString& session, qint64 number, const QString& turn, bool showHistory);
    void StartAction(const QString& action);
    void CancelEdit();
    void Submit();
    void SetError(const QString& error);
    QString SessionName(const QString& id) const;
    const CollaborationRequest* Current() const;
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    IAgentTaskModule* tasks_ = nullptr;
    IChangeSetModule* changes_ = nullptr;
    ICollaborationModule* collaboration_ = nullptr;
    Ui::CollaborationUIPanel ui_;
    QWidget* panel_ = nullptr;
    QDockWidget* dock_ = nullptr;
    DispatchRecordCard* card_ = nullptr;
    bool replayActive_ = false;
    QString projectId_, actorId_, editing_, operationId_, pressedActor_;
    qint64 editingNumber_ = 0, displayedNumber_ = 0, pressedNumber_ = 0;
    int editingRevision_ = 0, pressedRevision_ = 0;
    QList<CollaborationRequest> records_;
    CollaborationRequest pressedWorkflow_;
    DeliveryPreview preview_;
    quint64 projectSub_ = 0, sessionSub_ = 0, collaborationSub_ = 0;
};
