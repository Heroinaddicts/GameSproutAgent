#pragma once

#include <QStringView>

namespace TicketCapabilities {
// File queries use the workspace read grant. Inspect must also validate
// each input against the ticket's assigned directories.
enum class Handler { Unknown, File, Edit, Stage, Build, Process, Inspect };
// Independent queries may share a proposal with at most one Serial operation.
// Only queries may run in parallel. Single requires a separate decision.
// Exclusive needs its own host checks (e.g. a patch selector and version
// bound to read or draft evidence). No group grants execution or replay.
enum class Group { Query, Serial, Single, Exclusive };
struct Declaration {
    QStringView name;
    Handler handler;
    Group group;
};
// A duplicate name is a C++ redefinition, even when both rows assign the
// same group. Otherwise lookup would use the first row and JSON the last.
namespace Names {
#define TICKET_TOOL(name, handler, group) inline constexpr QStringView name = u"" #name;
#include "TicketTools.def"
#undef TICKET_TOOL
}

inline constexpr Declaration tools[] = {
#define TICKET_TOOL(name, handler, group) {Names::name, Handler::handler, Group::group},
#include "TicketTools.def"
#undef TICKET_TOOL
};
static_assert([] {
    for (const auto& tool : tools) {
        if (tool.handler == Handler::Unknown) return false;
        if (tool.group == Group::Query && tool.handler != Handler::File && tool.handler != Handler::Inspect) return false;
        if (tool.group == Group::Serial && tool.handler == Handler::Stage) return false;
    }
    return true;
}(), "Ticket tools require a handler, queries require File or Inspect and staged drafts cannot be queued");

inline const Declaration* lookup(QStringView name) {
    for (const auto& tool : tools)
        if (tool.name == name) return &tool;
    return nullptr;
}

inline Handler handler(QStringView name) {
    const auto* tool = lookup(name);
    return tool ? tool->handler : Handler::Unknown;
}

inline constexpr bool isInspection(Handler kind) {
    return kind == Handler::Inspect;
}

inline bool isInspection(QStringView name) {
    return isInspection(handler(name));
}

inline bool isQuery(QStringView name) {
    const auto* tool = lookup(name);
    return tool && tool->group == Group::Query;
}

inline bool isFileQuery(QStringView name) {
    const auto* tool = lookup(name);
    return tool && tool->handler == Handler::File && tool->group == Group::Query;
}

inline bool isTicketOnly(QStringView name) {
    const auto* tool = lookup(name);
    return tool && !isInspection(tool->handler);
}

inline bool isFileWrite(Handler kind) {
    return kind == Handler::Edit || kind == Handler::Stage;
}

inline bool isProcess(Handler kind) {
    return kind == Handler::Build || kind == Handler::Process;
}
}
