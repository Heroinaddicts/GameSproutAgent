#pragma once

#include "AgentLauncherApi.h"
#include <QDir>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>

enum class ProjectCollaborationMode { Serial, Parallel };

struct AgentProject {
    QString id;
    QString name;
    QString path;
    QString initialMainModelProfileId;
    QString outputDirectory; // Absolute path, including Windows mapped drives. Created on first output.
    QStringList additionalDirectories; // Explicit project lead workspaces. Never implied by outputDirectory.
    QString rootDriveIdentity; // UNC share of the selected drive. Empty for local, null until first validation.
    QMap<QString, QString> directoryDriveIdentities; // Configured directories on other volumes only.

    bool onProjectVolume(const QString& absolutePath) const {
#ifdef Q_OS_WIN
        return path.size() >= 3 && path.mid(1,2) == ":/" &&
               absolutePath.startsWith(path.left(3),Qt::CaseInsensitive);
#else
        return path.startsWith('/') && absolutePath.startsWith('/') && !absolutePath.startsWith("//");
#endif
    }

    QString configuredDirectoryFor(const QString& absolutePath) const {
        const auto input = QDir::fromNativeSeparators(absolutePath);
        if (input.startsWith("//") || input.contains(QChar::Null) || input.split('/').contains("..") ||
            !QDir::isAbsolutePath(input)) return {};
        const auto target = QDir::cleanPath(input);
        QString result;
        const auto match = [&](const QString& directory) {
#ifdef Q_OS_WIN
            constexpr auto sensitivity = Qt::CaseInsensitive;
#else
            constexpr auto sensitivity = Qt::CaseSensitive;
#endif
            if (directory.size() > result.size() && target.startsWith(directory,sensitivity) &&
                (target.size() == directory.size() || target.at(directory.size()) == '/')) result = directory;
        };
        for (const auto& directory : additionalDirectories) match(directory);
        match(outputDirectory);
        return result;
    }

    // Identity only. Callers still enforce the selected workspace/output scope.
    QString driveIdentityFor(const QString& absolutePath) const {
        const auto path = QDir::fromNativeSeparators(absolutePath);
        if (onProjectVolume(path) && !path.contains(QChar::Null) && !path.split('/').contains("..")) return rootDriveIdentity;
        return directoryDriveIdentities.value(configuredDirectoryFor(path));
    }
};

class IProjectModule : public AgentApp::IAgentModule {
public:
    virtual QList<AgentProject> Projects() const = 0;
    virtual QString ActiveProjectId() const = 0;
    virtual QString DataDirectory() const = 0;
    // Opens the existing workspace directory and selects its persistent project identity.
    virtual bool OpenProject(const QString& path, QString& error) = 0;
    virtual bool SelectProject(const QString& projectId, QString& error) = 0;
    virtual quint64 Subscribe(std::function<void()> listener) = 0;
    virtual void Unsubscribe(quint64 subscription) = 0;
    virtual ProjectCollaborationMode ExecutionMode() const = 0;
    virtual bool SetExecutionMode(ProjectCollaborationMode mode, QString& error) = 0;
    // Host thread only. A snapshot for this id/path can constrain the first
    // binding after an asynchronous check. It can never replace a stored grant.
    virtual bool CheckProjectRoot(const QString& projectId, AgentProject& project, QString& error) = 0;
    // First use of a configured directory. Execution must still check its current drive.
    virtual bool BindProjectDirectory(const QString& projectId, const QString& directory,
                                      AgentProject& project, QString& error) = 0;
};
