#pragma once

#include "IToolRunModule.h"
#include "ProjectReadTools.h"

class ToolRunModule;
namespace TicketFileTools {
QJsonArray Definitions();
// Only the live host can issue this after checking the project, dispatch turn
// and delivery scope. A path or outputDirectory on its own is never a grant.
class OutputGrant final {
    friend class ::ToolRunModule;
    explicit OutputGrant(const QString& id) : workspaceId(id) {}
public:
    const QString workspaceId;
};
bool outputRequest(const ProjectToolCall& call);
struct Binding {
    QString directory, store;
    QJsonObject identity;
    // Execution supplies the authorized scope. Receipt capture and recovery inspect the saved scope.
    bool load(const ProjectToolCall& call, const QString& ticket, const QStringList* writable = nullptr);
};
ProjectReadTools::Result Execute(const ProjectToolCall& call, const QStringList& writable, const QString& ticket,
                                 const std::atomic_bool& cancelled, const QStringList& readReceipts = {},
                                 const QString& receiptDirectory = {}, const OutputGrant* grant = nullptr);
}
