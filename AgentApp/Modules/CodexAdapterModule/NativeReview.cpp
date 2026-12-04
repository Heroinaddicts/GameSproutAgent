#include "CodexAdapterModule.h"
#include <QJsonArray>

namespace {
QString actionSummary(const QJsonObject& action) {
    const auto type = action["type"].toString();
    if (type == "command") return action["command"].toString();
    if (type == "execve") {
        auto argv = action["argv"].toVariant().toStringList();
        const auto program = action["program"].toString();
        if (argv.value(0) != program) argv.prepend(program);
        return argv.join(' ');
    }
    if (type == "networkAccess") return action["target"].toString(action["host"].toString());
    if (type == "applyPatch") return QStringLiteral("修改文件 %1").arg(action["files"].toVariant().toStringList().join(", "));
    if (type == "mcpToolCall") return action["server"].toString() + "/" + action["toolName"].toString();
    if (type == "requestPermissions") return QStringLiteral("申请权限 %1").arg(action["reason"].toString()).trimmed();
    if (type == "writeStdin") return QStringLiteral("终端输入 · %1").arg(action["processId"].toString());
    return type;
}
}

bool CodexAdapterModule::HasNativeApproval(const QString& actor, const QString& thread, const QString& turn) const {
    for (const auto& prompt : nativePrompts_)
        if (prompt.thread == thread && prompt.turn == turn) return true;
    // The ledger groups a child's records under its product session. Its native thread
    // and turn distinguish that reviewer from the parent and all sibling agents.
    for (const auto& record : approvals_->Records(ExecutionOwner(actor))) {
        if (record.threadId == thread && record.turnId == turn && record.native && record.kind == "autoReview" &&
            !record.nativeFinal && record.status == "inProgress") return true;
    }
    return false;
}

void CodexAdapterModule::NativeReviewEvent(const QString& sessionId, const QJsonObject& params, bool completed) {
    const auto session = sessions_.constFind(sessionId);
    const auto thread = params["threadId"].toString();
    const auto turn = params["turnId"].toString();
    const auto reviewId = params["reviewId"].toString();
    if (session == sessions_.cend() || thread.isEmpty() || turn.isEmpty() || reviewId.isEmpty() ||
        session->threadId != thread || session->turnId != turn) return;
    const auto review = params["review"].toObject();
    const auto status = review["status"].toString();
    if (completed == (status == "inProgress")) return;
    const auto action = params["action"].toObject();
    const auto child = children_.constFind(sessionId);
    const auto owner = child == children_.cend() ? sessionId : child->task.sessionId;
    const NativeCommandItem item{owner,thread,turn,reviewId,actionSummary(action),
                                 action["cwd"].toString(),QStringLiteral("autoReview")};
    approvals_->ObserveAutoReview({item,params["targetItemId"].toString(),status,review["riskLevel"].toString(),
                                   review["rationale"].toString(),params["startedAtMs"].toInteger()});
    if (children_.contains(sessionId)) {
        const bool waiting = HasNativeApproval(sessionId,thread,turn);
        ChildActivity(sessionId,waiting ? "waiting_approval" : "running",
                      waiting ? QStringLiteral("等待原生审批") : QStringLiteral("正在处理任务"));
    }
    if (completed) ResumeDelegation(sessionId,turn);
}
