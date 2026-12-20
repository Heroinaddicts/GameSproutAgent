#pragma once

#include "IToolRunModule.h"
#include "../Shared/TicketCapabilities.h"

// Only the dispatch adapter supplies a candidate root, ownership and ticket identity.
class IIsolatedCommand {
public:
    static QJsonObject TicketCapabilities() {
        static const auto capabilities = [] {
            using ::TicketCapabilities::Group;
            QJsonObject result;
            for (const auto& tool : ::TicketCapabilities::tools) {
                const auto name = tool.name.toString();
                switch (tool.group) {
                case Group::Query:     result.insert(name, "query"); break;
                case Group::Serial:    result.insert(name, "serial"); break;
                case Group::Single:    result.insert(name, "single"); break;
                case Group::Exclusive: result.insert(name, "exclusive"); break;
                }
            }
            return result;
        }();
        return capabilities;
    }
    static bool IsInspection(const QString& name) { return ::TicketCapabilities::isInspection(name); }
    static bool IsQuery(const QString& name) { return ::TicketCapabilities::isQuery(name); }
    static bool IsFileQuery(const QString& name) { return ::TicketCapabilities::isFileQuery(name); }
    static bool IsFileTool(const QString& name) {
        const auto kind = ::TicketCapabilities::handler(name);
        return kind == ::TicketCapabilities::Handler::File || ::TicketCapabilities::isFileWrite(kind);
    }
    static bool IsFileWrite(const QString& name) {
        return ::TicketCapabilities::isFileWrite(::TicketCapabilities::handler(name));
    }
    static bool IsFileEdit(const QString& name) {
        return ::TicketCapabilities::handler(name) == ::TicketCapabilities::Handler::Edit;
    }
    static bool IsProcessTool(const QString& name) {
        return ::TicketCapabilities::isProcess(::TicketCapabilities::handler(name));
    }
    // IsTool means declared for a ticket, including shared project inspections.
    // Use IsTicketOnly to exclude workspace-only handlers on the ordinary route.
    static bool IsTool(const QString& name) {
        return ::TicketCapabilities::lookup(name) != nullptr;
    }
    static bool IsTicketOnly(const QString& name) { return ::TicketCapabilities::isTicketOnly(name); }
    virtual ~IIsolatedCommand() = default;
    // After PrepareWorkspace and before binding the relay, including a new revision with no tools yet.
    virtual bool PrepareReceipts(const QString& projectId, const QString& sessionId, qint64 number,
                                 int revision, QString& error) = 0;
    // No ticket is inherited. The adapter authenticates the live parent and
    // child turns. The runner checks the task, run and current project roster.
    struct ChildTest {
        QString projectId, taskId, runId;
        QStringList scope;
    };
    virtual void ExecuteChildTest(const ProjectToolCall& call, const ChildTest& binding,
                                  IToolRunModule::Completion done) = 0;
    // Host-only facts for ticket shell and build calls. started=false means
    // the host did not grant execution. An empty object
    // means the operation or its workspace effects could not be verified.
    virtual QJsonObject ProcessEvidence(const ProjectToolCall& call) const = 0;
    virtual void ExecuteIsolated(const ProjectToolCall& call, const QStringList& writable, const QString& ticket,
                                 IToolRunModule::Completion completion) = 0;
};
