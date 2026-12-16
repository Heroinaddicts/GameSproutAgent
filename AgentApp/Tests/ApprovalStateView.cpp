#include "IApprovalModule.h"
#include "CodexApprovalPolicy.h"
#include "NativeApproval.h"
#include <QVariant>
#include <QCoreApplication>
#include <QDir>
#include <algorithm>
#include <stdexcept>

using namespace AgentApp;
namespace {
void verify(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

class ApprovalStateView final : public IAgentView {
    IApprovalModule* approvals_ = nullptr;
    bool finished_ = false;
    bool Initialize(AgentViewApi* api) override { return AgentGetModule(api, approvals_, ApprovalModule); }
    bool Launch(AgentViewApi*) override { return true; }
    void Release(AgentViewApi*) override {}

    ProjectCommandRecord nativeRecord(const NativeCommandItem& item) const {
        for (const auto& record : approvals_->Records(item.sessionId)) {
            if (record.sessionId == item.sessionId && record.kind == item.kind && record.threadId == item.threadId && record.turnId == item.turnId &&
                record.callId == item.itemId) return record;
        }
        throw std::runtime_error("Missing native item");
    }
    void permissionDecisions(bool restore) {
        const QDir fixture(QCoreApplication::instance()->property("agentapp.dataDirectory").toString());
        const QStringList roots{fixture.absoluteFilePath("Impl"), fixture.absoluteFilePath("Api"), fixture.absoluteFilePath("Tests")};
        for (const auto& root : roots) verify(fixture.mkpath(root), "Cannot create approval fixture directory");
        const auto policy = CodexApprovalPolicy::For(AgentApprovalMode::Ask, true);
        const auto settings = policy.TurnSettings("thread", roots);
        verify(settings["cwd"] == roots.first() &&
               settings["sandboxPolicy"].toObject()["writableRoots"].toArray() == QJsonArray::fromStringList(roots.mid(1)) &&
               policy.Matches(settings, "sandboxPolicy", roots), "Incorrect default cwd or writable roots");
        verify(!policy.Matches(settings, "sandboxPolicy", roots.mid(0,2)) &&
               !policy.Matches(settings, "sandboxPolicy", QStringList{fixture.absoluteFilePath("Other")} + roots.mid(1)) &&
               !policy.Matches(settings, "sandboxPolicy", roots + QStringList{fixture.absoluteFilePath("Tools")}),
               "Accepted a different workspace scope from Codex");
        auto reported = settings;
        reported.remove("cwd");
        verify(!policy.Matches(reported, "sandboxPolicy", roots), "Accepted settings with missing cwd");
        reported["cwd"] = "";
        verify(!policy.Matches(reported, "sandboxPolicy", roots), "Accepted settings with empty cwd");
        reported["cwd"] = roots.first();
        verify(policy.Matches(reported, "sandboxPolicy", roots), "Rejected settings with confirmed cwd");
        const QJsonObject profile{{"fileSystem",QJsonObject{{"write",QJsonArray{"C:/export"}}}},{"network",QJsonValue::Null}};
        const auto offer = NativeApproval::describe("item/permissions/requestApproval", {{"permissions",profile}}, {});
        const auto allowed = offer.reply("accept");
        verify(offer.kind == "permission" && offer.reason.contains("C:/export") && allowed["scope"] == "turn" &&
               allowed["permissions"].toObject().size() == 1 && allowed["permissions"].toObject()["fileSystem"] == profile["fileSystem"] &&
               offer.reply("decline")["permissions"].toObject().isEmpty(), "Permission response widened its scope");
        const QJsonArray changes{QJsonObject{{"path","example.txt"},{"kind",QJsonObject{{"type","update"},{"move_path","new.txt"}}},
                                            {"diff","-before\n+after"}}};
        const auto patch = NativeApproval::describe("item/fileChange/requestApproval",{},changes);
        verify(patch.action.contains("example.txt") && patch.action.contains("new.txt") && patch.reason.contains("+after") &&
               patch.reply("accept")["decision"] == "accept" &&
               NativeApproval::describe("item/fileChange/requestApproval",{},{}).action.isEmpty(), "Incorrect patch approval");
        const auto net = NativeApproval::describe("item/commandExecution/requestApproval",
                {{"networkApprovalContext",QJsonObject{{"host","example.test"},{"protocol","https"}}}}, {});
        verify(net.kind == "network" && net.reason.contains("https") && net.action.contains("example.test") &&
               net.reply("decline")["decision"] == "decline", "Network host or decision lost");
        const NativeCommandItem grant{"grant-owner","thread","turn","grant",offer.action,"C:/work",offer.kind};
        if (!restore) {
            QString decision, error;
            auto id = approvals_->RequestNativeApproval(grant,"grant-1",offer.reason,[&](const QString& d){decision=d;});
            verify(approvals_->Pending(grant.sessionId).first().kind == "permission" &&
                   approvals_->Decide(grant.sessionId,id,true,error) && decision == "accept", "Scoped grant failed");
            approvals_->EndNativeTurn(grant.sessionId,grant.threadId,grant.turnId);
        }
        const auto row = nativeRecord(grant);
        verify(row.kind == "permission" && row.status == "granted" && row.nativeFinal && !row.exitCode,
               "A grant was mistaken for an executed command");
        auto command = grant;
        command.kind = "command";
        command.command = "cmake --version";
        approvals_->ObserveNative(command,"completed","version",0);
        const auto related = approvals_->Records(grant.sessionId);
        verify(related.size() == 2 && std::any_of(related.cbegin(),related.cend(),[](const auto& r) {
            return r.kind == "command" && r.exitCode == 0;
        }), "A scoped grant consumed its triggering command");
    }
    void automaticReviews(bool restore) {
        const NativeCommandItem command{"review-owner","thread","turn","approved","cmake --version","C:/work"};
        if (!restore) approvals_->ObserveNative(command,"completed","executed",0);
        const QStringList outcomes{"approved","denied","timedOut","aborted"};
        for (const auto& outcome : outcomes) {
            auto item = command;
            item.kind = "autoReview";
            item.itemId = outcome;
            // Network reviews have no target. Other independent reviews can share the same command.
            const QString target = outcome == "timedOut" ? QString() : command.itemId;
            if (!restore) {
                approvals_->ObserveAutoReview({item,target,"inProgress",{}, {},1234});
                QString decision;
                verify(approvals_->RequestNativeApproval(item,"manual","", [&](const QString& d) { decision = d; }).isEmpty()
                       && decision == "cancel", "An automatic review became a manual approval request");
                approvals_->ObserveNative(item,"completed","",0);
                verify(approvals_->Pending(command.sessionId).isEmpty(), "Auto review opened human approval controls");
                approvals_->ObserveAutoReview({item,target,outcome,"high","expected rationale",1234});
                approvals_->ObserveAutoReview({item,target,"inProgress",{}, {},1234});
            }
            bool found = false;
            for (const auto& row : approvals_->Records(command.sessionId)) {
                if (row.kind != "autoReview" || row.callId != item.itemId) continue;
                verify(row.nativeFinal && row.status == outcome && row.riskLevel == "high" &&
                       row.reason == "expected rationale" && row.targetItemId == target &&
                       row.startedMs == 1234 && !row.exitCode && row.approvalHistory.isEmpty(),
                       "Automatic decision lost metadata or was treated as an execution");
                QString error;
                verify(!approvals_->Decide(command.sessionId,row.requestId,true,error), "Human approval reused a review");
                found = true;
            }
            verify(found, "Missing automatic review");
        }
        const auto records = approvals_->Records(command.sessionId);
        verify(records.size() == outcomes.size() + 1, "Review duplicated or merged with its target command");
        verify(std::any_of(records.cbegin(),records.cend(),[](const auto& r) {
            return r.kind == "command" && r.status == "completed" && r.exitCode == 0 && r.output == "executed";
        }), "Automatic decision overwrote its target's actual outcome");
    }
    void nativeCommands(bool restore) {
        NativeCommandItem build{"native-owner", "main-thread", "turn-1", "item", "cargo build", "C:/work"};
        auto sibling = build;
        sibling.threadId = "child-thread";
        const NativeCommandItem probe{"native-other", "other-thread", "turn-1", "item", "rustc -V", "C:/another"};
        auto orphan = build;
        orphan.itemId = "active-at-shutdown";
        QString error;
        if (restore) {
            const auto built = nativeRecord(build);
            verify(built.nativeFinal && built.exitCode == 0 && built.output == "Built!" && built.approvalHistory.size() == 2,
                   "Native terminal state or per-checkpoint history lost on restart");
            verify(approvals_->Pending(build.sessionId).isEmpty() && nativeRecord(orphan).status == "unknown",
                   "Restart recovered a stale native approval or claimed an unknown result");
            verify(nativeRecord(sibling).status == "cancelled" && nativeRecord(probe).exitCode == 42,
                   "Mixed up commands with identical item IDs on different threads");
            return;
        }

        approvals_->ObserveNative(build, "running");
        approvals_->ObserveNative(sibling, "running");
        QStringList decisions;
        const auto recordDecision = [&](const QString& d) { decisions << d; };
        const auto prompt = approvals_->RequestNativeApproval(build, "checkpoint-1", "Build project", recordDecision);
        const auto duplicate = approvals_->RequestNativeApproval(build, "checkpoint-1", "Build project", recordDecision);
        auto subcommand = build;
        subcommand.command = "fetch dependencies";
        const auto second = approvals_->RequestNativeApproval(subcommand, "checkpoint-2", "Access package registry", recordDecision);
        verify(!prompt.isEmpty() && prompt == duplicate && prompt != second && approvals_->Pending(build.sessionId).size() == 2,
               "Concurrent native requests collapsed into one checkpoint");
        verify(approvals_->RequestNativeApproval(subcommand, "checkpoint-1", "Build project", recordDecision).isEmpty() &&
               decisions == QStringList{"cancel"}, "Allowed a changed command under the same checkpoint");
        verify(!approvals_->Decide(probe.sessionId, prompt, true, error) &&
               !approvals_->Decide(build.sessionId, nativeRecord(build).requestId, true, error),
               "Command or foreign session could approve a checkpoint");
        verify(approvals_->Decide(build.sessionId, prompt, true, error) && !approvals_->Decide(build.sessionId, prompt, true, error)
               && decisions == QStringList{"cancel", "accept", "accept"}, "Duplicate UI decision sent");
        verify(approvals_->RequestNativeApproval(build, "checkpoint-1", "Build project", recordDecision).isEmpty()
               && decisions.last() == "cancel", "Replay silently reused a historical grant");
        approvals_->ResolveNativeApproval(second);
        verify(approvals_->Pending(build.sessionId).isEmpty() && decisions.size() == 4, "Server resolution sent another decision");
        approvals_->ObserveNative(build, "running", "Build");
        approvals_->ObserveNative(build, "completed", "Built!", 0);
        approvals_->ObserveNative(build, "running", "stale data");
        approvals_->ObserveNative(build, "failed", "late event", 1);
        verify(nativeRecord(build).status == "completed" && nativeRecord(build).output == "Built!",
               "A stale duplicate rewrote a terminal item");

        const auto sp = approvals_->RequestNativeApproval(sibling, "checkpoint-1", "sibling", recordDecision);
        verify(!sp.isEmpty(), "Sibling approval reused parent checkpoint");
        approvals_->EndNativeTurn(build.sessionId, build.threadId, build.turnId);
        verify(approvals_->Pending(build.sessionId).size() == 1, "Closing main turn cancelled sibling's checkpoint");
        approvals_->Cancel(build.sessionId, build.turnId, false, {}, build.threadId);
        verify(approvals_->Pending(build.sessionId).size() == 1, "Interrupting main thread cancelled sibling's checkpoint");
        approvals_->Cancel(sibling.sessionId, sibling.turnId, false, sibling.itemId, sibling.threadId);
        verify(approvals_->Pending(sibling.sessionId).isEmpty() && decisions.last()=="cancel", "Native cancellation did not revoke the prompt");
        approvals_->ObserveNative(sibling, "denied", {});
        verify(nativeRecord(sibling).status == "cancelled", "Cancelled checkpoint relabelled as a user rejection");

        approvals_->ObserveNative(probe, "running");
        approvals_->ObserveNative(probe, "failed", "compiler error", 42);
        verify(nativeRecord(probe).status == "failed" && nativeRecord(probe).exitCode == 42,
               "Command without a prompt lost exit code or output");
        approvals_->ObserveNative(orphan, "running");
        approvals_->RequestNativeApproval(orphan, "lost-checkpoint", "pending when the client closes", [](const QString&){});
    }
    void lifecycle(bool restore) {
        const auto command = [](const QString& id) {
            return NativeCommandItem{"s","thread","turn",id,"cmake --version",QCoreApplication::instance()->property("agentapp.dataDirectory").toString()};
        };
        const auto once=command("once"), deny=command("deny"), waiting=command("waiting"), orphan=command("orphan");
        QString error;
        QStringList replies;
        auto request = [&](const NativeCommandItem& item) {
            return approvals_->RequestNativeApproval(item,"prompt","test",[&replies](const QString& d){ replies << d; });
        };
        if (!restore) {
            const auto id=request(once);
            verify(!id.isEmpty() && request(once)==id && approvals_->Pending("s").size()==1 && replies.isEmpty(),
                   "Duplicate command started before consent");
            verify(!approvals_->Decide("other",id,true,error) && approvals_->Decide("s",id,true,error) &&
                   !approvals_->Decide("s",id,true,error) && replies==QStringList{"accept","accept"},
                   "Cross-session or duplicate decision");
            verify(nativeRecord(once).status=="approved" && !nativeRecord(once).exitCode, "Consent counted as execution");
            approvals_->ObserveNative(once,"running");
            approvals_->ObserveNative(once,"completed","exact output",0);
            verify(request(once).isEmpty() && replies.last()=="cancel" && nativeRecord(once).exitCode==0,
                   "Terminal item reopened");
            verify(approvals_->Decide("s",request(deny),false,error) && replies.last()=="decline", "Cannot deny");
            approvals_->ObserveNative(deny,"denied");
            const auto cancelled=request(waiting);
            approvals_->Cancel("s","turn",false,waiting.itemId,"thread");
            verify(replies.last()=="cancel" && !approvals_->Decide("s",cancelled,true,error), "Cancelled prompt remained valid");
            verify(approvals_->Decide("s",request(orphan),true,error) && replies.last()=="accept", "Cannot approve orphan");
            approvals_->ObserveNative(orphan,"running");
        } else {
            const auto saved=nativeRecord(once);
            verify(saved.status=="completed" && saved.output=="exact output" && saved.exitCode==0, "Lost completion");
            verify(nativeRecord(deny).status=="denied" && nativeRecord(waiting).status=="cancelled" &&
                   nativeRecord(orphan).status=="unknown" && approvals_->Pending("s").isEmpty(),
                   "Revived stale decision or lost uncertain process");
            for (const auto& item : {once,deny,waiting,orphan}) {
                const auto prompts=nativeRecord(item).approvalHistory.keys();
                verify(prompts.size()==1 && !approvals_->Decide("s",prompts.first(),true,error) &&
                       request(item).isEmpty(), "Reused historical consent");
            }
            verify(replies.size()==4 && !replies.contains("accept") && approvals_->Records("s").size()==4,
                   "Replayed a recovered command");
        }
    }
    void Update(AgentViewApi*) override {
        if (finished_) return;
        finished_ = true;
        const bool restore = qEnvironmentVariable("AGENT_TEST_APPROVAL_PASS") != "first";
        lifecycle(restore);
        nativeCommands(restore);
        permissionDecisions(restore);
        automaticReviews(restore);
        std::puts("Verified approval lifecycle");
        QCoreApplication::quit();
    }
};
}
AgentViewInstance(ApprovalStateView)
