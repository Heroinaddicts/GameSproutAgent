#pragma once

#include "IToolRunModule.h"

// Only the dispatch adapter supplies a candidate root, ownership and ticket identity.
class IIsolatedCommand {
public:
    // The exact set that budget_guard.FILE_QUERIES can admit as a batch.
    static bool IsFileQuery(const QString& name) {
        return name == "ticket_list_directory" || name == "ticket_find_files" || name == "ticket_search_text"
            || name == "ticket_read_file";
    }
    static bool IsFileTool(const QString& name) {
        return IsFileQuery(name) || name == "ticket_create_file" || name == "ticket_apply_patch"
            || name == "ticket_stage_text" || name == "ticket_read_draft" || name == "ticket_get_changes" || name == "ticket_checkpoint";
    }
    static bool IsTool(const QString& name) {
        return name == "run_isolated_command" || name == "ticket_build" || IsFileTool(name);
    }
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
    virtual void ExecuteIsolated(const ProjectToolCall& call, const QStringList& writable, const QString& ticket,
                                 IToolRunModule::Completion completion) = 0;
};
