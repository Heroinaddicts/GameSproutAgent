#pragma once

#include "CodexAdapterModule.h"
#include "CodexExecutable.h"
#include "IToolRunModule.h"
#include "../Shared/ReaGuidance.h"
#include "../Shared/ReaRuntime.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QRegularExpression>
#include <QVariant>
#include <utility>
#include <vector>

// Owned by the loaded root. The native runtime starts the stdio peers and
// propagates their configuration to agents. Only the frontend for this grant
// receives its private endpoint. No client RPC supplies a command or a path.
struct CodexAdapterModule::McpRegistration {
    using File = CodexExecutable::Detail::PackageFile;
    IToolRunModule* owner;
    QString projectId;
    QString grant;
    QJsonObject servers;
    std::vector<std::unique_ptr<ProjectFileAccess::Directory>> directories;
    std::vector<std::unique_ptr<File>> scripts;

    McpRegistration(IToolRunModule* tools, const QString& project, const QString& token)
        : owner(tools), projectId(project), grant(token) {}
    ~McpRegistration() { revoke(); }
    bool active() const { return !grant.isEmpty() && owner->ReaServiceActive(grant); }
    void revoke() {
        if (!grant.isEmpty()) owner->RevokeReaService(std::exchange(grant,{}));
    }

    void configure(const QString& project, const QString& node, const QString& package, const QString& pipe) {
        if (node.isEmpty() || package.isEmpty()) return;
        auto base = QCoreApplication::applicationDirPath();
#if defined(Q_OS_MACOS) && defined(AGENTAPP_MAC_BUNDLE)
        if (!base.endsWith(".app/Contents/MacOS")) return;
        base = QDir::cleanPath(base + "/../Resources");
#endif
        const auto* app = QCoreApplication::instance();
        if (!pipe.isEmpty() && !grant.isEmpty()) {
            auto tools = ReaGuidance::tools();
            tools.append(owner->Definition().value("name").toString());
            add("rea",node,package,project,QDir(base).filePath("AgentReaMcp"),
                app->property("agentapp.reaMcpSha256").toByteArray(),tools,
                {{"AGENTAPP_REA_PIPE",pipe},{"AGENTAPP_REA_GRANT",grant}});
        }
        // The host can bind more packaged peers. Descriptors never supply
        // a command, arguments, environment, project authority or raw path.
        static const QRegularExpression component(QStringLiteral("\\A[A-Za-z0-9_-]{1,64}\\z"));
        const auto peers = app->property("agentapp.mcpPeers").toJsonArray();
        for (const auto& entry : peers) {
            const auto descriptor = entry.toObject();
            const auto name = descriptor["name"].toString();
            const auto folder = descriptor["directory"].toString();
            if (descriptor.size() != 4 || !component.match(name).hasMatch() ||
                !component.match(folder).hasMatch() || name == "rea" || name == "codex_apps" ||
                servers.contains(name)) continue;
            add(name,node,package,project,QDir(base).filePath(folder),descriptor["sha256"].toString().toLatin1(),
                descriptor["tools"].toArray(),{});
        }
    }

private:
    void add(const QString& name, const QString& node, const QString& package, const QString& project,
             const QString& path, const QByteArray& digest, const QJsonArray& tools, QJsonObject env) {
        if (digest.size() != 64 || tools.isEmpty() ||
            ReaRuntime::insideProject(project,path) || ReaRuntime::insideProject(path,project) ||
            ProjectFileAccess::isLink(QFileInfo(path))) return;
        QSet<QString> names;
        for (const auto& value : tools) {
            const auto tool = value.toString();
            if (tool.isEmpty() || tool.trimmed() != tool || names.contains(tool)) return;
            names.insert(tool);
        }
        auto directory = std::make_unique<ProjectFileAccess::Directory>(path);
        if (directory->resolved.isEmpty() || QFileInfo(path).canonicalFilePath() != directory->resolved) return;
        const auto file = QDir(directory->resolved).filePath("server.mjs");
        auto pin = std::make_unique<File>(file);
        QCryptographicHash hash(QCryptographicHash::Sha256);
        if (!pin->open() || pin->file.size() <= 0 || pin->file.size() > 1024*1024 ||
            !hash.addData(&pin->file) || pin->file.error() != QFileDevice::NoError ||
            !pin->matches() || hash.result().toHex() != digest) return;

        const QFileInfo home(QDir(package).filePath(".agentapp-no-config"));
        if (home.exists() || ProjectFileAccess::isLink(home)) return;
        env.insert("PATH",QDir::toNativeSeparators(QFileInfo(node).absolutePath()));
        for (const auto* key : {"HOME","USERPROFILE","LOCALAPPDATA","APPDATA","XDG_CONFIG_HOME",
                                "XDG_CACHE_HOME","TEMP","TMP","TMPDIR"})
            env.insert(key,QDir::toNativeSeparators(home.filePath()));
        const auto cwd = QDir::toNativeSeparators(package);
        const auto entry = QDir::toNativeSeparators(file);
        const QJsonArray args{"--permission",QStringLiteral("--allow-fs-read=") + cwd,
                              QStringLiteral("--allow-fs-read=") + entry,"--no-addons",
                              "--no-global-search-paths","--disallow-code-generation-from-strings",
                              "--max-old-space-size=192",entry};
        servers.insert(name,QJsonObject{
            {"command",QDir::toNativeSeparators(node)},{"args",args},{"cwd",cwd},
            {"env",env},{"env_vars",QJsonArray{}},{"enabled",true},{"required",false},
            {"startup_readiness","connection"},{"startup_timeout_sec",10},{"tool_timeout_sec",60},
            {"enabled_tools",tools},{"omit_tools_from",QJsonArray{"deferred","code_mode"}},
            {"tool_input_schema_max_bytes",65536}});
        directories.push_back(std::move(directory));
        scripts.push_back(std::move(pin));
    }
};
