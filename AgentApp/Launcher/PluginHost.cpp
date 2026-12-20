#include "PluginHost.h"
#include "AgentMainWindow.h"
#include "StartupTrace.h"

#include <algorithm>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace AgentApp {
namespace {

std::string Utf8(const std::filesystem::path& path) {
    const auto bytes = path.u8string();
    return {bytes.begin(), bytes.end()};
}

bool IsPluginFile(const std::filesystem::path& path) {
#ifdef _WIN32
    return _wcsicmp(path.extension().c_str(), L".dll") == 0;
#elif defined(__APPLE__)
    return path.extension() == ".so" || path.extension() == ".dylib";
#else
    return path.extension() == ".so";
#endif
}

} // namespace

class PluginHost::NativeLibrary {
public:
    explicit NativeLibrary(const std::filesystem::path& path) {
#ifdef _WIN32
        auto nativePath = path;
        handle_ = LoadLibraryExW(nativePath.make_preferred().c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!handle_) throw std::system_error(GetLastError(), std::system_category(), "LoadLibraryExW");
#else
        handle_ = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!handle_) throw std::runtime_error(dlerror());
#endif
    }

    NativeLibrary(const NativeLibrary&) = delete;
    NativeLibrary& operator=(const NativeLibrary&) = delete;
    NativeLibrary(NativeLibrary&& other) noexcept : handle_(std::exchange(other.handle_, nullptr)) {}

    ~NativeLibrary() {
        if (!handle_) return;
#ifdef _WIN32
        FreeLibrary(handle_);
#else
        dlclose(handle_);
#endif
    }

    template<class Function>
    Function Resolve(const char* name) const {
#ifdef _WIN32
        const auto symbol = GetProcAddress(handle_, name);
#else
        const auto symbol = dlsym(handle_, name);
#endif
        if (!symbol) throw std::runtime_error(std::string("missing export ") + name);
        return reinterpret_cast<Function>(symbol);
    }

private:
#ifdef _WIN32
    HMODULE handle_ = nullptr;
#else
    void* handle_ = nullptr;
#endif
};

PluginHost::PluginHost(Foundation::FoundationApi& foundation) noexcept : moduleApi_(&foundation, this) {}
PluginHost::~PluginHost() {
    Stop();
    // Foundation 的任务和网络回调也可持有插件代码。Launcher 在 Foundation 释放
    // 完成后才销毁 PluginHost，此处再按装载的反序关闭库。
    StartupTrace::Phase phase("plugin_unload");
    while (!libraries_.empty()) libraries_.pop_back();
}

IAgentModule* PluginHost::FindAgentModule(const std::string& name) const {
    for (const auto& plugin : plugins_) {
        if (plugin.module && plugin.name == name) return plugin.module;
    }
    return nullptr;
}

IAgentView* PluginHost::FindAgentView(const std::string& name) const {
    for (const auto& plugin : plugins_) {
        if (plugin.view && plugin.name == name) return plugin.view;
    }
    return nullptr;
}

QDockWidget* PluginHost::AddDock(const char* id, QWidget* content, AgentDockArea area) {
    return window_ ? window_->AddDock(id, content, area) : nullptr;
}

bool PluginHost::SetCentralPage(const char* id, QWidget* content) {
    return window_ && window_->SetCentralPage(id, content);
}

void PluginHost::RemoveCentralPage(QWidget* content) {
    if (window_) window_->RemoveCentralPage(content);
}

void PluginHost::RemoveDock(QDockWidget* dock) {
    if (window_) window_->RemoveDock(dock);
}

void PluginHost::Discover(const std::filesystem::path& directory, Kind kind) {
    if (!std::filesystem::exists(directory)) return;
    for (const auto& file : std::filesystem::directory_iterator(directory)) {
        if (!file.is_regular_file() || !IsPluginFile(file.path())) continue;
        std::string name = Utf8(file.path().stem());
        if (name.empty()) throw std::runtime_error("empty plugin name: " + Utf8(file.path()));
        plugins_.push_back({kind, std::move(name), file.path()});
    }
}

void PluginHost::Load(Plugin& plugin) {
    try {
        auto& library = libraries_.emplace_back(plugin.file);
        const auto version = library.Resolve<unsigned int(*)() noexcept>(AgentPluginVersionEntryName)();
        if (version != PluginApiVersion) {
            throw std::runtime_error("API version " + std::to_string(version) +
                                     ", expected " + std::to_string(PluginApiVersion));
        }
        const auto* abi = library.Resolve<const char*(*)() noexcept>(AgentPluginAbiEntryName)();
        if (!abi || std::string_view(abi) != PluginAbi)
            throw std::runtime_error("ABI mismatch: rebuild the host and all plugins with matching interfaces and configuration");
        if (plugin.kind == Kind::Module) {
            plugin.module = library.Resolve<IAgentModule*(*)() noexcept>(AgentModuleEntryName)();
        } else {
            plugin.view = library.Resolve<IAgentView*(*)() noexcept>(AgentViewEntryName)();
        }
        if (!plugin.module && !plugin.view) throw std::runtime_error("plugin entry returned nullptr");
    } catch (const std::exception& error) {
        throw std::runtime_error("Load " + Utf8(plugin.file) + ": " + error.what());
    }
}

template<class Callback>
void PluginHost::Dispatch(const Plugin& plugin, Callback&& callback) {
    if (plugin.kind == Kind::Module) {
        callback(*plugin.module, &moduleApi_);
    } else {
        callback(*plugin.view, static_cast<AgentViewApi*>(this));
    }
}
template<class Callback>
void PluginHost::RunPhase(const char* name, Callback callback) {
    for (const auto& plugin : plugins_) {
        try {
            Dispatch(plugin, callback);
        } catch (const std::exception& error) {
            throw std::runtime_error(std::string(name) + " " + Utf8(plugin.file) + ": " + error.what());
        } catch (...) {
            throw std::runtime_error(std::string(name) + " " + Utf8(plugin.file) + ": unknown exception");
        }
    }
}

