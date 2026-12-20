#pragma once

#include "DeliveryContract.h"
#include "TicketCapabilities.h"
#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QRegularExpression>
#include <QSet>
#include <QStringList>

// Per-task state. Only observe() consumes host receipts. User-supplied workflow
// arguments can describe a finding or cite a call, never mint a successful build.
namespace WorkflowRules {
inline bool verificationOnly(const QJsonObject& state) {
    return state["verificationOnly"].toBool();
}

inline bool requiresBuild(const QJsonObject& state) {
    const auto requirement = state["deliveryContract"].toObject()["verification"].toString();
    return requirement == "build" || requirement == "test";
}

inline bool validStage(const QJsonObject& state) {
    const auto mode = state["mode"], stage = state["stage"];
    if (state.contains("deliveryContract")) {
        const auto contract = state["deliveryContract"].toObject();
        if (contract.isEmpty() || !DeliveryContract::validate(contract).isEmpty() ||
            verificationOnly(state) || mode == "explore") return false;
    }
    if (mode == "standard") return stage == "work" || (verificationOnly(state) && stage == "ready");
    if (verificationOnly(state)) return false;
    if (mode == "explore") return stage == "explore";
    if (mode == "change") return stage == "build" || stage == "ready";
    if (mode == "debug") return stage == "reproduce" || stage == "compare" || stage == "hypothesize" ||
        stage == "fix" || stage == "retest" || stage == "ready" || stage == "escalated";
    if (mode == "spec") return stage == "propose" || stage == "apply" || stage == "implement" ||
        stage == "verify" || stage == "ready";
    return false;
}

inline QJsonObject initial(const QString& mode) {
    QJsonObject state{{"mode",mode},{"specRevision",0},{"verificationOnly",false}};
    if (mode == "standard") state["stage"] = "work";
    else if (mode == "explore") state["stage"] = "explore";
    else if (mode == "change") state["stage"] = "build";
    else if (mode == "debug") {
        state["stage"] = "reproduce";
        state["attempts"] = 0;
    } else if (mode == "spec") {
        state["stage"] = "propose";
        state["version"] = 0;
        state["items"] = QJsonArray{};
    } else return {};
    return state;
}

namespace detail {
inline QString field(const QJsonObject& obj, const QString& key, qsizetype limit = 512) {
    const auto text = obj.value(key).toString();
    return text.size() > limit || text.contains(QChar::Null) ? QString{} : text.trimmed();
}

inline bool fields(const QJsonObject& obj, const QStringList& names) {
    if (obj.size() != names.size()) return false;
    for (const auto& name : names)
        if (field(obj,name).isEmpty()) return false;
    return true;
}

inline bool validCandidate(const QString& candidate) {
    static const QRegularExpression digest(QStringLiteral("^[0-9a-f]{64}\\z"));
    return digest.match(candidate).hasMatch();
}

inline bool fresh(const QJsonObject& receipt, const QString& callId, bool ok) {
    const auto code = receipt["exit_code"].toInt(-1);
    const auto system = receipt["system"], mode = receipt["mode"];
    return !callId.trimmed().isEmpty() && receipt["kind"] == "build"
        && receipt["evidence_kind"] == "executed" && receipt["reused"] == false
        && receipt["original_call_id"] == callId && receipt["ok"] == ok
        && code >= 0 && (code == 0) == ok && !receipt["cwd"].toString().trimmed().isEmpty()
        && (system == "go" || system == "cmake")
        && (mode == "default" || mode == "test" || (system == "go" && mode == "plugin"))
        && validCandidate(receipt["candidate_version"].toString());
}

inline QJsonObject target(const QJsonObject& receipt) {
    return {{"system",receipt["system"]},{"mode",receipt["mode"]},{"cwd",receipt["cwd"]}};
}

// Native IDs are scoped to a turn. A host identity already binds session,
// thread, turn and call; internal callers may only know the raw call ID.
inline QString executionKey(const QJsonObject& receipt, const QString& callId) {
    if (callId.trimmed().isEmpty()) return {};
    const auto stamp = receipt.value("_host_execution");
    if (stamp.isUndefined()) return "call:" + callId;
    const auto identity = stamp.toString();
    return validCandidate(identity) ? "host:" + identity : QString{};
}

// Save only a fingerprint of the authenticated result, never the tool output.
inline QString fingerprint(const QJsonArray& fields) {
    return QString::fromLatin1(QCryptographicHash::hash(QJsonDocument(fields).toJson(QJsonDocument::Compact),
                                                       QCryptographicHash::Sha256).toHex());
}

inline QString testObservation(const QJsonObject& receipt, int revision, const QString& callId, int exitCode) {
    const QJsonArray fields{revision,callId,receipt["system"],receipt["mode"],receipt["cwd"],
                            receipt["candidate_version"],exitCode,receipt["source_read_only"]};
    return fingerprint(fields);
}

// Keep historical identities even after a newer result replaces the live proof.
// Raw call IDs remain available for matching the tool's build manifest.
enum class Observation { New, Replay, Conflict, RejectedReplay };
inline Observation remember(QJsonObject& state, const QString& call, const QString& key, const QString& digest) {
    auto receipts = state.value("verificationReceipts").toObject();
    auto seen = receipts.value(key).toArray();
    if (seen.contains(digest))
        return !key.isEmpty() && seen.size() == 1 ? Observation::Replay : Observation::RejectedReplay;
    const bool conflict = key.isEmpty() || !seen.isEmpty();
    seen.append(digest);
    receipts[key] = seen;
    state["verificationReceipts"] = receipts;
    if (!conflict) {
        auto calls = state.value("observedCalls").toArray();
        calls.append(call);
        state["observedCalls"] = calls;
    }
    return conflict ? Observation::Conflict : Observation::New;
}

inline QJsonObject buildProof(const QJsonObject& receipt, const QString& callId) {
    QJsonObject proof{{"callId",callId}};
    for (const auto key : {"kind","system","cwd","mode","candidate_version","exit_code","ok",
                           "original_call_id","reused","evidence_kind","source_read_only"})
        if (receipt.contains(key)) proof.insert(key,receipt[key]);
    return proof;
}

inline bool sameTarget(const QJsonObject& a, const QJsonObject& b) {
    return a["system"] == b["system"] && a["mode"] == b["mode"] && a["cwd"] == b["cwd"];
}

inline bool verified(const QJsonObject& item, const QJsonObject& build) {
    const auto proof = item["verification"].toObject();
    return !item["requiresBuild"].toBool() && !field(item,"result").isEmpty() && !field(proof,"evidence").isEmpty()
        && !field(proof,"callId").isEmpty() && !build.isEmpty()
        && proof["candidate_version"] == build["candidate_version"]
        && (item["check"] == "build" || (item["check"] == "test" && proof["mode"] == "test"));
}

inline void specProgress(QJsonObject& state) {
    const auto build = state.value("build").toObject();
    bool ready = !build.isEmpty();
    for (const auto& value : state.value("items").toArray()) {
        const auto item = value.toObject();
        if (field(item,"result").isEmpty()) {
            state["stage"] = "implement";
            return;
        }
        ready &= verified(item,build);
    }
    state["stage"] = ready ? "ready" : "verify";
}

inline void invalidate(QJsonObject& state) {
    state.remove("build");
    if (verificationOnly(state)) state["stage"] = "work";
    if (state["mode"] == "change") state["stage"] = "build";
    if (state["mode"] == "debug" && state["stage"] == "ready") state["stage"] = "retest";
    if (state["mode"] == "spec" && state["stage"] != "propose" && state["stage"] != "apply") {
        QJsonArray items;
        for (const auto& value : state.value("items").toArray()) {
            auto item = value.toObject();
            item.remove("verification");
            items.append(item);
        }
        state["items"] = items;
        specProgress(state);
    }
}

inline QString plan(QJsonObject& state, const QJsonObject& data, bool update) {
    const auto proposal = field(data,"proposal",1024), design = field(data,"design",1024);
    const auto input = data["items"].toArray();
    if (proposal.isEmpty() || design.isEmpty() || input.isEmpty() || input.size() > 16
        || data.size() != (update ? 4 : 3) || (update && field(data,"reason").isEmpty()))
        return QStringLiteral("请提供 proposal、design（各限 1024 字）和 1 到 16 个 items，更新时还需 reason（限 512 字）。");
    QMap<QString,QJsonObject> previous;
    for (const auto& value : state.value("items").toArray()) {
        const auto old = value.toObject();
        previous.insert(old["id"].toString(),old);
    }
    QJsonArray items;
    QSet<QString> ids;
    static const QRegularExpression idFormat(QStringLiteral("^[\\p{L}\\p{N}][\\p{L}\\p{N}_.-]{0,63}\\z"));
    for (const auto& value : input) {
        const auto entry = value.toObject();
        const auto id = field(entry,"id",64);
        const auto requirement = field(entry,"requirement",256), task = field(entry,"task",256);
        const auto check = entry.value("check").isUndefined() ? QStringLiteral("build") : field(entry,"check");
        if (!idFormat.match(id).hasMatch() || ids.contains(id))
            return QStringLiteral("验收项 id 须唯一，限 1 到 64 位字母、数字和 ._-，以字母或数字开头。");
        if (entry.size() != (entry.contains("check") ? 4 : 3) || requirement.isEmpty()
            || task.isEmpty() || (check != "build" && check != "test"))
            return QStringLiteral("每项须含 id、requirement、task（各限 256 字），可选 check 为 build 或 test。");
        ids.insert(id);
        const auto old = previous.take(id);
        if (old["check"] == "test" && check != "test")
            return QStringLiteral("更新不能将测试验收项降为仅构建：") + id;
        if (old["requirement"] == requirement && old["task"] == task && old["check"] == check) {
            items.append(old);
        } else {
            QJsonObject item{{"id",id},{"requirement",requirement},{"task",task},{"check",check}};
            if (state.contains("build")) item["requiresBuild"] = true;
            items.append(item);
        }
    }
    if (!previous.isEmpty()) return QStringLiteral("更新须保留原验收项 id：") + previous.firstKey();
    state["proposal"] = proposal;
    state["design"] = design;
    state["items"] = items;
    state["version"] = state.value("version").toInt() + 1;
    if (update) state["reason"] = field(data,"reason");
    state["stage"] = "apply";
    return {};
}

inline QString specStep(QJsonObject& state, const QString& action, const QJsonObject& data) {
    const auto stage = state.value("stage").toString();
    if ((action == "propose" && stage == "propose") || (action == "update" && stage != "propose"))
        return plan(state,data,action == "update");
    if (action == "apply" && stage == "apply" && data.isEmpty()) {
        specProgress(state);
        return {};
    }
    if (stage != "implement" && stage != "verify" && stage != "ready")
        return QStringLiteral("先 propose 制订方案，再仅传 action=apply 开始实施。");
    const bool task = action == "task";
    if (!task && action != "verify") return QStringLiteral("请用 task、verify 或 update。");
    if (task && !fields(data,{"id","result"})) return QStringLiteral("task 需提供 id 和实施结果 result。");
    const auto build = state.value("build").toObject();
    if (!task && (stage == "implement" || !fields(data,{"id","callId","evidence"})
                  || build["callId"] != field(data,"callId")))
        return QStringLiteral("完成全部 task 后，verify 需提供 id、最近成功构建的 callId 和逐项证据 evidence。");
    auto items = state.value("items").toArray();
    for (qsizetype i = 0; i < items.size(); ++i) {
        auto item = items.at(i).toObject();
        if (item["id"] != field(data,"id")) continue;
        if (task) {
            if (item.value("result") != field(data,"result")) item.remove("verification");
            item["result"] = field(data,"result");
        } else {
            if (item.value("requiresBuild").toBool())
                return QStringLiteral("此项在上次构建后新增或修改，请重新执行 ticket_build。");
            if (item["check"] == "test" && build["mode"] != "test")
                return QStringLiteral("此验收项需要 ticket_build 使用 mode=test 运行并通过测试。");
            item["verification"] = QJsonObject{{"callId",build["callId"]},{"mode",build["mode"]},
                {"system",build["system"]},{"cwd",build["cwd"]},
                {"candidate_version",build["candidate_version"]},{"evidence",field(data,"evidence")}};
        }
        items.replace(i,item);
        state["items"] = items;
        specProgress(state);
        return {};
    }
    return QStringLiteral("方案中没有这个验收项 id。");
}

inline void debugBuild(QJsonObject& state, const QJsonObject& receipt, bool ok) {
    const auto stage = state.value("stage").toString();
    const bool retest = stage == "retest" || stage == "ready";
    const auto failure = state.value("failure").toObject();
    if (retest) {
        if (!sameTarget(failure,receipt) || receipt["candidate_version"] == failure["candidate_version"]) {
            invalidate(state);
            return;
        }
        if (ok) {
            state["build"] = receipt;
            state["stage"] = "ready";
            return;
        }
        if (stage == "retest") {
            // The next comparison replaces the active hypothesis. Preserve the
            // failed experiments for the requester reviewing the escalation.
            auto attempts = state.value("failedAttempts").toArray();
            auto attempt = state.value("hypothesis").toObject();
            attempt["callId"] = receipt["callId"];
            attempt["exit_code"] = receipt["exit_code"];
            attempts.append(attempt);
            state["failedAttempts"] = attempts;
            state["attempts"] = int(attempts.size());
        }
    }
    if (ok) return; // A passing baseline cannot establish a failure or a fix.
    state.remove("build");
    state.remove("comparison");
    state.remove("hypothesis");
    state["failure"] = receipt;
    state["stage"] = state.value("attempts").toInt() >= 3 ? "escalated" : "compare";
}
} // namespace detail

inline QString advance(QJsonObject& state, const QString& action, const QJsonObject& data) {
    if (verificationOnly(state)) return QStringLiteral("验证任务只允许查阅和运行已有测试。");
    const auto mode = state.value("mode"), stage = state.value("stage");
    if (mode == "spec") return detail::specStep(state,action,data);
    if (mode != "debug") return QStringLiteral("当前工作流无需手动推进。");
    if (stage == "compare" && action == "compare" && detail::fields(data,{"reference","difference"})) {
        state["comparison"] = data;
        state["stage"] = "hypothesize";
    } else if (stage == "hypothesize" && action == "hypothesize" && detail::fields(data,{"cause","experiment"})) {
        state["hypothesis"] = data;
        state["stage"] = "fix";
    } else if (stage == "escalated" && action == "resume" && detail::fields(data,{"reason"})) {
        // The host authorizes this operation for the requester only.
        state["resumeReason"] = detail::field(data,"reason");
        state["attempts"] = 0;
        state.remove("failedAttempts");
        state["stage"] = "compare";
    } else {
        return QStringLiteral("请按当前调试阶段操作。compare 需 reference、difference，hypothesize 需 cause、experiment，主程恢复需 reason。");
    }
    return {};
}

inline QString checkTool(const QJsonObject& state, const QString& tool) {
    using TicketCapabilities::Handler;
    const auto mode = state["mode"], stage = state["stage"];
    const auto kind = TicketCapabilities::handler(tool);
    const bool read = kind == Handler::File || TicketCapabilities::isInspection(kind) ||
                      tool == "collaboration_inbox" || tool == "collaboration_request";
    const bool write = TicketCapabilities::isFileWrite(kind);
    const bool shell = kind == Handler::Process, build = kind == Handler::Build;
    const bool known = read || write || shell || build || tool == "ticket_workflow";
    if (!known || (state.contains("allowed_tools") && !state["allowed_tools"].toArray().contains(tool)))
        return QStringLiteral("当前工作流未授权此工具。");
    if (verificationOnly(state)) {
        // The executor must also check the build arguments and isolate the source.
        if (read || (build && mode != "explore")) return {};
        return QStringLiteral("验证任务只允许读取和在隔离副本运行已有测试，不能执行任意命令、修改或发布文件。");
    }
    if (!validStage(state)) return QStringLiteral("工作流阶段无效。");
    if (mode == "standard" || mode == "change" || read || tool == "ticket_workflow") return {};
    if (mode == "explore") return QStringLiteral("探索只读，请查阅项目后交付分析。");
    if (mode == "spec") {
        if (stage == "implement" || stage == "verify" || stage == "ready") return {};
        return QStringLiteral("请先用 ticket_workflow 提出方案并执行 apply。");
    }
    if (mode == "debug") {
        if (stage == "escalated") return QStringLiteral("三次修复失败，已暂停，请主程复核方案后恢复。");
        if (shell) return QStringLiteral("调试请使用结构化读写工具和 ticket_build。");
        if (build || stage == "fix" || stage == "retest" || stage == "ready") return {};
        return QStringLiteral("先用 ticket_build 复现失败，再完成 compare 和 hypothesize。");
    }
    return QStringLiteral("工作流无效。");
}

// A writable child receives the edit capability as a whole. A restricted
// parent must not delegate edits it cannot perform itself.
inline bool canDelegateEdits(const QJsonObject& state) {
    bool declared = false;
    for (const auto& tool : TicketCapabilities::tools) {
        if (tool.handler != TicketCapabilities::Handler::Edit) continue;
        if (!checkTool(state,tool.name.toString()).isEmpty()) return false;
        declared = true;
    }
    return declared;
}

// The host binds each result to this ticket and revision and de-duplicates call IDs.
inline void observe(QJsonObject& state, const QString& tool, const QString& callId, bool ok,
                    const QJsonObject& receipt) {
    const auto mode = state.value("mode");
    if ((mode == "standard" && !requiresBuild(state)) || mode == "explore" || !checkTool(state,tool).isEmpty()) return;
    const auto kind = TicketCapabilities::handler(tool);
    if (kind == TicketCapabilities::Handler::Edit) {
        if (!ok || receipt["status"] == "unchanged") return;
        detail::invalidate(state);
        if (mode == "debug") state["stage"] = "retest";
        return;
    }
    if (kind == TicketCapabilities::Handler::Process) {
        if (receipt["workspaceChanged"] != false) detail::invalidate(state);
        return;
    }
    if (kind != TicketCapabilities::Handler::Build) return;
    if (!detail::fresh(receipt,callId,ok)) {
        detail::invalidate(state);
        return;
    }
    // Do not persist project output, compiler logs, or artifact paths in workflow state.
    const auto proof = detail::buildProof(receipt,callId);
    if (mode == "debug") {
        detail::debugBuild(state,proof,ok);
        return;
    }
    if (!ok || state.value("build").toObject()["candidate_version"] != receipt["candidate_version"])
        detail::invalidate(state);
    if (!ok || !state.value("failedTests").toArray().isEmpty()) return;
    state["build"] = proof;
    if (mode == "standard") return; // Keep the standard work stage, with evidence for its contract.
    if (mode == "spec") {
        auto items = state.value("items").toArray();
        for (qsizetype i = 0; i < items.size(); ++i) {
            auto item = items.at(i).toObject();
            if (!item.take("requiresBuild").isUndefined()) items.replace(i,item);
        }
        state["items"] = items;
        detail::specProgress(state);
    } else state["stage"] = "ready";
}

inline void returned(QJsonObject& state) {
    detail::invalidate(state);
}

// The assignment's targets survive failed runs and revision changes. Each
// needs its own current host-observed test, on one and the same candidate.
inline bool independentTests(const QJsonObject& state, int executionRevision, const QString& candidate) {
    if (!verificationOnly(state) || executionRevision < 1 || !detail::validCandidate(candidate) ||
        !state["failedTests"].toArray().isEmpty()) return false;
    const auto required = state["verificationTargets"].toArray();
    if (required.isEmpty()) return false;
    const auto calls = state["observedCalls"].toArray();
    const auto receipts = state["verificationReceipts"].toObject();
    QSet<QString> used;
    QJsonArray passed;
    for (const auto& value : state["integrationChecks"].toArray()) {
        const auto check = value.toObject();
        const auto call = check["callId"].toString();
        const auto key = detail::executionKey(check,call);
        if (key.isEmpty() || used.contains(key)) return false;
        used.insert(key);
        if (check["mode"] != "test") continue;
        const auto target = detail::target(check);
        const auto observations = receipts[key].toArray();
        if (check["source_read_only"] != true || (check["system"] != "go" && check["system"] != "cmake")
            || check["cwd"].toString().trimmed().isEmpty()
            || check["revision"].toInt() != executionRevision || call.trimmed().isEmpty() || !calls.contains(call)
            || observations.size() != 1 || observations.first() != detail::testObservation(check,executionRevision,call,0)
            || check["candidate_version"] != candidate || !required.contains(target) || passed.contains(target)) return false;
        passed.append(target);
    }
    return passed.size() == required.size();
}

// Never suggest an incomplete invocation when the verifier has not yet
// established a real target. CMake accepts default builds only by omission.
inline QString buildInstruction(const QJsonObject& target) {
    const auto system = target["system"].toString();
    const auto cwd = target["cwd"].toString();
    const auto mode = target["mode"].toString();
    if ((system != "go" && system != "cmake") || cwd.trimmed().isEmpty() ||
        (mode != "test" && mode != "default" && !(system == "go" && mode == "plugin")))
        return mode == "test"
            ? QStringLiteral("确认构建系统 system 和工作目录 cwd 后，用 ticket_build 设置 mode=test 和 fresh=true 复验")
            : QStringLiteral("确认构建系统 system、模式和工作目录 cwd 后，用 ticket_build 设置 fresh=true 复验");
    const auto option = system == "cmake" && mode == "default" ? QString{} : QStringLiteral("mode=%1, ").arg(mode);
    return QStringLiteral("执行 ticket_build(system=%1, cwd=%2, %3fresh=true)").arg(system,cwd,option);
}

inline QString verificationInstruction(const QJsonObject& state) {
    QStringList instructions;
    for (const auto value : state["verificationTargets"].toArray())
        instructions.append(buildInstruction(value.toObject()));
    if (instructions.isEmpty()) return buildInstruction({{"mode","test"}});
    return instructions.join(QStringLiteral("，再"));
}

namespace detail {
inline QString failedTestHint(const QJsonObject& state) {
    const auto failed = state["failedTests"].toArray();
    if (failed.isEmpty()) return {};
    const auto target = failed.first().toObject();
    return QStringLiteral("请在当前候选上%1，失败版本 %2。")
        .arg(buildInstruction(target),target["candidate_version"].toString());
}

// Only the historical projection omits the attachment list. An actual
// delivery always supplies it, including when the list is empty.
inline QString deliveryCheck(const QJsonObject& state, const QStringList* paths) {
    const auto mode = state["mode"];
    if (const auto reason = failedTestHint(state); !reason.isEmpty()) return reason;
    if ((mode == "standard" && !requiresBuild(state)) || (mode == "explore" && (!paths || paths->isEmpty()))) return {};
    if (mode == "explore") return QStringLiteral("探索只交付分析，不附带文件。");
    if (mode != "standard" && mode != "change" && mode != "debug" && mode != "spec") return QStringLiteral("工作流无效。");
    if (state["stage"] == "escalated") return QStringLiteral("请主程先复核三次修复失败的原因。");
    if (paths) {
        if (paths->isEmpty()) return QStringLiteral("请附上本次修改的文件。");
        for (const auto& path : *paths)
            if (path.trimmed().isEmpty()) return QStringLiteral("附件路径不能为空。");
    }
    const auto build = state["build"].toObject();
    if (!detail::fresh(build,build["callId"].toString(),true))
        return QStringLiteral("需要最近一次修改后实际执行且成功的 ticket_build。");
    if (requiresBuild(state) && ((state["deliveryContract"].toObject()["verification"] == "test" && build["mode"] != "test") ||
                                 (build["mode"] == "test" && build["source_read_only"] != true)))
        return QStringLiteral("交付约定需要本次候选的隔离测试通过证明，请使用 mode=test 重新验证。");
    if (mode == "standard") return {};
    if (mode == "debug") {
        const auto failure = state["failure"].toObject();
        if (!detail::fresh(failure,failure["callId"].toString(),false) || !detail::sameTarget(build,failure)
            || build["candidate_version"] == failure["candidate_version"]
            || !detail::fields(state["comparison"].toObject(),{"reference","difference"})
            || !detail::fields(state["hypothesis"].toObject(),{"cause","experiment"}))
            return QStringLiteral("需复现失败、分析差异、提出单一假设并在修复后复验同一目标。");
    }
    if (mode == "spec") {
        if (state["items"].toArray().isEmpty()) return QStringLiteral("方案缺少验收项。");
        for (const auto& value : state["items"].toArray()) {
            const auto item = value.toObject();
            if (!detail::verified(item,build)) return QStringLiteral("请完成并验证验收项 ") + item["id"].toString();
        }
    }
    if (state["stage"] != "ready") return QStringLiteral("请先完成当前工作流。");
    return {};
}
} // namespace detail

inline QString canDeliverWorkflow(const QJsonObject& state) {
    return detail::deliveryCheck(state,nullptr);
}

inline QString canDeliver(const QJsonObject& state, const QStringList& paths) {
    const auto missing = DeliveryContract::check(state,paths);
    if (!missing.isEmpty()) return missing;
    return detail::deliveryCheck(state,&paths);
}

// Keep the projection independent of the host's replay log and of compiler output.
inline QJsonObject summary(const QJsonObject& state, int revision = 1, bool direct = false, bool executing = true) {
    const auto mode = state["mode"], stage = state["stage"];
    QJsonObject out{{"mode",mode},{"stage",stage},{"revision",revision},{"verificationOnly",verificationOnly(state)}};
    QJsonArray actions, missing;
    QString next;
    const auto build = state["build"].toObject();
    if (!build.isEmpty()) out["build"] = build;
    if (mode == "standard") next = QStringLiteral("按工单验收条件交付，说明实际完成的验证。");
    if (verificationOnly(state)) {
        next = QStringLiteral("请在同一候选版本上独立%1，通过后再交付。").arg(verificationInstruction(state));
        const auto retry = state["revalidation"].toObject();
        if (!retry.isEmpty()) {
            out["revalidation"] = retry;
            if (retry["state"] == "blocked") next = QStringLiteral("自动复验已暂停，请发起方核对候选版本后手动复验。");
        }
    }
    if (mode == "explore") next = QStringLiteral("只读查阅项目，交付分析、依据及待确认问题，不附文件。");
    if (mode == "change" && build.isEmpty()) {
        missing.append("修改后的构建回执");
        next = QStringLiteral("修改文件后执行 ticket_build，检查退出码和输出。");
    }
    if (mode == "debug") {
        for (const auto key : {"attempts","failedAttempts","failure","comparison","hypothesis","resumeReason"})
            if (state.contains(key)) out.insert(key,state[key]);
        if (stage == "reproduce") {
            missing.append("失败回执");
            next = QStringLiteral("用 ticket_build 复现问题，测试失败请设 mode=test。");
        } else if (stage == "compare") {
            actions.append("compare");
            missing.append("对比结果");
            next = QStringLiteral("查阅错误和正常实现，compare 记录 reference、difference。");
        } else if (stage == "hypothesize") {
            actions.append("hypothesize");
            missing.append("根因假设");
            next = QStringLiteral("hypothesize 记录一个根因 cause 和最小验证方法 experiment。");
        } else if (stage == "fix") {
            missing.append("修复改动");
            next = QStringLiteral("针对假设做最小修改，再复验原失败目标。");
        } else if (stage == "retest") {
            missing.append("同一目标的成功回执");
            const auto failure = state["failure"].toObject();
            next = QStringLiteral("请在修复后%1，复验原失败目标。").arg(buildInstruction(failure));
        } else if (stage == "escalated") {
            actions.append("resume");
            missing.append("主程复核");
            next = QStringLiteral("三次修复失败，暂停修改。请主程复核架构，用 collaboration_request 的 resume 在 note 中说明决定。");
        }
    }
    if (mode == "spec") {
        for (const auto key : {"version","proposal","design","reason","synced","archived"})
            if (state.contains(key)) out.insert(key,state[key]);
        QJsonArray items;
        QStringList pending, unchecked;
        bool needsTest = false, needsBuild = build.isEmpty(), canVerify = false;
        for (const auto& value : state["items"].toArray()) {
            const auto item = value.toObject();
            const auto id = item["id"].toString();
            const bool done = !detail::field(item,"result").isEmpty(), verified = detail::verified(item,build);
            const bool requiresBuild = !verified && (build.isEmpty() || item["requiresBuild"].toBool()
                                        || (item["check"] == "test" && build["mode"] != "test"));
            if (!done) pending.append(id);
            if (!verified) {
                unchecked.append(id);
                needsTest |= item["check"] == "test";
                needsBuild |= requiresBuild;
                canVerify |= !requiresBuild;
            }
            items.append(QJsonObject{{"id",id},{"requirement",item["requirement"]},{"task",item["task"]},
                {"check",item["check"]},{"done",done},{"verified",verified},{"requiresBuild",requiresBuild}});
        }
        out["items"] = items;
        if (stage == "propose") {
            actions.append("propose");
            missing.append("方案与验收项");
            next = QStringLiteral("用 propose 提交 proposal、design 和 items，每项含 id、requirement、task，可选 check=test。");
        } else if (stage == "apply") {
            actions = {"apply","update"};
            missing.append("实施确认");
            next = QStringLiteral("核对方案，使用 ticket_workflow 仅传 action=apply 开始实施，调整方案用 update。");
        } else if (!state["synced"].toBool()) {
            actions = {"task","update"};
            if (!pending.isEmpty()) missing.append(QStringLiteral("待实施 ") + pending.join(", "));
            if (needsBuild) missing.append(needsTest ? "最新测试回执" : "最新构建回执");
            if (!unchecked.isEmpty()) missing.append(QStringLiteral("待验证 ") + unchecked.join(", "));
            if (!pending.isEmpty()) {
                next = QStringLiteral("实施 %1，用 task 提交 id、result。").arg(pending.first());
            } else {
                if (canVerify) actions.append("verify");
                if (needsTest && needsBuild)
                    next = QStringLiteral("用 ticket_build 设置 mode=test 运行测试。");
                else if (needsBuild) next = QStringLiteral("执行 ticket_build，核对构建结果。");
                else if (!unchecked.isEmpty())
                    next = QStringLiteral("用 verify 提交 %1 的 id、当前构建 callId 及逐项证据 evidence。").arg(unchecked.first());
            }
        }
    }
    if (state["archived"].toBool()) next = QStringLiteral("已同步并归档。");
    else if (state["synced"].toBool()) {
        actions.append("archive");
        next = QStringLiteral("规格已同步，发起人可以归档。");
    } else if (stage == "ready" && !verificationOnly(state)) {
        next = QStringLiteral("交付已验证的修改文件，说明实际检查结果和剩余风险。");
    }
    if (const auto hint = detail::failedTestHint(state); !hint.isEmpty()) {
        out["failedTests"] = state["failedTests"];
        missing.append(hint);
        if (state["revalidation"].toObject()["state"] != "blocked") next = hint;
    }
    // The relay intersects this complete partition with the actual native catalog.
    // Requester actions (resume/archive) never grant the executor a workflow step.
    const bool active = executing && revision > 0 && validStage(state);
    QJsonArray steps, allowed, denied;
    if (active && !verificationOnly(state)) {
        for (const auto& action : actions)
            if (action != "resume" && action != "archive") steps.append(action);
    }
    const auto publish = [&](const QString& tool, bool applicable) {
        const bool permit = active && applicable && checkTool(state,tool).isEmpty();
        (permit ? allowed : denied).append(tool);
    };
    publish(QStringLiteral("ticket_workflow"),!steps.isEmpty());
    for (const auto& tool : TicketCapabilities::tools)
        publish(tool.name.toString(), !direct || tool.name != u"ticket_checkpoint");
    out["next"] = next;
    out["actions"] = active ? actions : QJsonArray{};
    out["workflow_actions"] = steps;
    out["requires_action"] = !steps.isEmpty() && (stage == "compare" || stage == "hypothesize" ||
        stage == "propose" || stage == "apply" || stage == "verify");
    out["missing"] = missing;
    out["allowed_tools"] = allowed;
    out["denied_tools"] = denied;
    return out;
}

inline QJsonObject ticketSummary(const QJsonObject& state, int revision, const QString& status) {
    auto out = summary(state,revision,false,status == "accepted" || status == "returned");
    if (state.contains("deliveryContract")) out["delivery_contract"] = state["deliveryContract"];
    if ((status == "accepted" || status == "returned") && requiresBuild(state) &&
        (state["mode"] == "standard" || state["stage"] == "ready")) {
        if (const auto reason = canDeliverWorkflow(state); !reason.isEmpty()) {
            out["missing"] = QJsonArray{reason};
            out["next"] = reason;
        }
    }
    if (status == "delivered") {
        out["next"] = QStringLiteral("复核本次交付的依据和验收条件，逐个打开附件，再说明签收或退回理由。");
        if (state.contains("items")) out["items"] = state.value("items");
    } else if (status == "signed" && state["mode"] == "spec" && !state["archived"].toBool()) {
        out["actions"] = QJsonArray{state["synced"].toBool() ? "archive" : "sync"};
    }
    return out;
}

// Validate the grant independently of localized guidance or presentation details.
inline bool samePolicy(const QJsonObject& saved, const QJsonObject& current) {
    for (const auto* key : {"revision","mode","stage","completed","verificationOnly","delivery_contract","actions",
                            "workflow_actions","requires_action","allowed_tools","denied_tools"})
        if (saved[key] != current[key]) return false;
    return true;
}

} // namespace WorkflowRules
