#include "CodexAdapterModule.h"
#include "ISessionRoster.h"
#include "../Shared/WorkflowRules.h"
#include "../Shared/TaskIntent.h"

#include <QJsonDocument>
#include <QRegularExpression>

void CodexAdapterModule::Send(const QString& sessionId, const QString& text, AgentApprovalMode mode, const QStringList& roots,
                              CodexInputKind kind, int frozenSpecRevision, const INativeSkills::Selection& skills) {
    SendInput(sessionId,text,mode,roots,kind,{},frozenSpecRevision,skills);
}

void CodexAdapterModule::SendInput(const QString& sessionId, const QString& text, AgentApprovalMode mode,
                                   const QStringList& roots, CodexInputKind kind, const QString& requirementId, int frozenSpecRevision,
                                   const INativeSkills::Selection& skills) {
    auto it = sessions_.find(sessionId);
    if (it == sessions_.end() || it->opening || !ready_ || sessionByThread_.value(it->threadId) != sessionId) {
        Failure(sessionId, QStringLiteral("请先恢复会话连接。"), true);
        return;
    }
    if (!it->turnId.isEmpty() || it->startingTurn || it->queued) {
        Failure(sessionId, QStringLiteral("当前会话正在生成。"));
        return;
    }
    ModelSelection selected;
    QString error;
    if (!ResolveModel(sessionId, selected, error)) {
        Failure(sessionId, error, true);
        return;
    }
    if (roots.isEmpty() || roots.contains(QString{})) {
        Failure(sessionId, QStringLiteral("会话工作目录配置为空。"));
        return;
    }
    const auto thread = it->threadId;
    const auto owner = ExecutionOwner(sessionId);
    const auto project = ProductSession(owner).projectId;
    std::optional<DirectResume> resume;
    if (!requirementId.isEmpty()) {
        resume = DirectResume{project,sessionId,thread,requirementId};
        if (!CheckRequirement(*resume,error)) {
            execution_->Release(sessionId,{});
            Failure(sessionId,error);
            return;
        }
        frozenSpecRevision = resume->specRevision;
    } else if (kind == CodexInputKind::User && owner == sessionId &&
               !CaptureSpec(project,frozenSpecRevision,error)) {
        execution_->Release(sessionId,{});
        Failure(sessionId,error);
        return;
    }
    it->skillChoices = {};
    QJsonArray checked;
    if ((!skills.isEmpty() && (kind != CodexInputKind::User || owner != sessionId || resume)) ||
        !BindNativeSkills(sessionId,roots,skills,checked,error)) {
        execution_->Release(sessionId,{});
        Failure(sessionId,error.isEmpty() ? QStringLiteral("当前回合不能使用所选技能。") : error);
        return;
    }
    it->skillChoices = skills;
    it->roots = roots;
    it->queued = true;
    auto ready = [this,sessionId,thread,owner,project,mode,kind,frozenSpecRevision,resume=std::move(resume)]
                 (const QString& text) mutable {
        auto current = sessions_.find(sessionId);
        if (!ready_ || current == sessions_.end() || current->threadId != thread || !current->queued) {
            execution_->Release(sessionId,{});
            return;
        }
        current->queued = false;
        const auto member = ProductSession(owner);
        if (owner != ExecutionOwner(sessionId) || member.id != owner || member.projectId != project ||
            (owner == sessionId && member.threadId != thread)) {
            execution_->Release(sessionId,{});
            Failure(sessionId,QStringLiteral("排队期间所属项目或会话线程已变更，未提交本轮请求。"));
            return;
        }
        current->startingTurn = true;
        const bool automated = kind == CodexInputKind::Collaboration;
        const auto event = automated ? QJsonDocument::fromJson(text.toUtf8()).object() : QJsonObject{};
        current->isolatedWorkOrder = automated;
        current->activeTicket = event["number"].toInteger();
        current->activeRevision = event["revision"].toInt();
        current->recoverySource = event.value("reconcile").toBool() &&
            event.value("project") == project && current->activeRevision > 0
            ? event.value("resumed_from").toString() : QString{};
        current->isolatedExecutor = automated && event["kind"] == "execute";
        current->sessionWork = {};
        current->bindingError.clear();
        current->spec = {project,sessionId,thread,automated ? -1 : frozenSpecRevision};
        current->resume = std::move(resume);
        current->verifying = false;
        QString outputError;
        if (current->resume && !CheckRequirement(*current->resume,outputError)) {
            current->startingTurn = false;
            execution_->Release(sessionId,{});
            Failure(sessionId,outputError);
            return;
        }
        const auto output = ResolveOutput(sessionId,*current,text,kind,event.value("revision").toInt(),outputError);
        if (!output) {
            current->startingTurn = false;
            execution_->Release(sessionId,{});
            Failure(sessionId,outputError);
            return;
        }
        current->output = *output;
        // Verification can clear the public destination without removing
        // the project's private scratch grant. An explicit override requires
        // the same authority as publication to that path.
        if (!children_.contains(sessionId) && !current->output.explanationOnly &&
            !current->output.writable(project,current->roots,mode))
            for (const auto& entry : projects_->Projects())
                if (entry.id == project) current->output.scratch.directory = entry.outputDirectory;
        current->publication = {};
        if (!current->output.guarded && !current->output.explanationOnly && kind == CodexInputKind::User &&
            !children_.contains(sessionId) && !CoordinatesProject(sessionId)) {
            auto* flow = dynamic_cast<ISessionWorkflow*>(collaboration_);
            QString error;
            QJsonObject binding;
            // A standalone continuation identifies its original work. For a
            // new direction only the ledger can recognize a paused attempt.
            if (!flow || !flow->BeginSessionWork(project,sessionId,thread,output->userRequest,
                                                 output->workflow,output->continuation,binding,error,frozenSpecRevision,
                                                 output->continuation ? output->sourceTurn : current->documents.lastAttemptTurn) ||
                (current->resume && binding.value("number").toInteger() != current->resume->number)) {
                current->startingTurn = false;
                execution_->Release(sessionId,{});
                Failure(sessionId,error.isEmpty() ? QStringLiteral("无法绑定会话任务。") : error);
                return;
            }
            if (!binding.isEmpty()) {
                // A new direction can resume an existing workflow. Keep its
                // original user request local, never in the relay's work key.
                const auto source = binding.value("sourceTurn").toString();
                const auto original = binding.value("userRequest").toString();
                if (original.isEmpty() || (source.isEmpty() && original != output->userRequest) || (output->continuation &&
                    (source.isEmpty() || source != output->sourceTurn || original != output->userRequest))) {
                    current->startingTurn = false;
                    execution_->Release(sessionId,{});
                    Failure(sessionId,QStringLiteral("无法核对直接任务的原请求和回合。"));
                    return;
                }
                if (!source.isEmpty()) {
                    current->output.sourceTurn = source;
                    current->output.userRequest = original;
                    current->output.continuation = true;
                    if (!output->continuation ||
                        (source == current->documents.lastUserTurn && original == current->documents.lastUserRequest))
                        current->output.previousAttemptTurn = current->documents.lastAttemptTurn;
                }
                current->sessionWork = {{"id",binding.value("id")},{"number",binding.value("number")}};
                current->activeTicket = binding["number"].toInteger();
                current->activeRevision = 1;
                current->isolatedWorkOrder = current->isolatedExecutor = true;
                if (WorkflowRules::verificationOnly(flow->SessionProgress(sessionId)))
                    current->output.restrictToVerification();
            } else if (current->output.verificationOnly) {
                current->startingTurn = false;
                execution_->Release(sessionId,{});
                Failure(sessionId,QStringLiteral("无法绑定仅验证任务的受管测试工作区。"));
                return;
            }
        }
        if (kind == CodexInputKind::User && owner == sessionId) {
            // SessionModule persists this identity with the native submission.
            // The topic text, prior page and current attempt never select a budget.
            auto& plan = current->output;
            plan.taskId = productSessions_->TaskIdentity(sessionId,thread,plan.sourceTurn);
            static const QRegularExpression taskKey(QStringLiteral(R"(\A[0-9a-f]{64}\z)"));
            if (!taskKey.match(plan.taskId).hasMatch() || (plan.continuation && plan.sourceTurn.isEmpty())) {
                current->startingTurn = false;
                execution_->Release(sessionId,{});
                Failure(sessionId,QStringLiteral("无法核对本次提交与原任务的费用归属，未发送请求。"));
                return;
            }
        }
        if (current->output.verificationOnly) current->output.restrictToVerification();
        if (!InheritSpec(sessionId,*current,outputError)) {
            current->startingTurn = false;
            execution_->Release(sessionId,{});
            Failure(sessionId,outputError);
            return;
        }
        auto prepare = [this,sessionId,thread,text,mode,kind,generation=connectionGeneration_] {
            const auto live = sessions_.constFind(sessionId);
            if (!ready_ || generation != connectionGeneration_ || live == sessions_.cend() ||
                !live->startingTurn || live->threadId != thread) return;
            CheckWorkspace(sessionId,[this,sessionId,text,mode,kind] { PrepareTurn(sessionId,text,mode,kind); });
        };
        if (current->isolatedExecutor) tools_->WhenReady(sessionId,std::move(prepare));
        else prepare();
    };
    // Child tasks reserve their place before opening their agent thread.
    if (children_.contains(sessionId)) {
        for (const auto& work : execution_->Work(project)) {
            if (work.actor == sessionId && work.owner == owner && work.phase == "starting") { ready(text); return; }
        }
    }
    auto admitted = [this,sessionId,thread,project,kind,explicitResume=!requirementId.isEmpty(),
                     ready=std::move(ready)](const QString& text) mutable {
        const auto live = sessions_.constFind(sessionId);
        if (kind != CodexInputKind::User || explicitResume || live == sessions_.cend() ||
            live->threadId != thread || !live->queued || !live->documents.needsTopic(text)) {
            ready(text);
            return;
        }
        auto search = std::make_shared<TopicSearch>();
        search->actor = sessionId;
        search->client = nativeQueue_.value(sessionId).client;
        search->thread = thread;
        search->project = project;
        search->cursor = live->documents.topicCursor;
        search->topic = live->documents;
        search->topic.topicCursor.clear();
        search->done = [this,sessionId,thread,text,ready=std::move(ready)]
                       (const DocumentOutput::History& topic,const QString& error) mutable {
            auto current = sessions_.find(sessionId);
            if (current == sessions_.end() || current->threadId != thread || !current->queued) {
                execution_->Release(sessionId,{});
                return;
            }
            if (!error.isEmpty() || !current->turnId.isEmpty() || current->opening || current->startingTurn) {
                current->queued = false;
                execution_->Release(sessionId,{});
                Failure(sessionId,error.isEmpty() ? QStringLiteral("原生会话状态已变化，未提交本轮请求。") : error);
                return;
            }
            current->documents = topic;
            ready(text);
        };
        FindEarlierTopic(search);
    };
    if (kind == CodexInputKind::User && sessionId == owner) {
        QueueInput(project,owner,sessionId,thread,text,std::move(admitted));
        return;
    }
    if (!execution_->Acquire(project,owner,sessionId,thread,
                             [admitted=std::move(admitted),text]() mutable { admitted(text); },[this,sessionId,thread] {
        auto current = sessions_.find(sessionId);
        if (current == sessions_.end() || current->threadId != thread) return;
        current->queued = false;
        Notify({CodexChatEvent::QueueCancelled,sessionId,thread});
    })) {
        it->queued = false;
        Failure(sessionId,QStringLiteral("项目执行位置尚未核对完成，输入已保留。"));
    }
}