bool PluginHost::Start(const std::filesystem::path& pluginRoot, AgentMainWindow& window) {
    if (started_) return false;
    started_ = true;
    window_ = &window;
    try {
        if (!pluginRoot.is_absolute()) throw std::runtime_error("plugin root must be an absolute path");
        {
            StartupTrace::Phase discovery("plugin_discovery");
            Discover(pluginRoot / "Logic" / "Module", Kind::Module);
            Discover(pluginRoot / "Logic" / "View", Kind::View);
        }
        // Startup and update use the registry order. Shutdown also observes writer lifetimes.
        std::sort(plugins_.begin(), plugins_.end(), [](const Plugin& left, const Plugin& right) {
            if (left.kind != right.kind) return left.kind < right.kind;
            return left.name < right.name;
        });
        const auto duplicate = std::adjacent_find(plugins_.begin(), plugins_.end(),
            [](const Plugin& left, const Plugin& right) {
                return left.kind == right.kind && left.name == right.name;
            });
        if (duplicate != plugins_.end()) throw std::runtime_error("duplicate plugin name: " + Utf8(duplicate->file));
        // Use the same one-based index in every phase, never a plugin path or filename.
        std::size_t index = 0;
        for (auto& plugin : plugins_) {
            StartupTrace::Phase step("plugin_load", ++index);
            Load(plugin);
        }

        const auto startupPhase = [this](const char* hook, const char* phase, auto callback) {
            std::size_t ordinal = 0;
            RunPhase(hook, [&](auto& plugin, auto* api) {
                StartupTrace::Phase step(phase, ++ordinal);
                callback(plugin, api);
            });
        };
        startupPhase("BeforeInitialize", "plugin_before_initialize", [this](auto& plugin, auto* api) {
            ++entered_;  // 即使钩子中途失败，也要让该插件清理已取得的资源。
            plugin.BeforeInitialize(api);
        });
        startupPhase("Initialize", "plugin_initialize", [](auto& plugin, auto* api) {
            if (!plugin.Initialize(api)) throw std::runtime_error("Initialize returned false");
            if (!plugin.TriggerInitialized(api)) throw std::runtime_error("initialized callback returned false");
        });
        startupPhase("Launch", "plugin_launch", [](auto& plugin, auto* api) {
            if (!plugin.Launch(api)) throw std::runtime_error("Launch returned false");
            if (!plugin.TriggerLaunched(api)) throw std::runtime_error("launched callback returned false");
        });
        startupPhase("LaunchFinished", "plugin_launch_finished", [](auto& plugin, auto* api) {
            plugin.LaunchFinished(api);
        });
        const auto modules = static_cast<std::size_t>(std::count_if(plugins_.begin(), plugins_.end(),
            [](const Plugin& plugin) { return plugin.kind == Kind::Module; }));
        std::printf("AgentApp: %zu module(s), %zu view(s) ready in %s\n",
                    modules, plugins_.size() - modules, Utf8(pluginRoot).c_str());
        running_ = true;
        return true;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "AgentApp: %s\n", error.what());
        Stop();
        return false;
    }
}

void PluginHost::Update() {
    if (running_) RunPhase("Update", [](auto& plugin, auto* api) { plugin.Update(api); });
}

void PluginHost::Stop() noexcept {
    StartupTrace::Phase phase(plugins_.empty() ? nullptr : "plugin_stop");
    running_ = false;
    // Quiesce the UI and dispatch first. The adapter still needs the tool
    // records, budget relay, execution gate and child ledgers while stopping.
    // ProjectModule owns the process-wide profile lock through the last writer.
    // Reverse registration order within each stage also covers partial startup.
    enum class Stage { View, Session, Transport, Tools, State, Profile };
    const auto stage = [](const Plugin& plugin) {
        if (plugin.kind == Kind::View) return Stage::View;
        if (plugin.name == "SessionModule") return Stage::Session;
        if (plugin.name == "CodexAdapterModule") return Stage::Transport;
        if (plugin.name == "ToolRunModule") return Stage::Tools;
        if (plugin.name == "ProjectModule") return Stage::Profile;
        return Stage::State;
    };
    const auto entered = std::exchange(entered_, 0);
    const auto releasePlugin = [this](std::size_t index) {
        const auto& plugin = plugins_[index];
        try {
            StartupTrace::Phase release("plugin_release", index + 1);
            Dispatch(plugin, [](auto& component, auto* api) { component.Release(api); });
        } catch (const std::exception& error) {
            std::fprintf(stderr, "AgentApp: Release %s: %s\n", plugin.name.c_str(), error.what());
        } catch (...) {
            std::fprintf(stderr, "AgentApp: Release %s: unknown exception\n", plugin.name.c_str());
        }
    };
    for (const auto current : {Stage::View, Stage::Session, Stage::Transport, Stage::Tools, Stage::State, Stage::Profile})
        for (auto i = entered; i > 0; --i)
            if (stage(plugins_[i - 1]) == current) releasePlugin(i - 1);
    // 回调对象的析构代码可能在另一个插件内，先清理所有订阅，再关闭任何库。
    for (const auto& plugin : plugins_) {
        if (plugin.module || plugin.view) {
            Dispatch(plugin, [](auto& component, auto*) { component.ClearPhaseCallbacks(); });
        }
    }
    plugins_.clear();
    window_ = nullptr;
}

} // namespace AgentApp
