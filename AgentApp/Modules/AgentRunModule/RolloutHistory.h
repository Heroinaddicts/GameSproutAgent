#pragma once
#include "IAgentHistory.h"
#include <QHash>

QHash<QString,QList<AgentTraceEvent>> ReadRolloutHistory(const QString& session,const QString& thread,const QString& path);
