#pragma once

#include "AgentLauncherApi.h"
#include "../Shared/TicketCapabilities.h"
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <atomic>
#include <memory>

struct ProjectToolCall {
    QString sessionId;
    QString threadId;
    QString turnId;
    QString callId;
    QString cwd;
    QString name;
    QJsonObject arguments;
    qint64 ticketNumber = 0; // Bound by the host after validating the native turn.
    int ticketRevision = 0;
    QString ticketDirectory; // Trusted metadata outside the project, never supplied by the model.
    std::shared_ptr<std::atomic_bool> cancelled; // Live RPC only. Never part of a persisted receipt.
    QString outputDirectory; // Host-confirmed absolute directory for this turn's @output/ creation only.
    bool verificationOnly = false; // Host-bound restriction, never a tool argument or an approval grant.
    QString rootDriveIdentity; // Host snapshot for the project drive. Never provided by a tool argument.
    QString outputDriveIdentity; // Null for a one-off destination with no registered drive identity.
    // Frozen by the host for temporary work only. Never grants publication rights.
    QString scratchDirectory;
    QString scratchDriveIdentity;
    QString scratchDataDirectory; // Supplied by ToolRunModule only; never in arguments or receipts.
};

struct ProjectToolRecord {
    ProjectToolCall call;
    QString status; // running, completed, failed, cancelled, unknown
    QString summary;
    qint64 startedMs = 0;
    QString workspaceId; // Host evidence captured before starting a ticket operation.
    QJsonObject childTest; // Frozen host identity and test roots for non-ticket child verification.
    QString processAction; // Same-turn reservation, independent of the native call ID.
    QString processCandidate; // Digest of the filtered input view at execution grant.
    QJsonObject processEvidence; // Trusted metadata only. Never populated from command output.
};

class IToolRunModule : public AgentApp::IAgentModule {
public:
    using Completion = std::function<void(bool, const QString&)>;
    // Project reads may be admitted under a read-only grant. The worker still
    // resolves the selected root and checks each path against that grant.
    static bool IsProjectRead(const QString& name) {
        return name == "read_file" || name == "list_directory" || name == "search_text"
            || TicketCapabilities::isInspection(name);
    }
    virtual QJsonArray Definitions() const = 0;
    // Private field roles, keyed by tool and argument. Never grants access to a tool.
    virtual QJsonObject LearnableReadControls() const = 0;
    // 主线程接收协议调用和回传结果，文件操作在后台执行。
    virtual void Execute(const ProjectToolCall& call, Completion completion) = 0;
    virtual void Cancel(const QString& sessionId, const QString& turnId) = 0;
    virtual QList<ProjectToolRecord> Records(const QString& sessionId) const = 0;
    // Display snapshots can initially be empty. Subscribe for the completed load.
    // Command replay and write validation must use authoritative Records().
    virtual QList<ProjectToolRecord> DisplayRecords(const QString& sessionId) = 0;
    // Do not admit a new command until cold receipt recovery is authoritative.
    virtual void WhenReady(const QString& sessionId, std::function<void()> ready) = 0;
    virtual quint64 Subscribe(std::function<void(const QString&)> listener) = 0;
    virtual void Unsubscribe(quint64 subscription) = 0;
    // Schedule a background lease scan after a native process tree stops.
    virtual void RecoverNativeScratch(const QString& directory, const QString& driveIdentity) = 0;
};
