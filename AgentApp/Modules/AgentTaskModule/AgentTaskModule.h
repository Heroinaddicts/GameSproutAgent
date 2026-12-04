#pragma once

#include "Header.h"
#include <QHash>

class IProjectModule;

class AgentTaskModule final : public IAgentTaskModule {
private:
    bool Initialize(AgentApp::AgentModuleApi* api) override;
    bool Launch(AgentApp::AgentModuleApi* api) override;
    void Release(AgentApp::AgentModuleApi* api) noexcept override;
    bool Create(const ProjectToolCall& owner, const AgentTaskSpec& spec, AgentTaskRecord& task,
                bool& created, QString& error) override;
    QList<AgentTaskRecord> Records(const QString& sessionId) const override;
    QStringList SessionIds() const override;
    quint64 Subscribe(std::function<void(const QString&)> listener) override;
    void Unsubscribe(quint64 token) override { listeners_.remove(token); }

    IProjectModule* projects_ = nullptr;
    QString directory_;
    QHash<QString, AgentTaskRecord> records_;
    QHash<quint64, std::function<void(const QString&)>> listeners_;
    quint64 nextToken_ = 0;
};
