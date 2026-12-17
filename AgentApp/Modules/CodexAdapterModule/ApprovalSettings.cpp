#include "CodexAdapterModule.h"
#include "CodexApprovalPolicy.h"

#include <QTimer>

void CodexAdapterModule::ApplyTurnPolicy(const QString& sessionId, const QString& text, AgentApprovalMode mode, CodexInputKind kind) {
    const auto serial = ++policySerial_;
    policyChanges_.insert(sessionId, {serial, mode, text, kind});
    const auto session = sessions_.value(sessionId);
    const auto policy = CodexApprovalPolicy::For(mode, CanUseTerminal(sessionId, session));
    auto settings = policy.TurnSettings(session.threadId, session.roots);
    // thread/settings/update takes roots on the environment. With cwd alone
    // Codex reuses the previous roots when checking the requested sandbox.
    if (session.roots.size() > 1 ||
        !session.effectiveSettings.value("sandboxPolicy").toObject().value("writableRoots").toArray().isEmpty()) {
        settings["environments"] = QJsonArray{QJsonObject{{"environmentId", "local"}, {"cwd", session.roots.first()},
            {"runtimeWorkspaceRoots", QJsonArray::fromStringList(session.roots)}}};
    }
    Request("thread/settings/update", settings,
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
    QTimer::singleShot(10000, transport_.get(), [this, sessionId, serial] {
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
    const bool terminal = CanUseTerminal(sessionId, session);
    session.effectiveSettings = settings;
    if (!session.workspace.normalize(session.effectiveSettings, "sandboxPolicy", session.isolatedDynamicTools))
        session.effectiveSettings = {};
    if (session.nativeCommands && !session.turnId.isEmpty() && !CanRunProjectCommands(sessionId,session))
        StopNativeCommands(sessionId,session);
    auto change = policyChanges_.find(sessionId);
    if (change == policyChanges_.end()) return;
    change->confirmed = CodexApprovalPolicy::For(change->mode, terminal).Matches(session.effectiveSettings, "sandboxPolicy", session.roots);
    ContinuePolicyChange(sessionId);
}

void CodexAdapterModule::ContinuePolicyChange(const QString& sessionId) {
    const auto change = policyChanges_.constFind(sessionId);
    if (change == policyChanges_.cend() || !change->acknowledged || !change->confirmed) return;
    // The correlated RPC and the effective settings notification can arrive in either order.
    const auto confirmed = policyChanges_.take(sessionId);
    auto& session = sessions_[sessionId];
    session.mode = confirmed.mode;
    StartTurn(sessionId, confirmed.text, confirmed.kind);
}
