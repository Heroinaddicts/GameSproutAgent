#pragma once

#include <QJsonObject>
#include <QMap>

struct RequirementGroup;
class ICollaborationModule;

QJsonObject ProjectRequirement(const RequirementGroup& group, const QString& project, const QJsonObject& spec,
                               bool current, bool busy, const ICollaborationModule* collaboration,
                               QMap<qint64,QJsonObject>* acceptedChecks = nullptr);
