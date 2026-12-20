#include "IProjectExecutionModule.h"
#include "ISessionModule.h"
#include <QDir>
#include <QFile>
#include <stdexcept>

namespace {
class DetachedDraftView final : public AgentApp::IAgentView {
    ISessionModule* sessions_ = nullptr;
    IProjectExecutionModule* gate_ = nullptr;
    bool attempted_ = false, done_ = false;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api, sessions_, SessionModule) && AgentGetModule(api, gate_, ProjectExecutionModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void mark(const QString& name) {
        const QDir root(qEnvironmentVariable("AGENT_QUEUE_FIXTURE_SERVER"));
        QFile file(root.filePath("single-" + name));
        if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly))
            throw std::runtime_error("Cannot record draft recovery progress");
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (done_) return;
        const auto id = sessions_->ActiveSessionId("p");
        const auto chat = sessions_->Conversation(id);
        if (chat.busy) return;
        if (id.isEmpty() || chat.drafts.size() != 1 || chat.drafts.first().text != "saved draft" || !chat.messages.isEmpty())
            throw std::runtime_error("Pending recovery replaced the saved draft");
        const auto work = gate_->Work({});
        if (!attempted_) {
            if (work.size() != 1 || work.first().actor != id || !work.first().turnId.isEmpty() ||
                work.first().phase != "recovering")
                throw std::runtime_error("Lost old execution before checking its native state");
            QString error;
            if (sessions_->Send(id, "another request", error) || error.isEmpty() ||
                sessions_->Conversation(id).drafts.size() != 1 ||
                sessions_->Conversation(id).drafts.first().id != chat.drafts.first().id ||
                sessions_->Conversation(id).drafts.first().text != chat.drafts.first().text)
                throw std::runtime_error("Recovery allowed an unconfirmed request to be replaced");
            attempted_ = true;
            mark("guarded");
        } else if (work.isEmpty()) {
            done_ = true;
            mark("released");
        }
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(DetachedDraftView)
