#pragma once

#include "IToolRunModule.h"

// Only the dispatch adapter supplies a candidate root, ownership and ticket identity.
class IIsolatedCommand {
public:
    static bool IsFileTool(const QString& name) {
        return name == "ticket_list_directory" || name == "ticket_find_files" || name == "ticket_search_text"
            || name == "ticket_read_file" || name == "ticket_create_file" || name == "ticket_apply_patch"
            || name == "ticket_read_draft" || name == "ticket_get_changes" || name == "ticket_checkpoint";
    }
    static bool IsTool(const QString& name) {
        return name == "run_isolated_command" || name == "ticket_build" || IsFileTool(name);
    }
    virtual ~IIsolatedCommand() = default;
    virtual void ExecuteIsolated(const ProjectToolCall& call, const QStringList& writable, const QString& ticket,
                                 IToolRunModule::Completion completion) = 0;
};
