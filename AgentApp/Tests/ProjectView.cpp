#include "IProjectModule.h"
#include "ISessionModule.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QDebug>
#include <QJsonArray>
#include <QJsonObject>
#include <cstdio>
#include <stdexcept>
#ifdef Q_OS_WIN
#include <QFile>
#include <QJsonDocument>
#include <QLockFile>
#include <QRegularExpression>
#include <QScopeGuard>
#include <qt_windows.h>
#endif

namespace {
class ProjectView final : public AgentApp::IAgentView {
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    bool removedWhileConnected_ = false;

#ifdef Q_OS_WIN
    bool staleMarkerVerified_ = true;

    void BeforeInitialize(AgentApp::AgentViewApi*) override {
        if (qEnvironmentVariable("AGENT_PROJECT_STAGE") != "fresh") return;
        const auto profile = QDir(qEnvironmentVariable("AGENTAPP_DATA_DIR"));
        if (!QDir().mkpath(profile.path())) {
            staleMarkerVerified_ = false;
            return;
        }
        // An abandoned marker can match this process's recycled PID and name.
        // A live owner is tested separately by Agent.Execution.ProfileExit.
        QLockFile previous(profile.filePath("previous.lock"));
        const auto marker = profile.filePath("client.lock");
        qint64 pid = 0;
        QString host, process;
        staleMarkerVerified_ = previous.tryLock(0) && QFile::copy(profile.filePath("previous.lock"), marker)
            && QLockFile(marker).getLockInfo(&pid, &host, &process)
            && pid == QCoreApplication::applicationPid()
            && process == QFileInfo(QCoreApplication::applicationFilePath()).completeBaseName();
    }
#endif

    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api, projects_, ProjectModule)
            && (qEnvironmentVariable("AGENT_PROJECT_STAGE") != "reopen"
                || AgentGetModule(api, sessions_, SessionModule));
    }

    bool renameFirst(const QString& id, const QString& name, QString& error) {
#ifdef Q_OS_WIN
        // Exercise atomic snapshot replacement through the production project transaction.
        QDir profile(projects_->DataDirectory());
        const auto path = profile.filePath("desktop-projects.json");
        const auto read = [&] {
            QFile file(path);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
        };
        const auto files = [&] {
            return profile.entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
        };
        const auto original = read();
        const auto before = files();
        const auto label = projects_->Projects().first().name;
        if (original.isEmpty() || label == name) return false;
        for (const bool allow : {false, true}) {
            const auto share = FILE_SHARE_READ | FILE_SHARE_WRITE | (allow ? FILE_SHARE_DELETE : 0);
            const auto held = CreateFileW(QDir::toNativeSeparators(path).toStdWString().c_str(),
                                          GENERIC_READ, share, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (held == INVALID_HANDLE_VALUE) return false;
            const auto close = qScopeGuard([&] { CloseHandle(held); });
            error.clear();
            if (projects_->RenameProject(id, name, error) != allow || files() != before) return false;
            if (!allow) {
                if (read() != original || projects_->Projects().first().name != label ||
                    !error.contains(QRegularExpression(QStringLiteral("\\[stage=atomic_replace win32=[1-9][0-9]*\\]$"))))
                    return false;
                continue;
            }
            QByteArray bytes(original.size() + 1, '\0');
            DWORD count = 0;
            if (!ReadFile(held, bytes.data(), DWORD(bytes.size()), &count, nullptr)
                || bytes.left(count) != original) return false;
            const auto saved = QJsonDocument::fromJson(read()).object()["projects"].toArray();
            if (saved.size() != 1 || saved.first().toObject()["name"].toString() != name) return false;
        }
        return true;
#else
        return projects_->RenameProject(id, name, error);
#endif
    }

    bool Launch(AgentApp::AgentViewApi*) override {
        const auto stage = qEnvironmentVariable("AGENT_PROJECT_STAGE");
        const QDir base(qEnvironmentVariable("AGENT_PROJECT_ROOT"));
        const auto first = base.filePath(QStringLiteral("工程 A & B"));
        const auto second = base.filePath("second");
        const auto name = QStringLiteral("保留在列表中的工程");
        QString error;
        AgentProject project;
        const auto check = [&](bool valid, const char* step) {
            if (!valid) qCritical() << stage << step << error;
            return valid;
        };
        // Only the production module may reject malformed project metadata.
        // If launch got this far, return success so the negative test fails.
        if (stage == "damaged") return true;
#ifdef Q_OS_WIN
        if (!check(staleMarkerVerified_, "failed to seed abandoned profile lock")) return false;
#endif
        if (stage == "removed")
            return check(projects_->Projects().isEmpty() && projects_->ActiveProjectId().isEmpty(),
                         "removed projects reappeared on restart");
        if (stage == "reopen")
            return check(projects_->Projects().isEmpty() && projects_->OpenProject(first, error)
                         && projects_->ActiveProjectId() == qEnvironmentVariable("AGENT_PROJECT_ID"),
                         "reopening the same project lost its identity");
        if (stage == "restore") {
            const auto rows = projects_->Projects();
            const auto id = projects_->ActiveProjectId();
            if (!check(rows.size() == 2 && !id.isEmpty() && projects_->CheckProjectRoot(id, project, error)
                    && project.id == id && project.name == name && QFileInfo(project.path) == QFileInfo(first),
                    "active project identity or name changed")) return false;
            const auto other = rows.first().id == id ? rows.last().id : rows.first().id;
            if (!check(projects_->RemoveProject(other, error) && projects_->Projects().size() == 1
                    && projects_->ActiveProjectId() == id, "unrelated removal changed the active project")) return false;
            if (!check(!projects_->SelectProject(other, error) && !projects_->RemoveProject(other, error)
                    && !projects_->CheckProjectRoot(other, project, error), "removed ID remains usable")) return false;
            return check(projects_->RemoveProject(id, error) && projects_->Projects().isEmpty()
                         && projects_->ActiveProjectId().isEmpty(), "last project removal");
        }
        if (stage == "identity")
            return check(!projects_->CheckProjectRoot(projects_->ActiveProjectId(), project, error)
                         && !error.isEmpty(), "changed project or drive identity accepted");
        if (!check(stage == "fresh" && projects_->Projects().isEmpty(), "unexpected fixture state")) return false;
        if (!check(!projects_->OpenProject(base.filePath("plain.txt"), error)
                && !projects_->OpenProject("second", error)
                && !projects_->OpenProject(base.filePath("second/../second"), error)
                && projects_->Projects().isEmpty(), "invalid directory became a project")) return false;
        if (!check(projects_->OpenProject(first, error), "open first project")) return false;
        const auto id = projects_->ActiveProjectId();
        if (!check(!id.isEmpty() && projects_->CheckProjectRoot(id, project, error)
                && QFileInfo(project.path) == QFileInfo(first)
                && project.rootDriveIdentity.isEmpty() == !qEnvironmentVariableIsSet("AGENT_PROJECT_MAPPED")
                && projects_->OpenProject(first, error) && projects_->Projects().size() == 1
                && projects_->ActiveProjectId() == id, "duplicate project or invalid binding")) return false;
        if (!check(!projects_->RenameProject(id, QStringLiteral("   "), error)
                && !projects_->RenameProject("unknown", name, error), "invalid rename succeeded")) return false;
        int changed = 0;
        const auto subscription = projects_->Subscribe([&] { ++changed; });
        const bool renamed = renameFirst(id, name, error);
        projects_->Unsubscribe(subscription);
        if (!check(renamed && changed == 1 && projects_->OpenProject(second, error)
                && projects_->ActiveProjectId() != id && projects_->SelectProject(id, error)
                && projects_->Projects().size() == 2 && projects_->ActiveProjectId() == id && changed == 1,
                "rename, selection or listener lifetime")) return false;
        return true;
    }

    void Update(AgentApp::AgentViewApi*) override {
        if (!sessions_) return;
        const auto state = sessions_->Snapshot();
        if (!state["error"].toString().isEmpty()) throw std::runtime_error(state["error"].toString().toStdString());
        if (!state["canSend"].toBool()) return;
        const auto threads = state["threads"].toArray();
        if (state["projectId"] != projects_->ActiveProjectId() || state["threadId"] != "returning"
            || threads.size() != 1 || threads.first().toObject()["id"] != "returning"
            || state["permission"] != "read-only" || state["profileId"] != "local")
            throw std::runtime_error("Restored a foreign thread or changed its read-only binding");
        if (!removedWhileConnected_) {
            removedWhileConnected_ = true;
            const auto saved = projects_->Projects().first();
            QString error;
            if (!projects_->RemoveProject(saved.id, error)) throw std::runtime_error(error.toStdString());
            const auto cleared = sessions_->Snapshot();
            if (!cleared["threadId"].toString().isEmpty() || !cleared["threads"].toArray().isEmpty()
                || !cleared["messages"].toArray().isEmpty() || cleared["canSend"].toBool())
                throw std::runtime_error("Project removal kept the old thread active");
            if (!projects_->OpenProject(saved.path, error) || projects_->ActiveProjectId() != saved.id)
                throw std::runtime_error("Re-adding a removed project changed its identity");
            return;
        }
        std::puts("Read-only selection restored after connected project removal");
        QCoreApplication::quit();
    }

    void Release(AgentApp::AgentViewApi*) override {}
};
}

AgentViewInstance(ProjectView)
