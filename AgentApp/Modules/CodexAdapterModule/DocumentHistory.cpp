#include "DocumentHistory.h"
#include "NativeHistory.h"
#include "IProjectModule.h"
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

bool History::needsTopic(const QString& request) const {
    if (topicCursor.isEmpty()) return false;
    const auto decision = TaskIntent::decide(request);
    return !decision.explanationOnly &&
           (decision.continuation ||
            ((missingSource || lastUserTurn.isEmpty()) && OutputIntent::mayUsePriorDocument(decision)));
}

void History::prepend(const History& older) {
    if (lastAttemptTurn.isEmpty()) lastAttemptTurn = older.lastAttemptTurn;
    if (missingSource) {
        sources = older.sources;
        missingSource = older.missingSource;
    }
    if (older.lastUserTurn.isEmpty() || older.lastUserTurn == lastUserTurn) return;
    if (lastUserTurn.isEmpty()) {
        lastUserRequest = older.lastUserRequest;
        lastUserTurn = older.lastUserTurn;
    }
}

std::optional<Policy> History::plan(const AgentProject& project,
                                    const QString& text, bool user, QString& error) const {
    auto decision = TaskIntent::decide(text);
    if (user && decision.explanationOnly) {
        // Bind the actual question to its own native submission. It cannot
        // replace the topic or supply new instructions for unfinished work.
        Policy answer{project.id,project.outputDirectory,{}};
        answer.userRequest = text;
        answer.explanationOnly = answer.readOnly = true;
        return answer;
    }
    const bool continuation = user && decision.continuation;
    const bool hasSource = continuation && !lastUserRequest.isEmpty();
    const auto& request = hasSource ? lastUserRequest : text;
    if (hasSource) decision = TaskIntent::decide(request);
    // A correction is a new deliverable. Only an explicit "continue" may
    // resume an existing draft and task id. Rebind all permissions here.
    const auto document = OutputIntent::planDocument(decision, project.path, project.outputDirectory,
        user && !sources.isEmpty() ? sources.last() : QString{});
    const auto& plan = document.destination;
    if (!plan.error.isEmpty()) { error = plan.error; return std::nullopt; }
    Policy output{project.id, plan.directory, {}};
    output.scratch.directory = document.verificationOnly ? project.outputDirectory : plan.directory;
    output.guarded = plan.guarded;
    output.fileName = plan.guarded ? plan.fileName : QString{};
    output.projectCommands = document.projectCommands;
    output.readOnly = document.readOnly;
    output.verificationOnly = document.verificationOnly;
    output.workflow = document.workflow;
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
        if (follow) {
            output.sourceTurn = lastUserTurn;
            output.previousAttemptTurn = lastAttemptTurn;
        }
    }
    return output;
}

bool History::start(Policy& output, const QString& turn) {
    output.turnId = turn;
    if (output.explanationOnly || output.userRequest.isEmpty()) return false;
    topicCursor.clear();
    missingSource = false;
    if (output.sourceTurn.isEmpty()) output.sourceTurn = turn;
    lastUserRequest = output.userRequest;
    if (!output.usesPriorDocument && !output.continuation) sources.clear();
    lastUserTurn = output.sourceTurn;
    lastAttemptTurn = turn;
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

void Replay::user(History& history, const QString& turn, const QString& text) {
    const auto decision = TaskIntent::decide(text);
    if (decision.explanationOnly) return;
    userTurn = true;
    history.lastAttemptTurn = turn;
    if (decision.continuation) {
        // An interrupted/failed turn can still leave a durable
        // staged prefix. Only a successful publication closes it.
        pending = priorOutput;
    } else {
        // Keep the topic through a failed correction so a
        // later "continue" can recover it after a restart.
        if (linkedToEarlier && !OutputIntent::mayUsePriorDocument(decision)) linkedToEarlier = false;
        if (!sources.isEmpty() &&
            !OutputIntent::planDocument(decision, projectRoot, outputDirectory,
                                        sources.last()).usesPriorDocument())
            sources.clear();
        history.lastUserRequest = text;
        history.lastUserTurn = turn;
        precedingUserTurn = turn;
    }
}

void Replay::observe(const QJsonObject& item) {
    if (!userTurn) return;
    QString text;
    if (item["tool"] != "create_file" || !NativeHistory::ProjectResult(item,text)) return;
    const auto args = item["arguments"].toObject();
    const bool segmented = args.contains("part") || args.contains("final");
    if (segmented && (!args["final"].isBool() || args["part"].toInt() < 1)) return;
    const auto path = args["path"].toString();
    if (ProjectOutputPath::relative(path).isEmpty()) return;
    const auto result = QJsonDocument::fromJson(text.toUtf8()).object();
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
        if (!turnDocument.isEmpty()) linkedToEarlier = false;
    }
    const auto result = publicationError(status,error,pending,false);
    if (result == error) return false;
    status = QStringLiteral("failed");
    error = result;
    return true;
}
} // namespace DocumentOutput
