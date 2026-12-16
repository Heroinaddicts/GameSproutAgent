#pragma once

#include <QJsonArray>
#include <QJsonObject>

namespace TicketBuildTool {
inline bool IsTest(const QJsonObject& args) {
    return args["mode"] == "test" && (args["system"] == "go" || args["system"] == "cmake");
}

inline QJsonObject Definition() {
    const QJsonObject system{{"type","string"},{"enum",QJsonArray{"go","cmake"}}};
    return {{"name","ticket_build"},
            {"description","Build or test the given Go package or CMake project in the current ticket. cwd is project-relative. "
                           "For an ordinary build supply system and cwd. For tests use mode=test. "
                           "The host places build output in this ticket's /tmp "
                           "and sets TMPDIR and the Go build cache there. For a Go plugin use mode=plugin. A successful fresh plugin build "
                           "returns artifact_path for loading inside this ticket's /tmp. Source is read-only. "
                           "A reused receipt proves a previous successful compilation of these inputs, references its original call, "
                           "and does not return an artifact directory. Only mode=test runs tests."},
            {"inputSchema",QJsonObject{{"type","object"},{"additionalProperties",false},{"required",QJsonArray{"system","cwd"}},
                {"properties",QJsonObject{{"system",system},{"cwd",QJsonObject{{"type","string"}}},
                    {"fresh",QJsonObject{{"type","boolean"},{"description","Set true to execute this build even on a cache hit."}}},
                    {"mode",QJsonObject{{"type","string"},{"enum",QJsonArray{"default","plugin","test"}},
                        {"description","test always runs Go tests in cwd or builds and runs CTest. At least one test must pass. "
                                       "Explicit default and plugin are Go only."}}}}}}}};
}
}
