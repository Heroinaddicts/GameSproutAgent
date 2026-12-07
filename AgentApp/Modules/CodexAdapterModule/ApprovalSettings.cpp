#include "CodexAdapterModule.h"
#include "CodexApprovalPolicy.h"

#include <QTimer>

void CodexAdapterModule::ApplyTurnPolicy(const QString& sessionId, const QString& text, AgentApprovalMode mode, CodexInputKind kind) {
    const auto serial = ++policySerial_;
    policyChanges_.insert(sessionId, {serial, mode, text, kind});
    const auto child = children_.constFind(sessionId);
    const auto session = sessions_.value(sessionId);
    const auto policy = CodexApprovalPolicy::For(mode, !session.isolatedWorkOrder && (child == children_.cend() || child->task.spec.kind == "test"));
    Request("thread/settings/update", policy.TurnSettings(session.threadId, session.roots),
        [this, sessionId, serial](const QJsonObject&, const QString& error) {
            auto change = policyChanges_.find(sessionId);
            if (change == policyChanges_.end() || change->serial != serial) return;
            if (!error.isEmpty()) {
                policyChanges_.erase(change);
                sessions_[sessionId].startingTurn = false;
                execution_->Release(sessionId,{});
                Failure(sessionId, QStringLiteral("切换审批模式失败：") + error);
                return;
            }
            change->acknowledged = true;
            ContinuePolicyChange(sessionId);
        });
    // A constrained server can retain its old settings and emit no change event.
    QTimer::singleShot(10000, process_.get(), [this, sessionId, serial] {
        const auto change = policyChanges_.constFind(sessionId);
        if (change == policyChanges_.cend() || change->serial != serial) return;
        policyChanges_.remove(sessionId);
        sessions_[sessionId].startingTurn = false;
        execution_->Release(sessionId,{});
        Failure(sessionId, QStringLiteral("Codex 未确认所选审批模式。请检查服务端权限策略，或选择其他模式后重试。"));
    });
}

void CodexAdapterModule::SettingsUpdated(const QString& sessionId, const QJsonObject& settings) {
    auto& session = sessions_[sessionId];
    const auto child = children_.constFind(sessionId);
    const bool terminal = !session.isolatedWorkOrder && (child == children_.cend() || child->task.spec.kind == "test");
    session.policyConfirmed = CodexApprovalPolicy::For(session.mode, terminal).Matches(settings, "sandboxPolicy", session.roots);
    auto change = policyChanges_.find(sessionId);
    if (change == policyChanges_.end()) return;
    change->confirmed = CodexApprovalPolicy::For(change->mode, terminal).Matches(settings, "sandboxPolicy", session.roots);
    ContinuePolicyChange(sessionId);
}

void CodexAdapterModule::ContinuePolicyChange(const QString& sessionId) {
    const auto change = policyChanges_.constFind(sessionId);
    if (change == policyChanges_.cend() || !change->acknowledged || !change->confirmed) return;
    // The correlated RPC and the effective settings notification can arrive in either order.
    const auto confirmed = policyChanges_.take(sessionId);
    auto& session = sessions_[sessionId];
    session.mode = confirmed.mode;
    session.policyConfirmed = true;
    StartTurn(sessionId, confirmed.text, confirmed.kind);
}
