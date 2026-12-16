#pragma once
#include "IAgentTaskModule.h"
#include "IApprovalModule.h"
#include <QHash>

namespace TaskReceipt {
struct Result {
    QString status, text;
    QJsonObject json;
};
Result Build(const AgentTaskRecord& task, const QString& thread, const QString& turn, QString status,
             const QString& answer, QString message, const QList<ProjectToolRecord>& tools,
             const QList<ProjectCommandRecord>& commands, int byteLimit,
             const QHash<QString,QJsonObject>& testProofs = {});
}
