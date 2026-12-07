#pragma once

#include "IToolRunModule.h"
#include "ProjectReadTools.h"

namespace IsolatedCommand {
QJsonObject Definition();
ProjectReadTools::Result Execute(const ProjectToolCall& call, const QStringList& writable, const QString& ticket,
                                 const std::atomic_bool& cancelled);
}
