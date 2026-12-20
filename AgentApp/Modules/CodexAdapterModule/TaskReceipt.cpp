#include "TaskReceipt.h"
#include "ModelServiceError.h"
#include "ReaViews.h"
#include "../Shared/TicketCapabilities.h"
#include "../Shared/WorkflowRules.h"
#include <QJsonDocument>
#include <algorithm>

namespace {
int bytes(const QJsonObject& obj) { return int(QJsonDocument(obj).toJson(QJsonDocument::Compact).size()); }

QString prefix(const QString& text, qsizetype length) {
    if (length > 0 && length < text.size() && text.at(length - 1).isHighSurrogate()) --length;
    return text.left(length);
}

QString commandPreview(const QString& command) {
    if (command.size() <= 160) return command;
    // Preserve the invocation after a long absolute shell path.
    qsizetype tail = command.size() - 117;
    if (command.at(tail).isLowSurrogate()) ++tail;
    return prefix(command,40) + QStringLiteral(" … ") + command.mid(tail);
}

// Fit one field by measuring the JSON bytes, including escaping and UTF-8. Keep Unicode characters intact.
template <class Put>
QString fittingPrefix(const QString& text, int limit, Put put) {
    qsizetype low = 0, high = std::min<qsizetype>(text.size(),limit);
    while (low < high) {
        const auto mid = (low + high + 1) / 2;
        if (put(prefix(text,mid)) <= limit) low = mid;
        else high = mid - 1;
    }
    return prefix(text,low);
}
}

