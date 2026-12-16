#include "AgentMainWindow.h"
#include "FoundationExport.h"
#include "PluginHost.h"
#include "StartupTrace.h"

#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QTimer>

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <optional>
#include <utility>

namespace {

namespace trace = AgentApp::StartupTrace;

std::atomic<bool> stopRequested{false};
static_assert(std::atomic<bool>::is_always_lock_free);

void requestStop(int) noexcept {
    stopRequested.store(true, std::memory_order_relaxed);
}

// The override names a deployment root containing Logic/Module and Logic/View.
std::filesystem::path pluginRoot() {
    QString root = QCoreApplication::applicationDirPath();
    const QString prefix = QStringLiteral("--plugin-dir=");
    for (const QString& argument : QCoreApplication::arguments()) {
        if (argument.startsWith(prefix)) {
            root = argument.mid(prefix.size());
        } else if (argument == QStringLiteral("--plugin-dir")) {
            root.clear();
        }
    }
    return root.isEmpty() ? std::filesystem::path{} : QDir(root).filesystemAbsolutePath();
}

int run(QApplication& app, Foundation::FoundationApi& foundation, AgentApp::PluginHost& plugins,
        AgentApp::AgentMainWindow& window, int argc, char** argv) {
    if (!trace::check("foundation_initialize", [&] { return foundation.Initialize(argc, argv); }) ||
        !trace::check("foundation_launch", [&] { return foundation.Launch(); })) {
        std::fputs("AgentApp: Foundation startup failed.\n", stderr);
        return EXIT_FAILURE;
    }
    std::filesystem::path root;
    if (!trace::check("plugin_root", [&] {
            root = pluginRoot();
            return !root.empty() && std::filesystem::is_directory(root);
        })) {
        std::fputs("AgentApp: plugin root must be an existing directory.\n", stderr);
        return EXIT_FAILURE;
    }
    if (!trace::check("plugin_start", [&] { return plugins.Start(root, window); })) {
        return EXIT_FAILURE;
    }

    const bool smokeTest = foundation.GetLaunchArg("smoke-test") != nullptr;
    const bool diagnose = qEnvironmentVariableIntValue("AGENTAPP_UI_TIMING") == 1;
    QElapsedTimer frame;
    qint64 longestGap = 0, slowestUpdate = 0;
    bool firstUpdate = trace::enabled();
    QTimer timer;
    QObject::connect(&timer, &QTimer::timeout, &app, [&]() {
        if (stopRequested.load(std::memory_order_relaxed)) {
            app.quit();
            return;
        }
        // Exceptions from plugins must not unwind through Qt's event dispatcher.
        try {
            if (diagnose) {
                const auto gap = frame.restart();
                if (gap > longestGap) app.setProperty("agentappMaxFrameGapMs", longestGap = gap);
                if (gap >= 100)
                    std::fprintf(stderr, "AgentApp UI gap_ms=%lld backlog=%d\n",
                        static_cast<long long>(gap), app.property("agentappCodexBacklog").toInt());
            }
            {
                trace::Phase phase(std::exchange(firstUpdate, false) ? "first_update" : nullptr);
                foundation.Update();
                plugins.Update();
            }
            if (diagnose) {
                const auto elapsed = frame.nsecsElapsed() / 1000;
                if (elapsed > slowestUpdate) app.setProperty("agentappMaxUpdateUs", slowestUpdate = elapsed);
            }
            if (smokeTest) {
                std::puts("AgentApp: Foundation and plugins completed one update.");
                app.quit();
            }
        } catch (const std::exception& error) {
            std::fprintf(stderr, "AgentApp: update failed: %s\n", error.what());
            app.exit(EXIT_FAILURE);
        } catch (...) {
            std::fputs("AgentApp: unexpected error during update.\n", stderr);
            app.exit(EXIT_FAILURE);
        }
    });
    {
        trace::Phase phase("workbench");
        window.MountWorkbench(plugins);
        window.show();
    }
    if (diagnose) frame.start();
    timer.start(smokeTest ? 0 : 16);
    trace::mark("event_loop", "begin");
    return trace::finish("event_loop", app.exec());
}

int launch(int argc, char** argv) {
    if (std::signal(SIGINT, requestStop) == SIG_ERR ||
        std::signal(SIGTERM, requestStop) == SIG_ERR) {
        trace::mark("shutdown_handlers", "failed");
        std::fputs("AgentApp: failed to install shutdown handlers.\n", stderr);
        return EXIT_FAILURE;
    }
    // Qt plugins can register application-destruction callbacks in their dependent libraries.
    // Keep those libraries loaded until QApplication has finished invoking the callbacks.
    std::optional<AgentApp::PluginHost> pluginStorage;
    trace::mark("qapplication", "begin");
    QApplication app(argc, argv);
    trace::mark("qapplication", "end");
    // Keep the profile namespace stable even when a launcher lowercases argv[0].
    QCoreApplication::setApplicationName(QStringLiteral("AgentApp"));
    trace::mark("foundation_create", "begin");
    Foundation::FoundationApi* foundation = CreateFoundation();
    trace::mark("foundation_create", foundation ? "end" : "failed");
    if (!foundation) {
        std::fputs("AgentApp: could not create Foundation.\n", stderr);
        return EXIT_FAILURE;
    }

    auto& plugins = pluginStorage.emplace(*foundation);
    int result = EXIT_FAILURE;
    {
        trace::mark("window_create", "begin");
        AgentApp::AgentMainWindow window;
        trace::mark("window_create", "end");
        try {
            result = run(app, *foundation, plugins, window, argc, argv);
        } catch (const std::exception& error) {
            std::fprintf(stderr, "AgentApp: %s\n", error.what());
        } catch (...) {
            std::fputs("AgentApp: unexpected startup error.\n", stderr);
        }
        plugins.Stop();
        // Destroy any remaining plugin widgets while their DLLs and Foundation are still alive.
        trace::mark("window_destroy", "begin");
    }
    trace::mark("window_destroy", "end");
    // Plugin code stays mapped until Foundation finishes destroying pending callbacks.
    trace::mark("foundation_release", "begin");
    ReleaseFoundation(foundation);
    trace::mark("foundation_release", "end");
    std::puts("AgentApp: Foundation released.");
    return result;
}

} // namespace

int main(int argc, char** argv) {
    trace::mark("main", "begin");
    // Report completion only after QApplication and the plugin libraries have shut down.
    return trace::finish("main", launch(argc, argv));
}
