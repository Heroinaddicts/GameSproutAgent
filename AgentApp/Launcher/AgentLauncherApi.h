#pragma once

#include "FoundationApi.h"

#include <cstdio>
#include <functional>
#include <string>
#include <utility>
#include <vector>

class QWidget;
class QDockWidget;

#define UsingAgentApp using namespace AgentApp;

namespace AgentApp {

inline constexpr unsigned int PluginApiVersion = 29;
#define AGENT_ABI_TEXT_IMPL(value) #value
#define AGENT_ABI_TEXT(value) AGENT_ABI_TEXT_IMPL(value)
inline constexpr char PluginAbi[] = AGENT_PLUGIN_ABI
#if defined(_MSC_FULL_VER)
    "/msvc-" AGENT_ABI_TEXT(_MSC_FULL_VER)
#endif
#if defined(__VERSION__)
    "/" __VERSION__
#endif
#if defined(_ITERATOR_DEBUG_LEVEL)
    "/iter-" AGENT_ABI_TEXT(_ITERATOR_DEBUG_LEVEL)
#endif
    ;
#undef AGENT_ABI_TEXT
#undef AGENT_ABI_TEXT_IMPL

class IAgentModule;
class IAgentView;
class PluginHost;

// 两张注册表均由 Launcher 持有，返回值仅供借用。按插件文件名查找。
class AgentRegistryApi {
public:
    virtual ~AgentRegistryApi() = default;
    virtual IAgentModule* FindAgentModule(const std::string& name) const = 0;
    virtual IAgentView* FindAgentView(const std::string& name) const = 0;

    template<typename M> M* GetAgentModule(const std::string& name) const;
    template<typename V> V* GetAgentView(const std::string& name) const;
};

enum class AgentDockArea { Left, Right, Top, Bottom };

class AgentViewApi : public AgentRegistryApi {
public:
    // 在 Qt 主线程调用。id 是唯一且稳定的 UTF-8 标识，标题来自 content->windowTitle()。
    // 成功时宿主接管 content，返回借用的面板。失败时返回 nullptr，content 仍归调用者。
    virtual QDockWidget* AddDock(const char* id, QWidget* content,
                                 AgentDockArea area = AgentDockArea::Left) = 0;
    // View 在 Release 中先解除业务订阅，再移除面板；面板和内容同步销毁。
    virtual void RemoveDock(QDockWidget* dock) = 0;
    // 中央页面唯一，成功时宿主接管 content。移除匹配的页面时同步销毁。
    virtual bool SetCentralPage(const char* id, QWidget* content) = 0;
    virtual void RemoveCentralPage(QWidget* content) = 0;
};

class AgentModuleApi {
public:
    AgentModuleApi(Foundation::FoundationApi* foundation, AgentRegistryApi* app) noexcept
        : _Foundation(foundation), _AgentApp(app) {}
    virtual ~AgentModuleApi() = default;

    Foundation::FoundationApi* const _Foundation;
    AgentRegistryApi* const _AgentApp;

    template<typename M>
    M* GetAgentModule(const std::string& name) const { return _AgentApp->GetAgentModule<M>(name); }

    template<typename V>
    V* GetAgentView(const std::string& name) const { return _AgentApp->GetAgentView<V>(name); }
};

// 生命周期只在宿主线程派发。阶段回调登记在目标组件上，收到目标组件的 API。
template<typename T>
class IComponent {
public:
    virtual ~IComponent() = default;
    using fOnInitializeCallback = std::function<bool(T*)>;
    using fOnLaunchedCallback = std::function<bool(T*)>;

    bool RegistInitializedCallback(fOnInitializeCallback callback, const char* file, int line) {
        return initialized_.Add(std::move(callback), file, line);
    }
    bool RegistLaunchedCallback(fOnLaunchedCallback callback, const char* file, int line) {
        return launched_.Add(std::move(callback), file, line);
    }

protected:
    IComponent() = default;
    IComponent(const IComponent&) = delete;
    IComponent& operator=(const IComponent&) = delete;

