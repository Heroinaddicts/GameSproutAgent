#pragma once

#include "SessionDirectories.h"
#include "TicketBuildEvidence.h"
#include "WorkflowRules.h"
#include <algorithm>
#include <utility>

namespace IntegrationAcceptance {
// Visit in monotonically increasing ticket order. Keep withdrawn descendants
// in history, never in a candidate, review dependency or revalidation plan.
inline bool withdrawn(const CollaborationRequest& ticket, const QSet<qint64>& withdrawnAncestors) {
    return ticket.status == "withdrawn" || withdrawnAncestors.contains(ticket.parentNumber);
}

inline bool developer(const CollaborationRequest& ticket) {
    const auto mode = ticket.workflow.value("mode");
    return mode == "change" || mode == "debug" || mode == "spec" || WorkflowRules::requiresBuild(ticket.workflow);
}

// Delivery and signature each advance the journal after the actual run.
inline int executionRevision(const CollaborationRequest& ticket) {
    return ticket.revision - (ticket.status == "signed" ? 2 : ticket.status == "delivered" ? 1 : 0);
}

// Only the last signature can close a development group. A manually created
// root has no user turn: it shares work with its own descendants only.
inline QList<CollaborationRequest> group(const QMap<qint64,CollaborationRequest>& records,
                                        const CollaborationRequest& request) {
    auto root = records.constFind(request.number);
    while (root != records.cend() && root->parentNumber > 0) {
        if (root->parentNumber >= root->number) return {};
        root = records.constFind(root->parentNumber);
    }
    if (root == records.cend()) return {};
    QSet<qint64> members, excluded;
    QList<CollaborationRequest> tickets;
    bool development = false;
    // The ledger assigns strictly increasing numbers, so parents precede children.
    for (const auto& entry : records) {
        if (entry.projectId != root->projectId) continue;
        if (withdrawn(entry,excluded)) {
            excluded.insert(entry.number);
            continue;
        }
        const bool sibling = !entry.parentNumber && !root->origin.turnId.isEmpty()
            && entry.requesterId == root->requesterId && entry.origin == root->origin;
        if (entry.number != root->number && !sibling && !members.contains(entry.parentNumber)) continue;
        if (entry.number != request.number && entry.status != "signed") return {};
        members.insert(entry.number);
        tickets.append(entry);
        development |= developer(entry);
    }
    if (!development || tickets.size() < 2 || !members.contains(request.number)) return {};
    return tickets;
}

// Only authenticated executions can establish a test target. An independent
// verifier owes that target even if its very first execution failed.
inline bool observe(QJsonObject& workflow, int revision, const QString& id, bool ok, const QJsonObject& receipt) {
    const bool independent = WorkflowRules::verificationOnly(workflow);
    const auto key = WorkflowRules::detail::executionKey(receipt,id);
    const bool fresh = !key.isEmpty() && WorkflowRules::detail::fresh(receipt,id,ok) &&
        (!independent || (receipt["mode"] == "test" && receipt["source_read_only"] == true));
    bool conflict = false;
    if (!id.isEmpty()) {
        using WorkflowRules::detail::Observation;
        const auto digest = fresh
            ? WorkflowRules::detail::testObservation(receipt,revision,id,receipt["exit_code"].toInt())
            : WorkflowRules::detail::fingerprint({revision,id,"ticket_build",ok,receipt});
        const auto result = WorkflowRules::detail::remember(workflow,id,key,digest);
        if (result == Observation::Replay || result == Observation::RejectedReplay)
            return result == Observation::Replay;
        conflict = result == Observation::Conflict;
    }
    // A genuine failure is retained after a fix. Never store stdout, secrets or
    // process arguments. A debug reproduction has a separate retest policy.
    if (fresh && !conflict && !ok && receipt["mode"] == "test" && workflow.value("mode") != "debug") {
        auto history = workflow.value("testFailures").toArray();
        auto failure = WorkflowRules::detail::target(receipt);
        failure["candidate_version"] = receipt["candidate_version"];
        failure["callId"] = id;
        failure["revision"] = revision;
        failure["exit_code"] = receipt["exit_code"];
        if (receipt.contains("_host_execution")) failure["_host_execution"] = receipt["_host_execution"];
        history.append(failure);
        workflow["testFailures"] = history;
    }
    auto checks = workflow.value("integrationChecks").toArray();
    if (independent && !id.isEmpty()) {
        auto targets = workflow.value("verificationTargets").toArray();
        const auto target = WorkflowRules::detail::target(receipt);
        if (fresh && !targets.contains(target)) targets.append(target);
        workflow["verificationTargets"] = targets;
    }
    for (qsizetype i = checks.size(); i > 0; --i) {
        auto check = checks.at(i-1).toObject();
        if (fresh && !WorkflowRules::detail::sameTarget(check,receipt) &&
            !(conflict && WorkflowRules::detail::executionKey(check,check["callId"].toString()) == key)) continue;
        if (independent || (fresh && ok && !conflict)) {
            checks.removeAt(i-1);
        } else {
            check.remove("callId");
            check.remove("_host_execution");
            check.remove("candidate_version");
            checks.replace(i-1,check);
        }
    }
    if (fresh && ok && !conflict) {
        auto check = WorkflowRules::detail::target(receipt);
        check["revision"] = revision;
        check["callId"] = id;
        check["candidate_version"] = receipt["candidate_version"];
        if (receipt.contains("_host_execution")) check["_host_execution"] = receipt["_host_execution"];
        if (independent) check["source_read_only"] = true;
        checks.append(check);
    }
    workflow["integrationChecks"] = checks;
    // A new failure removed the matching old success above. Only a later
    // fresh result on the current candidate and revision can discharge it.
    if (workflow.contains("testFailures")) {
        QSet<QStringList> covered;
        const auto keyFor = [](const QJsonObject& test) {
            return QStringList{test["system"].toString(),test["mode"].toString(),test["cwd"].toString()};
        };
        if (fresh && !conflict && ok) {
            for (const auto value : checks) {
                const auto check = value.toObject();
                if (check["revision"] == revision && check["candidate_version"] == receipt["candidate_version"] &&
                    !check["callId"].toString().isEmpty()) covered.insert(keyFor(check));
            }
        }
        QJsonArray failed;
        const auto history = workflow.value("testFailures").toArray();
        for (qsizetype i = history.size(); i > 0; --i) {
            const auto failure = history.at(i-1).toObject();
            const auto target = keyFor(failure);
            if (covered.contains(target)) continue;
            covered.insert(target);
            failed.append(failure);
        }
        if (failed.isEmpty()) workflow.remove("failedTests");
        else workflow["failedTests"] = failed;
    }
    return !conflict;
}

namespace detail {
struct Requirement {
    qint64 number;
    QJsonObject target;
    bool sameTicket = false;
};

inline bool covers(const QJsonObject& actual, const QJsonObject& target) {
    // An explicitly assigned verification with no prior run has no known cwd.
    if (!target.contains("cwd")) return target["mode"] == "test" && actual["mode"] == "test";
    return actual["system"] == target["system"] && actual["cwd"] == target["cwd"]
        && (actual["mode"] == target["mode"] || (actual["mode"] == "test" && target["mode"] == "default"));
}

inline void collect(const CollaborationRequest& ticket, const QString& directory, const QString& root,
                    const ProjectFileAccess::DriveBinding& drive, const QJsonObject& inputs, QList<Requirement>& required,
                    QMap<QString,QList<QJsonObject>>& witnessed) {
    const auto& workflow = ticket.workflow;
    const auto build = workflow.value("build").toObject();
    // Retain the obligation even if the manifest or execution journal is lost.
    // Another developer can cover ordinary integration targets, never a contract.
    const bool contracted = WorkflowRules::requiresBuild(workflow);
    if (developer(ticket)) required.append({ticket.number,build,contracted});
    const auto checks = workflow.value("integrationChecks").toArray();
    const bool independent = WorkflowRules::verificationOnly(workflow);
    if (independent) {
        const auto targets = workflow.value("verificationTargets").toArray();
        // A developer's own test cannot stand in for the verifier, even
        // before the latter has recorded its first concrete test target.
        if (targets.isEmpty()) required.append({ticket.number,QJsonObject{{"mode","test"}},true});
        for (const auto& target : targets) required.append({ticket.number,target.toObject(),true});
    } else {
        for (const auto& value : checks) {
            const auto check = value.toObject();
            if (check["mode"] == "test") required.append({ticket.number,check,contracted});
        }
    }
    for (const auto& value : workflow.value("items").toArray()) {
        const auto item = value.toObject();
        if (item["check"] == "test") {
            auto target = item["verification"].toObject();
            target["mode"] = "test";
            required.append({ticket.number,target,contracted});
        }
    }

    // One input manifest per execution revision. Earlier calls on that exact
    // candidate may prove other targets, never another revision or workspace.
    if (checks.isEmpty()) return;
    auto execution = ticket;
    execution.revision = executionRevision(ticket);
    const auto last = checks.last().toObject();
    const auto candidate = last["candidate_version"].toString(), call = last["callId"].toString();
    if (last["revision"].toInt() != execution.revision || call.isEmpty() || !TicketBuildEvidence::digest(candidate)) return;
    if (independent && !WorkflowRules::independentTests(workflow,execution.revision,candidate)) return;
    if (developer(ticket) && (build["callId"] != call || build["candidate_version"] != candidate)) return;
    QJsonObject proof;
    QString reason;
    bool live = false;
    if (inputs.isEmpty() || !TicketBuildEvidence::load(directory,root,execution,call,candidate,proof,live,reason,&drive) || !live ||
        !WorkflowRules::detail::sameTarget(last,proof) || proof["files"].toObject() != inputs) return;
    auto& current = witnessed[candidate];
    for (const auto& value : checks) {
        auto check = value.toObject();
        if (check["revision"].toInt() == execution.revision && !check["callId"].toString().isEmpty() &&
            check["candidate_version"] == candidate) {
            check["ticket"] = ticket.number;
            current.append(check);
        }
    }
}
} // namespace detail

inline bool verify(const QList<CollaborationRequest>& tickets, const QString& root,
                   const QMap<qint64,QString>& directories, QString& error, QJsonObject* proof = nullptr,
                   const QString& rootDriveIdentity = {}, const CommandScratch::Target& target = {},
                   const QJsonObject& deliveryHashes = {}) {
    if (proof) *proof = {};
    if (tickets.isEmpty()) return deliveryHashes.isEmpty() ||
        TicketSource::fail(error,QStringLiteral("找不到交付快照所属的工单，无法核验。"));
    const auto drive = ProjectFileAccess::DriveBinding::forPath(root);
    if (!SessionDirectories::checkRoot(root,drive,rootDriveIdentity,error)) return false;
    QJsonObject inputs;
    const auto record = [&](const QString& path, const QString& digest) {
        inputs.insert(path,digest);
        return true;
    };
    const auto contracted = std::any_of(tickets.cbegin(),tickets.cend(),[](const auto& ticket) {
        return WorkflowRules::requiresBuild(ticket.workflow);
    });
    const auto enumeration = contracted ? TicketSource::Enumeration::RequireComplete : TicketSource::Enumeration::Default;
    if (!TicketBuildEvidence::scanInputs(root,true,record,error,enumeration,&drive,target)) return false;
    for (auto it = deliveryHashes.constBegin(); it != deliveryHashes.constEnd(); ++it)
        if (inputs.value(it.key()) != it.value())
            return TicketSource::fail(error,QStringLiteral("当前源码与待签收的交付快照不符，请重新验证：") + it.key());
    QList<detail::Requirement> required;
    QMap<QString,QList<QJsonObject>> witnessed;
    for (const auto& ticket : tickets) {
        const auto hint = WorkflowRules::detail::failedTestHint(ticket.workflow);
        if (!hint.isEmpty()) return TicketSource::fail(error,QStringLiteral("工单 #%1 的测试尚未通过。").arg(ticket.number)+hint);
        detail::collect(ticket,directories.value(ticket.number),root,drive,inputs,required,witnessed);
    }
    if (!drive.current())
        return TicketSource::fail(error,QStringLiteral("项目驱动器映射在集成核验期间已变化，请恢复原映射后重新核验。"));
    if (contracted && witnessed.isEmpty())
        return TicketSource::fail(error,QStringLiteral("当前候选缺少交付约定所需的本修订实际执行证明，请退回重新验证。"));
    // Do not combine evidence from distinct candidate versions.
    if (witnessed.isEmpty()) witnessed.insert(QString{},QList<QJsonObject>{});
    for (auto it = witnessed.cbegin(); it != witnessed.cend(); ++it) {
        const auto& checks = it.value();
        const auto missing = std::find_if(required.cbegin(),required.cend(),[&](const auto& obligation) {
            return std::none_of(checks.cbegin(),checks.cend(),[&](const auto& check) {
                return (!obligation.sameTicket || check["ticket"].toInteger() == obligation.number)
                    && detail::covers(check,obligation.target);
            });
        });
        if (missing == required.cend()) {
            if (proof) {
                QJsonArray evidence;
                for (const auto& check : checks) evidence.append(check);
                *proof = {{"candidate_version",it.key()},{"checks",evidence}};
            }
            error.clear();
            return true;
        }
        error = QStringLiteral("当前集成版本缺少工单 #%1 对应的有效回执。请退回重验，在当前源码上%2，成功后重新交付。")
            .arg(missing->number).arg(WorkflowRules::buildInstruction(missing->target));
    }
    return false;
}
} // namespace IntegrationAcceptance
