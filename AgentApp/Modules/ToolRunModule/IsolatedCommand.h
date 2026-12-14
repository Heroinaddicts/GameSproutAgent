#pragma once

#include "IToolRunModule.h"
#include "ProjectReadTools.h"

namespace IsolatedCommand {
QJsonObject Definition();
QJsonObject ProjectCommandDefinition();
QJsonObject ExportDefinition();
ProjectReadTools::Result Export(const ProjectToolCall& call, const std::atomic_bool& cancelled);
ProjectReadTools::Result Execute(const ProjectToolCall& call, const QStringList& writable, const QString& ticket,
                                 const std::atomic_bool& cancelled);
}
