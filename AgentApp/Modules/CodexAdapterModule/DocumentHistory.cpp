#include "DocumentHistory.h"
#include "IProjectModule.h"
#include "OutputDraft.h"
#include "../Shared/OutputIntent.h"
#include "../Shared/ProjectOutputPath.h"
#include "../Shared/TaskIntent.h"

namespace DocumentOutput {
namespace {
void notePublished(QStringList& sources, const QString& file) {
    if (file.isEmpty()) return;
    sources.append(file);
    while (sources.size() > 8) sources.removeFirst();
}
} // namespace

std::optional<Policy> History::plan(const QString& actor, const QString& thread, const AgentProject& project,
                                    const QString& text, bool user, QString& error) const {
    const bool continuation = user && TaskIntent::continuation(text);
    const auto& request = continuation && !lastUserRequest.isEmpty() ? lastUserRequest : text;
    // A correction is a new deliverable. Only an explicit "continue" may
    // resume an existing draft and task id. Rebind all permissions here.
    const auto document = OutputIntent::planDocument(request, project.path, project.outputDirectory,
        user && !sources.isEmpty() ? sources.last() : QString{});
    const auto& plan = document.destination;
    if (!plan.error.isEmpty()) { error = plan.error; return std::nullopt; }
    Policy output{project.id, plan.guarded ? plan.directory : project.outputDirectory, {}};
    output.guarded = plan.guarded;
    output.fileName = plan.guarded ? plan.fileName : QString{};
    output.projectCommands = document.projectCommands;
    output.readOnly = document.readOnly;
    output.workflow = continuation ? QStringLiteral("standard") : document.workflow;
    if (user) {
        output.userRequest = request;
        output.hostBound = document.hostBound;
        output.revision = document.revision;
        output.suggestedName = document.suggestedName;
        output.continuation = continuation;
        output.partsRequired = document.partsRequired;
        output.pathOnly = document.pathOnly;
        output.usesPriorDocument = document.usesPriorDocument();
        const bool follow = output.continuation && !lastUserTurn.isEmpty();
        if (follow) output.sourceTurn = lastUserTurn;
        output.taskId = follow ? lastTaskId :
            OutputDraftStore::taskId(actor,thread,lastUserTurn,request);
    }
    return output;
}

bool History::start(Policy& output, const QString& turn) {
    output.turnId = turn;
    if (output.userRequest.isEmpty()) return false;
    if (output.sourceTurn.isEmpty()) output.sourceTurn = turn;
    lastUserRequest = output.userRequest;
    if (!output.usesPriorDocument && !output.continuation) sources.clear();
    lastUserTurn = output.sourceTurn;
    lastTaskId = output.taskId;
    return !output.continuation;
}

void History::published(const QString& file) {
    notePublished(sources,file);
}

QString publicationError(const QString& status, const QString& error, const QString& path, bool pending) {
    if (status != "completed" || !error.isEmpty() || path.isEmpty()) return error;
    return pending
        ? QStringLiteral("分段输出未完成。未收到 %1 的最终写入回执，请先核对输出目录。").arg(path)
        : QStringLiteral("分段输出未完成。%1 尚未发布，在原会话发送“继续”可核对已保存的分段并续写。").arg(path);
}

void Replay::begin() {
    pending.clear();
    userTurn = false;
    turnDocument.clear();
}

void Replay::user(History& history, const QString& actor, const QString& thread,
                  const QString& turn, const QString& text) {
    userTurn = true;
    if (TaskIntent::continuation(text)) {
        // An interrupted/failed turn can still leave a durable
        // staged prefix. Only a successful publication closes it.
        pending = priorOutput;
    } else {
        // Keep the topic through a failed correction so a
        // later "continue" can recover it after a restart.
        if (!sources.isEmpty() &&
            !OutputIntent::planDocument(text, projectRoot, outputDirectory,
                                        sources.last()).usesPriorDocument())
            sources.clear();
        history.lastUserRequest = text;
        history.lastUserTurn = turn;
        history.lastTaskId = OutputDraftStore::taskId(actor,thread,precedingUserTurn,text);
        precedingUserTurn = turn;
    }
}

void Replay::observe(const QJsonObject& item) {
    if (!userTurn) return;
    if (item["type"] != "mcpToolCall" || item["server"] != "gamesprout_project" ||
        item["tool"] != "create_file" || item["status"] != "completed") return;
    const auto args = item["arguments"].toObject();
    const bool segmented = args.contains("part") || args.contains("final");
    if (segmented && (!args["final"].isBool() || args["part"].toInt() < 1)) return;
    const auto path = args["path"].toString();
    if (ProjectOutputPath::relative(path).isEmpty()) return;
    const auto receipt = item["result"].toObject();
    if (receipt["isError"].toBool()) return;
    const auto content = receipt["content"].toArray();
    if (content.size() != 1) return;
    const auto result = QJsonDocument::fromJson(content.first().toObject()["text"].toString().toUtf8()).object();
    if (!result["ok"].toBool() || result["path"] != path) return;
    if (segmented && !args["final"].toBool()) {
        if (result["staged"].toBool()) pending = path;
        return;
    }
    if (segmented && pending == path && !result["staged"].toBool() &&
        !result["output_path"].toString().isEmpty()) pending.clear();
    const auto file = OutputIntent::publishedDocument(path,result);
    if (!file.isEmpty()) turnDocument = file;
}

bool Replay::finish(QString& status, QString& error) {
    if (userTurn) {
        priorOutput = pending;
        notePublished(sources,turnDocument);
    }
    const auto result = publicationError(status,error,pending,false);
    if (result == error) return false;
    status = QStringLiteral("failed");
    error = result;
    return true;
}
} // namespace DocumentOutput
