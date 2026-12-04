#pragma once

#include "Header.h"
#include "ICollaborationModule.h"
#include "IChangeSetModule.h"
#include "ui_CollaborationUI.h"

class IProjectModule;
class ISessionModule;
class IAgentTaskModule;
class QDockWidget;

class CollaborationUI final : public ICollaborationUI {
public:
    void Inspect(const QString& sessionId, qint64 number) override;
    void Show() override;
    void Hide() override;
private:
    bool Initialize(AgentApp::AgentViewApi* api) override;
    bool Launch(AgentApp::AgentViewApi* api) override;
    void Release(AgentApp::AgentViewApi* api) noexcept override;
    void Refresh();
    void ShowDetails();
    void ShowProgress();
    void ShowDelivery();
    void ShowFile();
    void MarkRead();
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
    QDockWidget *dock_ = nullptr, *timelineDock_ = nullptr;
    QPlainTextEdit* timeline_ = nullptr;
    QString projectId_, actorId_, editing_, operationId_, loadedSnapshot_, pressedActor_;
    qint64 editingNumber_ = 0, displayedNumber_ = 0, pressedNumber_ = 0;
    int editingRevision_ = 0, pressedRevision_ = 0;
    bool automatic_ = false;
    QList<CollaborationRequest> records_;
    QList<ChangeSetFile> files_;
    quint64 projectSub_ = 0, sessionSub_ = 0, collaborationSub_ = 0;
};
