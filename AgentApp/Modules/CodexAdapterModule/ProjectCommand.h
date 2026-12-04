#pragma once

#include "IApprovalModule.h"

namespace ProjectCommand {
QJsonObject Definition();
bool Parse(const ProjectToolCall& call, QStringList& command, QString& reason, QString& error);
}
