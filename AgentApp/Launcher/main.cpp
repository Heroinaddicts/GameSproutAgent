#include "AgentMainWindow.h"
#include "FoundationExport.h"
#include "PluginHost.h"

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

namespace {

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
    if (!foundation.Initialize(argc, argv) || !foundation.Launch()) {
        std::fputs("AgentApp: Foundation startup failed.\n", stderr);
        return EXIT_FAILURE;
    }
    const auto root = pluginRoot();
    if (root.empty() || !std::filesystem::is_directory(root)) {
        std::fputs("AgentApp: plugin root must be an existing directory.\n", stderr);
        return EXIT_FAILURE;
    }
    if (!plugins.Start(root, window)) {
        return EXIT_FAILURE;
    }

    const bool smokeTest = foundation.GetLaunchArg("smoke-test") != nullptr;
    const bool diagnose = qEnvironmentVariableIntValue("AGENTAPP_UI_TIMING") == 1;
    QElapsedTimer frame;
    qint64 longestGap = 0, slowestUpdate = 0;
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
            foundation.Update();
            plugins.Update();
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
    window.MountWorkbench(plugins);
    window.show();
    if (diagnose) frame.start();
    timer.start(smokeTest ? 0 : 16);
    return app.exec();
}

} // namespace

int main(int argc, char** argv) {
    if (std::signal(SIGINT, requestStop) == SIG_ERR ||
        std::signal(SIGTERM, requestStop) == SIG_ERR) {
        std::fputs("AgentApp: failed to install shutdown handlers.\n", stderr);
        return EXIT_FAILURE;
    }
    // Qt plugins can register application-destruction callbacks in their dependent libraries.
    // Keep those libraries loaded until QApplication has finished invoking the callbacks.
    std::optional<AgentApp::PluginHost> pluginStorage;
    QApplication app(argc, argv);
    // Keep the profile namespace stable even when a launcher lowercases argv[0].
    QCoreApplication::setApplicationName(QStringLiteral("AgentApp"));
    Foundation::FoundationApi* foundation = CreateFoundation();
    if (!foundation) {
        std::fputs("AgentApp: could not create Foundation.\n", stderr);
        return EXIT_FAILURE;
    }

    auto& plugins = pluginStorage.emplace(*foundation);
    int result = EXIT_FAILURE;
    {
        AgentApp::AgentMainWindow window;
        try {
            result = run(app, *foundation, plugins, window, argc, argv);
        } catch (const std::exception& error) {
            std::fprintf(stderr, "AgentApp: %s\n", error.what());
        } catch (...) {
            std::fputs("AgentApp: unexpected startup error.\n", stderr);
        }
        plugins.Stop();
        // Destroy any remaining plugin widgets while their DLLs and Foundation are still alive.
    }
    // Plugin code stays mapped until Foundation finishes destroying pending callbacks.
    ReleaseFoundation(foundation);
    std::puts("AgentApp: Foundation released.");
    return result;
}
