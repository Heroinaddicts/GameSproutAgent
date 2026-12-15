#include "ITraceModule.h"
#include "FoundationApi.h"

#include <cstdio>
#include <cstdlib>

using namespace AgentApp;

namespace {
class TraceModule final : public ITraceModule {
    void BeforeInitialize(AgentModuleApi* api) override {
        std::puts("probe.module.before");
        auto* registry = api->_AgentApp;
        auto* view = registry->FindAgentView("TraceView");
        if (!view || registry->GetAgentModule<ITraceModule>("TraceModule") != this) {
            std::puts("probe.module.incomplete-registry");
            return;
        }
        view->RegistInitializedCallback([registry](AgentViewApi* target) {
            std::puts("probe.module.view-initialized");
            return target == registry;
        }, __FILE__, __LINE__);
        RegistInitializedCallback([api](AgentModuleApi* target) {
            std::puts("probe.module.initialized-callback");
            return target == api;
        }, __FILE__, __LINE__);
        RegistLaunchedCallback([api](AgentModuleApi* target) {
            std::puts("probe.module.launched-callback");
            return target == api;
        }, __FILE__, __LINE__);
    }

    bool Initialize(AgentModuleApi* api) override {
        std::puts("probe.module.initialize");
        return api->_Foundation && api->_Foundation->HttpApi();
    }

    bool Launch(AgentModuleApi*) override {
        std::puts("probe.module.launch");
        accepting_ = true;
        return true;
    }
    void LaunchFinished(AgentModuleApi*) override { std::puts("probe.module.launch-finished"); }
    void Update(AgentModuleApi*) override { std::puts("probe.module.update"); }
    void Release(AgentModuleApi*) noexcept override {
        if (listener_) std::puts("probe.module.dangling-listener");
        accepting_ = false;
        std::puts("probe.module.release");
    }

    int Count() const override { return count_; }
    void Increment() override {
        std::puts("probe.module.increment");
        ++count_;
        if (listener_) listener_->OnCountChanged(count_);
    }
    bool Subscribe(ICountListener* listener) override {
        if (!accepting_ || !listener || listener_) return false;
        listener_ = listener;
        return true;
    }
    void Unsubscribe(ICountListener* listener) override {
        if (listener_ == listener) listener_ = nullptr;
    }

    ICountListener* listener_ = nullptr;
    int count_ = 0;
    bool accepting_ = false;
};
} // namespace

// Let one fixture exercise both sides of the loader's version handshake.
AgentExport unsigned int GetAgentPluginApiVersion() noexcept {
    return std::getenv("AGENT_TEST_OLD_API") ? 0u : PluginApiVersion;
}

AgentExport const char* GetAgentPluginAbi() noexcept {
    return std::getenv("AGENT_TEST_WRONG_ABI") ? "different-interface" : PluginAbi;
}

AgentExport IAgentModule* GetAgentModule() noexcept {
    std::puts("probe.module.entry");
    static TraceModule module;
    return &module;
}
