#pragma once

#include "IToolRunModule.h"
#include "ProjectReadTools.h"

class ToolRunModule;
namespace IsolatedCommand {
class ChildTestGrant final {
    friend class ::ToolRunModule;
    explicit ChildTestGrant(const QString& id) : execution(id) {}
public:
    const QString execution;
};
QJsonObject Definition();
QJsonObject ProjectCommandDefinition();
QJsonObject ExportDefinition();
ProjectReadTools::Result Export(const ProjectToolCall& call, const std::atomic_bool& cancelled);
ProjectReadTools::Result Execute(const ProjectToolCall& call, const QStringList& writable, const QString& ticket,
                                 const std::atomic_bool& cancelled, const ChildTestGrant* child = nullptr,
                                 bool contracted = false);
}
