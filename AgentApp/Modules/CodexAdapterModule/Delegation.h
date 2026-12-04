#pragma once

#include "IAgentTaskModule.h"

namespace Delegation {
QJsonObject Definition();
QByteArray Identity(const ProjectToolCall& parent);
QList<AgentTaskSpec> Parse(const QJsonObject& args, QString& error);
QString Prompt(const AgentTaskSpec& spec);
}