TaskReceipt::Result TaskReceipt::Build(const AgentTaskRecord& task, const QString& thread, const QString& turn,
        QString status, const QString& rawAnswer, QString message, const QList<ProjectToolRecord>& tools,
        const QList<ProjectCommandRecord>& commands, int limit, const QHash<QString,QJsonObject>& testProofs) {
    // Remove service diagnostics before either the display text or the byte-limited JSON is built.
    message = modelServiceErrorText(message);
    const auto answer = status == "completed" ? rawAnswer : modelServiceErrorText(rawAnswer);
    bool observedTest = false, unsuccessfulCommand = false, observedRead = false;
    QSet<QString> checkedTargets, latestTargets, observedCalls;
    QString candidate;
    bool mixedCandidates = false;
    QList<QJsonObject> entries;
    const auto note = [&message](const QString& detail) {
        if (!message.isEmpty()) message += '\n';
        message += detail;
    };
    for (auto it = commands.crbegin(); it != commands.crend(); ++it) {
        if (thread.isEmpty() || turn.isEmpty() || it->threadId != thread || it->turnId != turn) continue;
        if (it->kind == "autoReview" || it->kind == "permission" || it->kind == "fileChange") continue;
        unsuccessfulCommand |= task.spec.verificationOnly || it->status != "completed";
        const auto cmd = it->command.join(' ');
        QJsonObject row{{"tool","commandExecution"}, {"call_id",it->callId.left(96)},
                        {"approval_id",it->requestId.left(96)}, {"command",commandPreview(cmd)},
                        {"status",it->status}, {"excerpt",it->status == "failed" ? modelServiceErrorText(it->output) : it->output}};
        if (it->exitCode) row["exit_code"] = *it->exitCode;
        if (cmd.size() > 160) row["command_truncated"] = true;
        entries << row;
    }
    // Managed commands are project tool records. Only the first line is a
    // host-generated status. Command stdout can contain arbitrary exit_code text.
    for (auto it = tools.crbegin(); it != tools.crend(); ++it) {
        if (thread.isEmpty() || turn.isEmpty() || it->call.threadId != thread || it->call.turnId != turn) continue;
        if (it->call.name == "ticket_build") {
            // ToolRun validates the supervisor's full receipt before reporting
            // completion. A bounded display excerpt is never execution proof.
            const auto& call = it->call;
            const auto system = call.arguments["system"].toString();
            const auto proof = testProofs.value(call.callId);
            const bool checked = proof["source_read_only"] == true && proof["callId"] == call.callId &&
                WorkflowRules::detail::sameTarget(proof,call.arguments) &&
                WorkflowRules::detail::fresh(proof,call.callId,it->status == "completed");
            const auto& identity = it->childTest;
            const bool sameTask = !identity["runId"].toString().isEmpty() && !identity["project"].toString().isEmpty() &&
                !identity["scope"].toArray().isEmpty() && identity["taskId"] == task.id &&
                identity["parentThread"] == task.parentThreadId && identity["parentTurn"] == task.parentTurnId &&
                identity["_host_execution"] == WorkflowRules::detail::fingerprint({call.sessionId,thread,turn,call.callId});
            const bool valid = checked && sameTask && task.spec.verificationOnly && call.sessionId == task.sessionId &&
                !call.callId.isEmpty() && call.verificationOnly &&
                !call.ticketNumber && !call.ticketRevision && call.ticketDirectory.isEmpty() && call.outputDirectory.isEmpty() &&
                call.arguments["mode"] == "test" && (system == "go" || system == "cmake") &&
                !observedCalls.contains(call.callId);
            observedCalls.insert(call.callId);
            const bool passed = valid && it->status == "completed";
            observedTest |= passed;
            // Records are in submission order. Only a fresh result on the
            // exact same source version and target supersedes an older one.
            if (valid && (passed || it->status == "failed")) {
                const auto target = WorkflowRules::detail::fingerprint({call.cwd,system,proof["cwd"],proof["mode"]});
                const auto version = WorkflowRules::detail::fingerprint({identity["project"],identity["scope"],
                    identity["runId"],proof["candidate_version"]});
                const auto execution = WorkflowRules::detail::fingerprint({target,version});
                if (!checkedTargets.contains(execution)) unsuccessfulCommand |= !passed;
                checkedTargets.insert(execution);
                // A complete retest can supersede older successes. Every target's
                // latest result must still attest the same run, scope and candidate.
                if (!latestTargets.contains(target)) {
                    latestTargets.insert(target);
                    if (candidate.isEmpty()) candidate = version;
                    else mixedCandidates |= candidate != version;
                }
            } else unsuccessfulCommand |= !passed;
            QJsonObject row{{"tool",call.name},{"call_id",call.callId.left(96)},{"system",system},{"mode","test"},
                            {"path",call.arguments["cwd"].toString(".")},{"status",it->status},
                            {"excerpt",passed ? it->summary : modelServiceErrorText(it->summary)},
                            {"truncated",it->summary.size() >= 1000}};
            if (valid) {
                row["source_read_only"] = true;
                row["exit_code"] = proof["exit_code"];
                row["candidate_version"] = proof["candidate_version"];
            }
            entries << row;
            continue;
        }
        if (it->call.name != "run_project_command") continue;
        const auto command = it->call.arguments["command"].toString();
        const auto newline = it->summary.indexOf('\n');
        bool valid = false;
        int code = -1;
        if (newline > 10 && it->summary.startsWith("exit_code="))
            code = it->summary.mid(10,newline-10).toInt(&valid);
        unsuccessfulCommand |= task.spec.verificationOnly || it->status != "completed" || !valid || code != 0;
        auto excerpt = valid ? it->summary.mid(newline+1) : it->summary;
        if (it->status != "completed") excerpt = modelServiceErrorText(excerpt);
        QJsonObject row{{"tool",it->call.name},{"call_id",it->call.callId.left(96)},
                        {"command",commandPreview(command)},{"status",it->status},
                        {"excerpt",excerpt},{"truncated",it->summary.size() >= 1000}};
        if (valid) row["exit_code"] = code;
        if (command.size() > 160) row["command_truncated"] = true;
        entries << row;
    }
    for (auto proof = testProofs.cbegin(); proof != testProofs.cend(); ++proof)
        if (!observedCalls.contains(proof.key())) unsuccessfulCommand = true;
    // Keep direct file evidence ahead of directory and search context in a bounded receipt.
    for (const bool preferRead : {true,false}) {
        for (auto it = tools.crbegin(); it != tools.crend(); ++it) {
            const bool inspect = TicketCapabilities::isInspection(it->call.name);
            const bool fileRead = it->call.name == "read_file" || inspect;
            if (thread.isEmpty() || turn.isEmpty() || it->call.threadId != thread || it->call.turnId != turn ||
                fileRead != preferRead || it->call.name == "run_project_command" || it->call.name == "ticket_build") continue;
            const auto& args = it->call.arguments;
            const auto view = inspect ? args["view"].toString("overview") : QString{};
            const auto other = ReaViews::needsOther(view) ? args["other"].toString() : QString{};
            QString path = args["path"].toString(".");
            // The catalog and inventory read runtime metadata, never the project root.
            if (inspect && (!ReaViews::needsFile(view) || ReaViews::label(view).isEmpty() ||
                            path.isEmpty() || path=="." || (ReaViews::needsOther(view) && (other.isEmpty() || other==".")))) continue;
            observedRead |= it->status == "completed";
            const auto root = args["root"].toString();
            if (!root.isEmpty() && root != ".") path = path == "." ? root : root + '/' + path;
            QJsonObject row{{"tool",it->call.name}, {"call_id",it->call.callId.left(96)},
                {"status",it->status}, {"path",prefix(path,120)},
                {"excerpt",it->status == "failed" ? modelServiceErrorText(it->summary) : it->summary},
                {"truncated",it->summary.size() >= 1000 || path.size() > 120 || other.size() > 120}};
            if (inspect) row["view"] = view;
            if (ReaViews::needsOther(view)) row["other"] = prefix(other,120);
            entries << row;
        }
    }
    if (status == "completed") {
        if (task.spec.kind == "test" && mixedCandidates) {
            status = "failed";
            note(QStringLiteral("各测试目标的候选版本或执行范围不一致，请在同一候选上重新验证。"));
        } else if ((task.spec.kind == "test" && (!observedTest || unsuccessfulCommand)) ||
            (task.spec.kind == "read" && !observedRead)) {
            status = "failed";
            note(QStringLiteral("本次任务缺少成功的项目读取或受管测试证据。"));
        }
        if (answer.trimmed().isEmpty()) { status = "failed"; note(QStringLiteral("子回合缺少模型答复。")); }
    }
    const auto source = task.spec.kind == "read"
        ? QStringLiteral("GameSprout host tool records. Cite these file excerpts directly.")
        : QStringLiteral("GameSprout host read and managed test records. Only verified read-only tests count.");
    QJsonObject obj{{"task_id",task.id}, {"title",prefix(task.spec.title,40)}, {"status",status}, {"evidence_source",source},
                    {"message",prefix(message,96)}, {"agent_answer",""}, {"evidence",QJsonArray{}},
                    {"omitted_records",entries.size()}, {"answer_truncated",true}};
    // Limit generated prose first so that it cannot crowd the independent executor evidence out of a receipt.
    obj["agent_answer"] = fittingPrefix(answer,std::min(limit/3 + bytes(obj), limit - 320),
        [&](const QString& piece) { obj["agent_answer"] = piece; return bytes(obj); });
    obj["answer_truncated"] = obj["agent_answer"].toString().size() != answer.size();
    QJsonArray evidence;
    QStringList display;
    for (auto row : entries) {
        const auto source = row.take("excerpt").toString();
        const bool alreadyCut = row["truncated"].toBool();
        row["truncated"] = false;
        row["excerpt"] = "";
        auto next = evidence;
        next.append(row);
        obj["evidence"] = next;
        if (bytes(obj) > limit) { obj["evidence"] = evidence; continue; }
        // Share the space between records; a single line remains usable even when the model's answer was wrong.
        const auto excerpt = fittingPrefix(source,std::min(limit-1,bytes(obj)+1600),[&](const QString& piece) {
            row["excerpt"] = piece; next.replace(next.size()-1,row); obj["evidence"] = next; return bytes(obj);
        });
        row["excerpt"] = excerpt;
        row["truncated"] = alreadyCut || excerpt.size() != source.size();
        next.replace(next.size()-1,row);
        evidence = next;
        auto target = row.contains("command") ? row["command"].toString() : row["path"].toString();
        if (row.contains("other")) target += QStringLiteral(" → ") + row["other"].toString();
        if (row.contains("view")) target += QStringLiteral(" · ") + ReaViews::label(row["view"].toString());
        auto line = QStringLiteral("%1 · %2 · %3").arg(row["tool"].toString(),row["status"].toString(),target);
        if (row.contains("exit_code")) line += QStringLiteral(" · 退出码 %1").arg(row["exit_code"].toInt());
        if (!excerpt.isEmpty()) line += '\n' + excerpt;
        if (row["truncated"].toBool()) line += QStringLiteral("\n（摘录已截断）");
        display << line;
    }
    obj["evidence"] = evidence;
    obj["omitted_records"] = entries.size() - evidence.size();
    QString text = QStringLiteral("子 Agent 回复\n") + answer;
    if (!message.isEmpty()) text += QStringLiteral("\n\n执行说明\n") + message;
    if (!display.isEmpty()) text += QStringLiteral("\n\n本机执行证据\n") + display.join("\n\n");
    if (entries.size() > evidence.size()) text += QStringLiteral("\n另有 %1 条记录，见工具历史或控制台。").arg(entries.size()-evidence.size());
    return {status,text,obj};
}
