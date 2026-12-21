#pragma once

#include "IToolRunModule.h"
#include "ProjectReadTools.h"
#include <functional>

class QProcess;
class ToolRunModule;
namespace IsolatedCommand {
#ifdef AGENT_TEST_TICKET_WRITES
// Only the separate write-recovery test executable can close the grant pipe.
inline void (*beforeGrant)(QProcess&) = nullptr;
inline int commandSeconds = 180;
#endif
// Called on the worker with the effective target and the actual input view.
enum class Reservation { Check, Commit, Withdraw, Retire };
using Reserve = std::function<bool(const QJsonObject&,Reservation,QString&)>;
#ifdef Q_OS_WIN
bool launcherRetired(const QJsonObject& lease);
bool guestRetired(const QJsonObject& lease,const QString& witness);
#endif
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
                                 const std::atomic_bool& cancelled, const ChildTestGrant* child,
                                 bool contracted, const Reserve& reserve);
}