    virtual void BeforeInitialize(T*) {}
    virtual bool Initialize(T*) = 0;
    virtual bool Launch(T*) = 0;
    virtual void LaunchFinished(T*) {}
    virtual void Update(T*) {}
    // 可能在启动中途失败后调用。先退订并停止异步生产者，再清理已有资源。
    virtual void Release(T*) = 0;

private:
    friend class PluginHost;
    struct PhaseCallbacks {
        struct Entry {
            std::function<bool(T*)> callback;
            const char* file;
            int line;
        };
        std::vector<Entry> entries;
        bool dispatched = false;

        bool Add(std::function<bool(T*)> callback, const char* file, int line) {
            if (!callback || dispatched) return false;
            entries.push_back({std::move(callback), file, line});
            return true;
        }
        bool Run(T* api) {
            dispatched = true;
            auto pending = std::move(entries);
            for (const auto& entry : pending) {
                if (!entry.callback(api)) {
                    std::fprintf(stderr, "AgentApp: phase callback failed at %s:%d\n",
                                 entry.file ? entry.file : "?", entry.line);
                    return false;
                }
            }
            return true;
        }
    };
    bool TriggerInitialized(T* api) { return initialized_.Run(api); }
    bool TriggerLaunched(T* api) { return launched_.Run(api); }
    void ClearPhaseCallbacks() noexcept {
        initialized_.entries.clear();
        launched_.entries.clear();
    }
    PhaseCallbacks initialized_;
    PhaseCallbacks launched_;
};

// Module 持有业务状态、数据和事务，向其他组件发布公开命令、快照和事件。
class IAgentModule : public IComponent<AgentModuleApi> {
public:
    ~IAgentModule() override = default;
};

// View 持有控件和展示状态，订阅业务事件；隐藏窗口不会主动结束业务任务。
class IAgentView : public IComponent<AgentViewApi> {
public:
    ~IAgentView() override = default;
    virtual void Show() {}
    virtual void Hide() {}
};

template<typename M>
M* AgentRegistryApi::GetAgentModule(const std::string& name) const {
    return dynamic_cast<M*>(FindAgentModule(name));
}
template<typename V>
V* AgentRegistryApi::GetAgentView(const std::string& name) const {
    return dynamic_cast<V*>(FindAgentView(name));
}

} // namespace AgentApp

#define AgentGetView(api, output, name) ((output) = (api)->GetAgentView<I##name>(#name))
#define AgentGetModule(api, output, name) ((output) = (api)->GetAgentModule<I##name>(#name))

#define GSRegInitliazedCallback(v, ...) ((v)->RegistInitializedCallback((__VA_ARGS__), __FILE__, __LINE__))
#define GSRegLaunchedCallback(v, ...) ((v)->RegistLaunchedCallback((__VA_ARGS__), __FILE__, __LINE__))

#if defined(_WIN32)
#define AgentExport extern "C" __declspec(dllexport)
#else
#define AgentExport extern "C" __attribute__((visibility("default")))
#endif

#define AgentViewEntryName "GetAgentView"
#define AgentModuleEntryName "GetAgentModule"
#define AgentPluginVersionEntryName "GetAgentPluginApiVersion"
#define AgentPluginAbiEntryName "GetAgentPluginAbi"
// 每个插件在一个 .cpp 中导出对应入口。实例由插件持有，Launcher 不 delete。
#define AGENT_APP_PLUGIN_INSTANCE(Type, Interface, Entry) \
    AgentExport unsigned int GetAgentPluginApiVersion() noexcept { return AgentApp::PluginApiVersion; } \
    AgentExport const char* GetAgentPluginAbi() noexcept { return AgentApp::PluginAbi; } \
    AgentExport AgentApp::Interface* Entry() noexcept { \
        try { static Type instance; return &instance; } catch (...) { return nullptr; } \
    }
#define AgentModuleInstance(Type) AGENT_APP_PLUGIN_INSTANCE(Type, IAgentModule, GetAgentModule)
#define AgentViewInstance(Type) AGENT_APP_PLUGIN_INSTANCE(Type, IAgentView, GetAgentView)
