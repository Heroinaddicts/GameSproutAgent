#pragma once

#include "AgentLauncherApi.h"

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

namespace AgentApp {

class AgentMainWindow;

class PluginHost final : public AgentViewApi {
public:
    explicit PluginHost(Foundation::FoundationApi& foundation) noexcept;
    ~PluginHost() override;
    PluginHost(const PluginHost&) = delete;
    PluginHost& operator=(const PluginHost&) = delete;

    bool Start(const std::filesystem::path& root, AgentMainWindow& window);
    void Update();
    void Stop() noexcept;

    IAgentModule* FindAgentModule(const std::string& name) const override;
    IAgentView* FindAgentView(const std::string& name) const override;
    QDockWidget* AddDock(const char* id, QWidget* content, AgentDockArea area) override;
    void RemoveDock(QDockWidget* dock) override;
    bool SetCentralPage(const char* id, QWidget* content) override;
    void RemoveCentralPage(QWidget* content) override;

private:
    class NativeLibrary;
    enum class Kind { Module, View };
    struct Plugin {
        Kind kind;
        std::string name;
        std::filesystem::path file;
        IAgentModule* module = nullptr;
        IAgentView* view = nullptr;
    };

    void Discover(const std::filesystem::path& directory, Kind kind);
    void Load(Plugin& plugin);
    template<class Callback> void Dispatch(const Plugin& plugin, Callback&& callback);
    template<class Callback> void RunPhase(const char* name, Callback callback);

    AgentModuleApi moduleApi_;
    AgentMainWindow* window_ = nullptr;
    std::vector<Plugin> plugins_;
    std::vector<NativeLibrary> libraries_;
    std::size_t entered_ = 0;
    bool started_ = false;
    bool running_ = false;
};

} // namespace AgentApp
