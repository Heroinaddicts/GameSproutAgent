#include "CodexAdapterModule.h"
#include "NativeTurnOutcome.h"

#include <QDebug>
#include <utility>

QString CodexAdapterModule::InterruptVerification(const QString& actor, Session& session) {
    // Invalidate the async verifier before writing the verdict or notifying listeners.
    session.verifying = false;
    auto* flow = dynamic_cast<ISessionWorkflow*>(collaboration_);
    QString error;
    if (flow && flow->InterruptSessionVerification(actor,session.activeTicket,session.turnId,error)) {
        const auto reason = flow->AcceptanceFailure(session.output.projectId,actor,session.threadId,session.turnId);
        if (!reason.isEmpty()) return reason;
    }
    const auto message = QStringLiteral("无法确认宿主核验中断记录，请重新打开会话核对。") + error;
    qCritical().noquote() << message;
    return message;
}

void CodexAdapterModule::NativeTurnCompleted(const QString& sessionId, const QString& threadId, const QString& turnId,
                                              const QJsonObject& turn, ReceiptSource source) {
    auto it = sessions_.find(sessionId);
    if (it == sessions_.end() || it->threadId != threadId) return;
    // Native completion is final once host verification owns this turn.
    if (it->verifying && source != ReceiptSource::Host) return;
    if (turnId.isEmpty() || it->endedTurns.contains(turnId) || (!it->turnId.isEmpty() && it->turnId != turnId) ||
        (!it->spec.submission.isEmpty() && turn.value("clientTurnId").isString() &&
         turn.value("clientTurnId") != it->spec.submission)) return;
    auto recovery = CodexRecovery::None;
    if (it->turnId == turnId) {
        if (source != ReceiptSource::Host && !children_.contains(sessionId)) {
            auto evidence = NativeTurnOutcome::capture(
                dynamic_cast<const IAgentHistory*>(runs_),sessionId,threadId,turn,&it->dynamicCalls);
            it->previousTurnOutcome = std::move(evidence.context);
            if (!it->interrupting && !it->verifying && !it->deliveryPending && it->bindingError.isEmpty() &&
                it->unsettledCalls.isEmpty() && it->threadId == threadId && it->isolatedWorkOrder &&
                it->sessionWork.isEmpty() && it->dispatch.turnId == turnId && it->activeTicket > 0 &&
                it->dispatch.number == it->activeTicket && it->dispatch.revision == it->activeRevision)
                recovery = evidence.recovery;
        }
        StopNativeCommands(sessionId,*it);
    }
    ForgetNativeTools(threadId,turnId);
    if (!it->sessionWork.isEmpty() && it->bindingError.isEmpty() && !it->interrupting &&
        turn["status"] == "completed" && turn["error"].toObject().isEmpty()) {
        if (it->verifying || it->turnId != turnId) return;
        it->verifying = true;
        const auto number = it->activeTicket;
        auto current = [this,sessionId,threadId,turnId,number,generation=connectionGeneration_] {
            const auto entry = sessions_.constFind(sessionId);
            return generation == connectionGeneration_ && entry != sessions_.cend() && entry->verifying &&
                   entry->threadId == threadId && entry->turnId == turnId && entry->activeTicket == number;
        };
        auto finish = [this,sessionId,threadId,turnId,current,turn](const QString& error) mutable {
            if (!current()) return;
            auto& session = sessions_[sessionId];
            session.verifying = false;
            session.sessionWork = {};
            session.activeTicket = 0;
            session.isolatedWorkOrder = session.isolatedExecutor = false;
            auto terminal = turn;
            if (!error.isEmpty() || session.interrupting) {
                terminal["status"] = session.interrupting ? "interrupted" : "failed";
                if (!session.interrupting)
                    terminal["error"] = QJsonObject{{"message",QStringLiteral("本次任务尚未通过验证。") + error}};
            }
            NativeTurnCompleted(sessionId,threadId,turnId,terminal,ReceiptSource::Host);
        };
        auto* flow = dynamic_cast<ISessionWorkflow*>(collaboration_);
        if (flow) flow->FinishSessionWork(sessionId,number,it->output.scratch.directory,
                                          it->output.scratch.driveIdentity,current,std::move(finish));
        else finish(QStringLiteral("无法复核会话任务。"));
        return;
    }
    if (!it->sessionWork.isEmpty()) {
        it->verifying = false;
        it->sessionWork = {};
        it->activeTicket = 0;
        it->isolatedWorkOrder = it->isolatedExecutor = false;
    }
    const auto prefix=turnId+"/summary/";
    // A stopped stream may have delivered progress without item/completed.
    const auto commentary = std::exchange(it->commentary, {});
    for (auto entry = commentary.cbegin(); entry != commentary.cend(); ++entry)
        if (!entry.value().isEmpty())
            trace_->Observe(TraceRef(sessionId,threadId,turnId),"progress",entry.key(),entry.value());
    for (const auto& key : it->streaming.keys()) if (key.startsWith(prefix)) {
        trace_->Observe(TraceRef(sessionId,threadId,turnId),"summary-delta",key.mid(prefix.size()),it->streaming.take(key));
    }
    it->endedTurns.insert(turnId);
    it->spec = {};
    it->startRequest = 0;
    execution_->Release(sessionId,turnId);
    CloseReviewerRoute(sessionId, it.value());
    const auto bindingError = std::exchange(it->bindingError, {});
    it->resume.reset();
    const auto error = !bindingError.isEmpty() ? bindingError :
        it->publication.turnError(turn.value("status").toString(),turn.value("error").toObject().value("message").toString());
    it->startingTurn = false;
    it->interrupting = false;
    it->turnId.clear();
    it->dynamicCalls.clear();
    it->unsettledCalls.clear();
    it->output = {};
    it->publication = {};
    it->origin = {};
    it->streaming.clear();
    it->patchChanges.clear();
    const auto child = children_.constFind(sessionId);
    const auto owner = child == children_.cend() ? sessionId : child->task.sessionId;
    if (child == children_.cend()) StopOwnedChildren(sessionId, turnId);
    CancelQueuedWorkspaceCalls(sessionId, turnId);
    tools_->Cancel(owner, turnId);
    approvals_->EndNativeTurn(owner, threadId, turnId);
    ForgetNativeTurn(threadId, turnId);
    if (!bindingError.isEmpty() || turn.value("status") == "failed" || (!error.isEmpty() && turn.value("status") != "interrupted")) {
        CodexChatEvent failure{CodexChatEvent::Failure, sessionId, threadId, turnId, {},
                               error.isEmpty() ? QStringLiteral("Codex 回合失败。") : error};
        failure.lastTurnStatus = QStringLiteral("failed");
        failure.recovery = recovery;
        Notify(std::move(failure));
    } else {
        Notify({CodexChatEvent::TurnFinished, sessionId, threadId, turnId, {}, turn.value("status").toString()});
    }
}
