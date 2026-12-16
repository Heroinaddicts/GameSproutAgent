#include "Delegation.h"
#include <QJsonDocument>

namespace Delegation {
QJsonObject Definition() {
    const QJsonObject string{{"type", "string"}};
    const QJsonObject fields{
        {"title", string}, {"goal", string}, {"scope", string}, {"input", string}, {"acceptance", string},
        {"kind", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"read", "test"}}}},
        {"budget", QJsonObject{{"type", "integer"}, {"enum", QJsonArray{8192,16384,32768,65536}}}}};
    const QJsonObject task{{"type","object"}, {"properties",fields}, {"additionalProperties",false},
                           {"required",QJsonArray{"kind","goal","scope","input","acceptance"}}};
    const QJsonObject tasks{{"type","array"}, {"minItems",1}, {"maxItems",4}, {"items",task}};
    return {{"name","delegate_tasks"},
            {"description","Delegate independent goals inside your own session's assigned directories to one-turn, isolated agents. "
                           "They inherit the caller's roots. To have another configured session inspect or change its files, "
                           "use collaboration_request with that session's peer ID. "
                           "Put independent tasks in one batch. Each child starts without inherited native history, MCP, "
                           "execution environments or local instructions. It receives the assignment, frozen project "
                           "specification and host-authorized context, with its own token budget. Omit budget to use 8192 for a focused read "
                           "or 16384 for a test; select 32768/65536 only when a larger input warrants it. A read child uses project read tools. "
                           "A test child can only run existing Go or CMake tests with ticket_build(mode=test) "
                           "when published, in its own managed read-only copy. "
                           "The returned evidence comes from the host's recorded tool calls. Cite the returned file "
                           "excerpts and managed test outcomes directly. Children have no shell, edits or nested delegation."},
            {"inputSchema",QJsonObject{{"type","object"}, {"properties",QJsonObject{{"tasks",tasks}}},
                {"additionalProperties",false}, {"required",QJsonArray{"tasks"}}}}};
}

QByteArray Identity(const ProjectToolCall& c) {
    return QJsonDocument(QJsonArray{c.sessionId,c.threadId,c.turnId,c.callId}).toJson(QJsonDocument::Compact);
}

QList<AgentTaskSpec> Parse(const QJsonObject& args, QString& error) {
    const auto list = args.value("tasks").toArray();
    if (args.size() != 1 || list.isEmpty() || list.size() > 4) {
        error = QStringLiteral("一次委派需要 1 至 4 个独立任务。");
        return {};
    }
    QList<AgentTaskSpec> specs;
    for (const auto value : list) {
        const auto row = value.toObject();
        AgentTaskSpec s;
        s.goal = row["goal"].toString().trimmed();
        s.scope = row["scope"].toString().trimmed();
        s.input = row["input"].toString().trimmed();
        s.acceptance = row["acceptance"].toString().trimmed();
        s.kind = row["kind"].toString();
        s.title = row["title"].toString().trimmed();
        if (s.title.isEmpty()) s.title = s.goal.left(60);
        s.budgetTokens = row.contains("budget") ? row["budget"].toInt() : (s.kind == "test" ? 16384 : 8192);
        if (s.goal.isEmpty() || s.scope.isEmpty() || !row["input"].isString() || s.acceptance.isEmpty() ||
            (s.kind != "read" && s.kind != "test") ||
            !QList<int>{8192,16384,32768,65536}.contains(s.budgetTokens)) {
            error = QStringLiteral("子任务需要目标、范围、输入、完成条件、read/test 类型和一个有效的子 Agent 预算。");
            return {};
        }
        specs.append(s);
    }
    return specs;
}

QString Prompt(const AgentTaskSpec& s) {
    return QStringLiteral("任务：%1\n目标：%2\n工作范围：%3\n输入：%4\n完成条件：%5")
        .arg(s.title,s.goal,s.scope,s.input,s.acceptance);
}
}
