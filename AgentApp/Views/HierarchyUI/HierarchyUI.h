#pragma once

#include "Header.h"
#include "ISessionModule.h"
#include "ui_HierarchyUI.h"
#include "ui_SessionAssignment.h"
#include <QHash>

class IProjectModule;
class IToolRunModule;
class IApprovalModule;
class IAgentTaskModule;
class IAgentRunModule;
class IAgentInspectorUI;
class ICollaborationUI;
class ICollaborationModule;
class QDockWidget;

class HierarchyUI final : public IHierarchyUI {
public:
    void Show() override;
    void Hide() override;

private:
    bool Initialize(AgentApp::AgentViewApi* api) override;
    bool Launch(AgentApp::AgentViewApi* api) override;
    void Release(AgentApp::AgentViewApi* api) noexcept override;
    void RefreshTree();
    void RefreshActivity(const QString& id);
    void RefreshCollaborations();
    void RefreshAgents(QTreeWidgetItem* session, const QString& id);
    void RefreshToolActivity(QTreeWidgetItem* item, const QString& id, const AgentConversation& chat);
    void ActivityChanged(const QString& id);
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
    QHash<QString, QTreeWidgetItem*> sessionRows_;
    QHash<QString, QList<AgentCollaborationWork>> workBySession_;
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    IToolRunModule* tools_ = nullptr;
    IApprovalModule* approvals_ = nullptr;
    IAgentTaskModule* tasks_ = nullptr;
    IAgentRunModule* runs_ = nullptr;
    IAgentInspectorUI* inspector_ = nullptr;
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
