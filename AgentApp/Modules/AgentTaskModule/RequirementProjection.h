#pragma once

#include <QJsonObject>

struct RequirementGroup;
class ICollaborationModule;

QJsonObject ProjectRequirement(const RequirementGroup& group, const QString& project, const QJsonObject& spec,
                               bool current, bool busy, const ICollaborationModule* collaboration, const QString& root);
