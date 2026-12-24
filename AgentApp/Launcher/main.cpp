#include "AgentMainWindow.h"
#include "FoundationExport.h"
#include "PluginHost.h"
#include "StartupTrace.h"
#include <ReaManifest.h>
#ifdef AGENTAPP_TEST_HOST
#include "../Tests/TestHostBootstrap.h"
#include <McpFixtureManifest.h>
#include <QJsonArray>
#include <QJsonObject>
#endif
#ifdef AGENTAPP_CODEX_RELEASE
#include <CodexManifest.h>
#ifndef AGENTAPP_TEST_HOST
#include "../Modules/CodexAdapterModule/CodexExecutable.h"
#endif
#endif

#include <QApplication>
#include <QByteArray>
#include <QDir>
#include <QElapsedTimer>
#include <QTimer>
#include <QVariant>

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <optional>
#include <string_view>
#include <utility>

#if defined(AGENTAPP_MAC_BUNDLE) && !defined(AGENTAPP_TEST_HOST)
#include <libproc.h>
#include <unistd.h>
#endif

namespace {

namespace trace = AgentApp::StartupTrace;

std::atomic<bool> stopRequested{false};
static_assert(std::atomic<bool>::is_always_lock_free);

void requestStop(int) noexcept {
    stopRequested.store(true, std::memory_order_relaxed);
}

#if defined(AGENTAPP_MAC_BUNDLE) && !defined(AGENTAPP_TEST_HOST)
constexpr char bundlePluginError[] = "AgentApp: the bundle does not accept external Qt plugins or platform options.\n";

// Platform selection happens inside QApplication's constructor. qt.conf sets
// defaults but does not exclude additional environment and command-line paths.
bool prepareBundleQt(int argc, char** argv) {
    for (const auto* key : {"QT_PLUGIN_PATH", "QT_QPA_PLATFORM_PLUGIN_PATH", "QT_QPA_PLATFORMTHEME",
                            "QT_QPA_GENERIC_PLUGINS", "QT_STYLE_OVERRIDE", "QT_IM_MODULE", "QT_IM_MODULES"})
        qunsetenv(key);
    if (!qputenv("QT_QPA_PLATFORM","cocoa")) return false;
    bool verify = false;
    for (int i = 1; i < argc; ++i) {
        std::string_view option(argv[i]);
        if (option.starts_with("--verify-codex-runtime")) verify = true;
        if (option.starts_with("--")) option.remove_prefix(1);
        option = option.substr(0,option.find('='));
        if (option == "-platform" || option == "-platformpluginpath" || option == "-platformtheme" ||
            option == "-plugin" || option == "-style" ||
            option == "-stylesheet" || option == "-qmljsdebugger") {
            std::fputs(bundlePluginError, stderr);
            return false;
        }
    }
    if (verify) {
        QCoreApplication::setLibraryPaths({});
        return true;
    }
    char executable[PROC_PIDPATHINFO_MAXSIZE]{};
    if (proc_pidpath(::getpid(),executable,sizeof(executable)) <= 0) return false;
    const auto bin = QFileInfo(QFile::decodeName(executable)).canonicalPath();
    const auto root = QDir::cleanPath(bin + "/../PlugIns");
    const QFileInfo cocoa(root + "/platforms/libqcocoa.dylib");
    if (!bin.endsWith("/Contents/MacOS") || !cocoa.isFile() ||
        cocoa.canonicalFilePath() != cocoa.absoluteFilePath()) {
        std::fputs("AgentApp: missing or redirected bundle Cocoa platform plugin.\n",stderr);
        return false;
    }
    QCoreApplication::setLibraryPaths({root});
    return true;
}
#endif

// Validate only the installed runtime beside this executable. Run before
// QApplication, Foundation, plugin discovery and any access to a profile.
std::optional<int> verifyRuntime(int argc, char** argv) {
    constexpr std::string_view option = "--verify-codex-runtime";
    for (int i = 1; i < argc; ++i) {
        const std::string_view argument(argv[i]);
        if (!argument.starts_with(option)) continue;
        if (argc != 2 || argument != option) {
            std::fputs("AgentApp: --verify-codex-runtime takes no paths or other arguments.\n", stderr);
            return EXIT_FAILURE;
        }
#if defined(AGENTAPP_CODEX_RELEASE) && !defined(AGENTAPP_TEST_HOST)
        QCoreApplication application(argc, argv);
        QString error;
        const auto anchor = QByteArrayLiteral(AGENTAPP_CODEX_MANIFEST_SHA256);
        if (!CodexExecutable::verify(QCoreApplication::applicationDirPath(), anchor, error)) {
            std::fprintf(stderr, "AgentApp: %s\n", error.toUtf8().constData());
            return EXIT_FAILURE;
        }
        std::printf("AgentApp: verified codex-runtime manifest SHA-256 %s\n", anchor.constData());
        return EXIT_SUCCESS;
#else
        std::fputs("AgentApp: --verify-codex-runtime requires the Release production host.\n", stderr);
        return EXIT_FAILURE;
#endif
    }
    return std::nullopt;
}

bool selectPluginRoot(std::filesystem::path& directory) {
    QString root = QCoreApplication::applicationDirPath();
#ifdef AGENTAPP_TEST_HOST
    const QString prefix = QStringLiteral("--plugin-dir=");
    for (const QString& argument : QCoreApplication::arguments()) {
        if (!argument.startsWith(prefix) && argument != QStringLiteral("--plugin-dir")) continue;
        root = argument.mid(prefix.size());
    }
#endif
    if (root.isEmpty() || !QDir(root).exists()) {
        std::fputs("AgentApp: plugin root must be an existing directory.\n", stderr);
        return false;
    }
    directory = QDir(root).filesystemAbsolutePath();
    return true;
}

int run(QApplication& app, Foundation::FoundationApi& foundation, AgentApp::PluginHost& plugins,
        AgentApp::AgentMainWindow& window, const std::filesystem::path& root, int argc, char** argv) {
    if (!trace::check("foundation_initialize", [&] { return foundation.Initialize(argc, argv); }) ||
        !trace::check("foundation_launch", [&] { return foundation.Launch(); })) {
        std::fputs("AgentApp: Foundation startup failed.\n", stderr);
        return EXIT_FAILURE;
    }
    if (!trace::check("plugin_start", [&] { return plugins.Start(root, window); })) {
        return EXIT_FAILURE;
    }

#ifdef AGENTAPP_TEST_HOST
    const bool smokeTest = foundation.GetLaunchArg("smoke-test") != nullptr;
    const bool diagnose = AgentApp::TestHostBootstrap::uiTiming();
#else
    constexpr bool smokeTest = false;
    constexpr bool diagnose = false;
#endif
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
#ifdef AGENTAPP_TEST_HOST
    // The temporary profile must outlive both QApplication and the plugin libraries.
    AgentApp::TestHostBootstrap testHost;
#endif
    // Qt plugins can register application-destruction callbacks in their dependent libraries.
    // Keep those libraries loaded until QApplication has finished invoking the callbacks.
    std::optional<AgentApp::PluginHost> pluginStorage;
    trace::mark("qapplication", "begin");
    QApplication app(argc, argv);
    trace::mark("qapplication", "end");
    // Keep the profile namespace stable even when a launcher lowercases argv[0].
    QCoreApplication::setApplicationName(QStringLiteral("AgentApp"));
    static_assert(sizeof(AGENTAPP_REA_SERVICE_SHA256) == 65 && sizeof(AGENTAPP_REA_MCP_SHA256) == 65);
    app.setProperty("agentapp.reaServiceSha256", QByteArrayLiteral(AGENTAPP_REA_SERVICE_SHA256));
    app.setProperty("agentapp.reaMcpSha256", QByteArrayLiteral(AGENTAPP_REA_MCP_SHA256));
#ifdef AGENTAPP_CODEX_RELEASE
    static_assert(sizeof(AGENTAPP_CODEX_MANIFEST_SHA256) == 65);
    QCoreApplication::instance()->setProperty("agentapp.codexManifestSha256",
                                             QByteArrayLiteral(AGENTAPP_CODEX_MANIFEST_SHA256));
#endif
#ifdef AGENTAPP_TEST_HOST
    if (!testHost.configure()) return EXIT_FAILURE;
    if (app.arguments().contains(QStringLiteral("--test-mcp-fixture"))) {
        static_assert(sizeof(AGENTAPP_MCP_FIXTURE_SHA256) == 65);
        app.setProperty("agentapp.mcpPeers", QJsonArray{QJsonObject{
            {"name", "fixture"}, {"directory", "AgentMcpFixture"},
            {"sha256", QStringLiteral(AGENTAPP_MCP_FIXTURE_SHA256)}, {"tools", QJsonArray{"echo"}}}});
    }
#endif
    std::filesystem::path root;
    if (!trace::check("plugin_root", [&] { return selectPluginRoot(root); })) return EXIT_FAILURE;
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
            result = run(app, *foundation, plugins, window, root, argc, argv);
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
#ifndef AGENTAPP_TEST_HOST
    // Check the original arguments before Qt can consume them or load any plugins.
    for (int i = 1; i < argc; ++i) {
        std::string_view name(argv[i]);
        if (name.starts_with("--")) name.remove_prefix(1);
        name = name.substr(0, name.find('='));
        if (name == "-smoke-test" || name == "-plugin-dir" || name == "-test-mcp-fixture") {
            std::fputs("AgentApp: --smoke-test, --plugin-dir and --test-mcp-fixture require AgentAppTestHost.\n", stderr);
#ifdef AGENTAPP_MAC_BUNDLE
            if (name == "-plugin-dir") std::fputs(bundlePluginError, stderr);
#endif
            return EXIT_FAILURE;
        }
    }
#endif
#if defined(AGENTAPP_MAC_BUNDLE) && !defined(AGENTAPP_TEST_HOST)
    if (!prepareBundleQt(argc,argv)) return EXIT_FAILURE;
#endif
    if (const auto result = verifyRuntime(argc, argv)) return *result;
    trace::mark("main", "begin");
    // Report completion only after QApplication and the plugin libraries have shut down.
    return trace::finish("main", launch(argc, argv));
}