void CodexAdapterModule::SubmitPreparedTurn(const QString& sessionId, const QString& text, CodexInputKind kind,
                                             QJsonObject params) {
    auto it = sessions_.find(sessionId);
    if (it == sessions_.end() || !it->startingTurn) return;
    const bool isProductSession = !children_.contains(sessionId);
    QString budgetError;
    const bool bindUser = isProductSession && kind == CodexInputKind::User && it->spec.revision >= 0;
    const auto submittedInput = params.value("input").toArray();
    const auto startRequest = ++nextStartRequest_;
    const bool prepared = PrepareNativeChildTurn(sessionId,params,budgetError) &&
        PrepareQueueStart(sessionId,params,budgetError) &&
        execution_->Submitting(sessionId,it->threadId,startRequest,it->isolatedDynamicTools);
    const auto submission = params.value("queuedSubmissionId").toString();
    const bool recorded = prepared && (!isProductSession ||
        productSessions_->RecordProjectTurnSubmission(sessionId,text,submission,it->output.sourceTurn));
    if (!recorded || (bindUser && !it->spec.stage(projects_->DataDirectory(),submission,submittedInput,
                                                   it->output.userRequest,budgetError))) {
        if (recorded && !submission.isEmpty()) {
            QString rollback;
            if (!productSessions_->RejectPendingSubmission(sessionId,it->threadId,submission,rollback))
                budgetError += rollback;
        }
        StopNativeCommands(sessionId,*it);
        CloseReviewerRoute(sessionId, *it);
        it->startingTurn = false;
        execution_->Release(sessionId,{});
        Failure(sessionId,QStringLiteral("无法保存项目执行位置或规格绑定，回合尚未提交。") + budgetError);
        return;
    }
    it->skillChoices = {};
    it->startRequest = startRequest;
#ifdef Q_OS_WIN
    // Only a command launcher created for this submission can receive its
    // destination, even if a later turn happens to reuse an earlier call id.
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    it->nativeStart = (quint64(now.dwHighDateTime) << 32) | now.dwLowDateTime;
#endif
    StartQueuedTurn(sessionId,params,
        [this, sessionId, thread=it->threadId, request=it->startRequest, submission]
        (const QJsonObject&, const QString& error) {
            auto current = sessions_.find(sessionId);
            if (current == sessions_.end() || current->threadId != thread || current->startRequest != request) return;
            current->startRequest = 0;
            // Queued success goes through AcceptQueueTurn. Direct native starts
            // (host events and isolated children) bind on turn/started.
            if (error.isEmpty() || !current->startingTurn) return;
            current->spec.cancel(projects_->DataDirectory());
            current->spec = {};
            StopNativeCommands(sessionId,*current);
            CloseReviewerRoute(sessionId,*current);
            current->startingTurn = false;
            if (!execution_->RejectSubmission(sessionId,thread,request)) return;
            QString rollback;
            if (!submission.isEmpty()) productSessions_->RejectPendingSubmission(sessionId,thread,submission,rollback);
            Failure(sessionId,error + rollback);
        });
}

