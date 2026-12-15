#pragma once

#include "Header.h"
#include "IWorkbenchNavigation.h"
#include "IAgentTracePage.h"
#include "ISessionModule.h"
#include "ui_HierarchyUI.h"
#include "ui_SessionAssignment.h"
#include "../../Modules/Shared/BackgroundQueue.h"
#include <QHash>

class IProjectModule;
struct AgentProject;
class IToolRunModule;
class IApprovalModule;
class IAgentTaskModule;
class IAgentRunModule;
class ICollaborationUI;
class ICollaborationModule;
class QDockWidget;

class HierarchyUI final : public IHierarchyUI, public IWorkspaceTree {
public:
    void Show() override;
    void SearchWorkspace() override;
    bool OpenSession(const QString&,const QString&) override;
    void SelectRound(const AgentTraceRef&) override;
    void Hide() override;

private:
    bool Initialize(AgentApp::AgentViewApi* api) override;
    bool Launch(AgentApp::AgentViewApi* api) override;
    void Release(AgentApp::AgentViewApi* api) noexcept override;
    void Navigate(QTreeWidgetItem* item, int column, const AgentTraceRef& shown = {});
    AgentTraceRef CurrentTurn(const QString& sessionId, const AgentConversation& chat) const;
    AgentTraceRef ShownTurn(const AgentTraceRef& current) const;
    IAgentHistory* history_ = nullptr;
    IAgentTracePage *centralTrace_=nullptr, *detailTrace_=nullptr;
    AgentTraceRef pinnedTurn_, openTrace_;
    quint64 traceSubscription_=0;
    void RefreshTree();
    void RefreshProject(const AgentProject&, const QString& activeSession);
    void ConfirmRemoval(const AgentProject& project);
    void RefreshActivity(const QString& id, bool sessionUpdate = false);
    void RefreshCollaborations();
    void RefreshAgents(QTreeWidgetItem* session, const AgentTraceRef& ref, const AgentConversation& chat);
    void RefreshToolActivity(QTreeWidgetItem* item, const AgentTraceRef& current, const AgentConversation& chat);
    void QueueActivity(const QString& id);
    QSet<QString> pendingActivity_;
    void EditAssignment(const QString& sessionId);
    QString BrowseDirectory(const QString& initial) const;
    QString RelativeDirectory(const QString& directory) const;
    void AddDirectory(const QString& directory);
    void SaveAssignment(bool addAnother);
    void SetError(const QString& error);

    Ui::HierarchyUIPanel ui_;
    Ui::SessionAssignment assignment_;
    QDialog* assignmentDialog_ = nullptr;
    QString assignmentId_, projectPath_;
    QHash<QString, QTreeWidgetItem*> projectRows_, sessionRows_;
    AgentApp::BackgroundQueue directoryChecks_;
    QHash<QString, QString> sessionProjects_;
    QHash<QString, QList<AgentCollaborationWork>> workBySession_;
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    IToolRunModule* tools_ = nullptr;
    IApprovalModule* approvals_ = nullptr;
    IAgentTaskModule* tasks_ = nullptr;
    IAgentRunModule* runs_ = nullptr;
    ICollaborationUI* collaborationUI_ = nullptr;
    ICollaborationModule* collaboration_ = nullptr;
    QWidget* panel_ = nullptr;
    QDockWidget* dock_ = nullptr;
    quint64 projectSubscription_ = 0;
    quint64 sessionSubscription_ = 0;
    quint64 toolSubscription_ = 0;
    quint64 approvalSubscription_ = 0;
    quint64 runSubscription_ = 0, taskSubscription_ = 0;
    quint64 collaborationSubscription_ = 0;
    QString displayedProject_;
};
