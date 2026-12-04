#include "IApprovalModule.h"
#include <QCoreApplication>
#include <stdexcept>

using namespace AgentApp;
namespace {
void verify(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

class ApprovalStateView final : public IAgentView {
    IApprovalModule* approvals_ = nullptr;
    bool finished_ = false;
    int starts_ = 0;
    int replies_ = 0;
    ProjectToolCall call_{"s", "thread", "turn", "once", "test-root", "run_project_command", {}};
    bool Initialize(AgentViewApi* api) override { return AgentGetModule(api, approvals_, ApprovalModule); }
    bool Launch(AgentViewApi*) override { return true; }
    void Release(AgentViewApi*) override {}

    void send(const QString& callId) {
        call_.callId = callId;
        approvals_->Submit(call_, {"cmake", "--version"}, "test",
            [this](const ProjectCommandRecord&){ ++starts_; },
            [this](bool, const QString&){ ++replies_; });
    }
    ProjectCommandRecord find(const QString& callId) const {
        for (const auto& r : approvals_->Records("s")) if (r.callId == callId) return r;
        throw std::runtime_error("Missing command");
    }
    ProjectCommandRecord nativeRecord(const NativeCommandItem& item) const {
        for (const auto& record : approvals_->Records(item.sessionId)) {
            if (record.native && record.threadId == item.threadId && record.turnId == item.turnId &&
                record.callId == item.itemId) return record;
        }
        throw std::runtime_error("Missing native item");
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
        const auto ids = approvals_->Cancel(sibling.sessionId, sibling.turnId, false, sibling.itemId, sibling.threadId);
        verify(ids.isEmpty() && decisions.last() == "cancel", "Native cancellation launched a standalone process termination");
        approvals_->ObserveNative(sibling, "denied", {});
        verify(nativeRecord(sibling).status == "cancelled", "Cancelled checkpoint relabelled as a user rejection");

        approvals_->ObserveNative(probe, "running");
        approvals_->ObserveNative(probe, "failed", "compiler error", 42);
        verify(nativeRecord(probe).status == "failed" && nativeRecord(probe).exitCode == 42,
               "Command without a prompt lost exit code or output");
        approvals_->ObserveNative(orphan, "running");
        approvals_->RequestNativeApproval(orphan, "lost-checkpoint", "pending when the client closes", [](const QString&){});
    }
    void Update(AgentViewApi*) override {
        if (finished_) return;
        finished_ = true;
        QString error;
        if (qEnvironmentVariable("AGENT_TEST_APPROVAL_PASS") == "first") {
            send("once");
            send("once");
            const auto id = find("once").requestId;
            verify(approvals_->Records("s").size() == 1 && starts_ == 0, "Executed before approval");
            verify(!approvals_->Decide("other", id, true, error), "Cross-session approval");
            verify(approvals_->Decide("s", id, true, error), "Cannot approve");
            verify(!approvals_->Decide("s", id, true, error), "Duplicate approval");
            approvals_->Output(id, "exact output");
            approvals_->Finish(id, 0, {});
            send("once");
            verify(starts_ == 1 && replies_ == 3 && find("once").exitCode == 0, "Repeated call relaunched");
            send("deny");
            verify(approvals_->Decide("s", find("deny").requestId, false, error), "Cannot deny");
            send("waiting");
            send("orphan");
            verify(approvals_->Decide("s", find("orphan").requestId, true, error), "Cannot stage interrupted process");
            verify(starts_ == 2 && replies_ == 4, "Pending call executed");
        } else {
            verify(find("once").status == "completed" && find("once").output == "exact output", "Lost completion");
            verify(find("deny").status == "denied" && find("waiting").status == "cancelled" &&
                   find("orphan").status == "unknown", "Revived stale decision or lost uncertain process");
            for (const auto& id : {"once", "deny", "waiting", "orphan"}) send(id);
            verify(starts_ == 0 && replies_ == 4, "Replayed a recovered command");
            verify(!approvals_->Decide("s", find("waiting").requestId, true, error), "Approved stale request");
        }
        nativeCommands(qEnvironmentVariable("AGENT_TEST_APPROVAL_PASS") != "first");
        std::puts("Verified approval lifecycle");
        QCoreApplication::quit();
    }
};
}
AgentViewInstance(ApprovalStateView)