void CodexAdapterModule::NativeTurnStarted(const QString& sessionId, const QString& threadId, const QString& turnId,
                                           const QString& clientTurnId) {
    auto it = sessions_.find(sessionId);
    if (it == sessions_.end() || it->threadId != threadId || sessionByThread_.value(threadId) != sessionId ||
        turnId.trimmed().isEmpty() || it->endedTurns.contains(turnId)) return;
    // Only the same submission can contradict an accepted native turn.
    // A delayed notification from another grant cannot invalidate the active one.
    if (!it->spec.submission.isEmpty() && clientTurnId != it->spec.submission) return;
    if (!it->startingTurn) {
        // RPC and notification can arrive in either order, even after completion.
        if (it->turnId == turnId) return;
        if (!it->spec.submission.isEmpty() && !ConfirmSpec(sessionId,*it,turnId)) {
            if (!it->turnId.isEmpty()) Interrupt(sessionId);
            return;
        }
        if (!it->turnId.isEmpty()) return;
    }
    it->previousTurnOutcome = {};
    it->origin = {};
    it->patchChanges.clear();
    if (it->startingTurn && it->bindingError.isEmpty() && ConfirmSpec(sessionId,*it,turnId)) {
        if (it->documents.start(it->output,turnId)) DiscardDraft(sessionId);
        if (!it->output.explanationOnly && !it->output.userRequest.isEmpty())
            it->origin = {threadId,turnId,it->output.userRequest};
    }
    it->startingTurn = false;
    it->interrupting = false;
    it->dynamicCalls.clear();
    it->commentary.clear();
    it->unsettledCalls.clear();
    it->planVersion = 0;
    it->turnId = turnId;
    const auto owner = ExecutionOwner(sessionId);
    const bool bound = it->bindingError.isEmpty();
    if (bound && it->nativeCommands && it->output.turnId == turnId)
        budgets_->NativeProcess(sessionId,threadId,turnId,{},true);
    execution_->Started(ProductSession(owner).projectId,owner,sessionId,threadId,turnId);
    if (bound) BindDirectTurn(sessionId,threadId,turnId);
    else Interrupt(sessionId);
    const auto live = sessions_.constFind(sessionId);
    if (live == sessions_.cend() || live->threadId != threadId || live->turnId != turnId) return;
    CodexChatEvent started{CodexChatEvent::TurnStarted,sessionId,threadId,turnId};
    // An accepted but unverifiable submission still owns the native turn.
    // Preserve its pending proof until a complete reconciliation can retry.
    if (live->bindingError.isEmpty()) started.clientTurnId = clientTurnId;
    Notify(std::move(started));
    BindDispatch(sessionId, turnId);
}

