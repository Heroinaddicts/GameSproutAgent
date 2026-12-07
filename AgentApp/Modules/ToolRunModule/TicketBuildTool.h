#pragma once

#include <QJsonArray>
#include <QJsonObject>

namespace TicketBuildTool {
inline QJsonObject Definition() {
    const QJsonObject system{{"type","string"},{"enum",QJsonArray{"go","cmake"}}};
    return {{"name","ticket_build"},
            {"description","Compile the given Go package or CMake project in the current ticket. cwd is project-relative. "
                           "For an ordinary build supply system and cwd. The host places build output in this ticket's /tmp "
                           "and sets TMPDIR and the Go build cache there. For a Go plugin use mode=plugin. A successful fresh plugin build "
                           "returns artifact_path for loading inside this ticket's /tmp. Source is read-only. "
                           "A reused receipt proves a previous successful compilation of these inputs, references its original call, "
                           "and does not return an artifact directory. "
                           "This compiles code; runtime tests have separate results."},
            {"inputSchema",QJsonObject{{"type","object"},{"additionalProperties",false},{"required",QJsonArray{"system","cwd"}},
                {"properties",QJsonObject{{"system",system},{"cwd",QJsonObject{{"type","string"}}},
                    {"mode",QJsonObject{{"type","string"},{"enum",QJsonArray{"default","plugin"}},{"description","Go only."}}}}}}}};
}
}