// Native history is the only acknowledgement available when the process
// stopped between queue/start and turn/started. Do not infer a claim from
// text, a page position, or the absence of an item in the pending queue.
bool CodexAdapterModule::ConfirmRestoredSubmissions(const QString& actor, Session& session,
        const QHash<QString,QString>& confirmed, const QJsonArray& history,
        const QString& running, QString& error) {
    const auto& thread = session.threadId;
    const auto owner = ProductSession(actor);
    const auto pending = productSessions_->PendingSubmissionIds(actor,thread);
    const auto* claims = dynamic_cast<const ISessionWorkClaims*>(productSessions_);
    auto* flow = dynamic_cast<ISessionWorkflow*>(collaboration_);
    auto invalid = [&] {
        if (error.isEmpty()) error = QStringLiteral("无法核对待提交任务与原生回合的身份，未恢复执行授权。");
        return false;
    };
    for (const auto& submission : pending) {
        const auto turn = confirmed.value(submission);
        if (turn.isEmpty()) continue;
        const auto task = productSessions_->PendingTaskIdentity(actor,thread,submission);
        const auto prior = productSessions_->TaskIdentity(actor,thread,turn);
        static const QRegularExpression key(QStringLiteral(R"(\A[0-9a-f]{64}\z)"));
        if (!claims || !flow || owner.id != actor || owner.threadId != thread ||
            !key.match(task).hasMatch() || (!prior.isEmpty() && prior != task)) return invalid();
        const auto work = claims->PendingSessionWork(actor,thread,submission);
        NativeSpecBinding spec{owner.projectId,actor,thread};
        if (!work.isEmpty()) {
            // The active slot cannot be replaced until both records agree
            // on the original request, revision and native submission.
            const auto original = work["userRequest"].toString();
            if ((turn == running && (CoordinatesProject(actor) || session.activeTicket)) ||
                productSessions_->CollaborationTurn(actor,turn).number ||
                !spec.reconcile(projects_->DataDirectory(),history,error) ||
                !spec.read(projects_->DataDirectory(),turn,error) || spec.submission != submission ||
                !spec.matches(original) || spec.revision != work["workflow"].toObject()["specRevision"].toInt(-1))
                return invalid();
        }
        QJsonObject binding;
        if (!flow->ConfirmSessionSubmission(owner.projectId,actor,thread,submission,turn,binding,error,turn == running) ||
            binding.isEmpty() != work.isEmpty()) return invalid();
        if (binding.isEmpty() || turn != running) continue;
        const auto original = binding["userRequest"].toString();
        const auto source = binding["sourceTurn"].toString();
        const auto progress = flow->SessionProgress(actor);
        if (source.isEmpty() ||
            binding["id"] != work["id"] || binding["number"] != work["number"] || !spec.matches(original) ||
            progress["completed"] != false || progress["specRevision"] != spec.revision)
            return invalid();
        // Restore only the managed workspace. Today's output directory or
        // shell settings cannot supply a new grant to this in-flight turn.
        session.spec = spec;
        session.sessionWork = {{"id",binding["id"]},{"number",binding["number"]}};
        session.activeTicket = binding["number"].toInteger();
        session.activeRevision = 1;
        session.isolatedWorkOrder = session.isolatedExecutor = true;
        session.output = {owner.projectId,{},turn};
        session.output.taskId = task;
        session.output.sourceTurn = source;
        session.output.userRequest = original;
        session.output.continuation = source != turn;
        session.output.readOnly = TaskIntent::decide(original).readOnly;
        if (WorkflowRules::verificationOnly(progress)) session.output.restrictToVerification();
    }
    return true;
}
