#include "SessionModule.h"
#include "AgentStateFile.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDebug>
#include <QJsonArray>
#include <QTimer>
#include <algorithm>

namespace {
QString hashPrompt(const QString& text) {
    return QString::fromLatin1(QCryptographicHash::hash(text.toUtf8(), QCryptographicHash::Sha256).toHex());
}
QList<qint64> ticketNumbers(const QString& name, bool multiple) {
    QStringList flags;
    for (const auto& arg : QCoreApplication::arguments())
        if (arg.startsWith(name)) flags.append(arg);
    if (flags.isEmpty()) return {};
    if (flags.size() != 1 || !flags.first().startsWith(name + '=')) {
        qWarning().noquote() << QStringLiteral("忽略无效或重复的 %1=<正整数工单号>").arg(name);
        return {};
    }
    const auto values = flags.first().mid(name.size()+1).split(',');
    if (!multiple && values.size() != 1) {
        qWarning().noquote() << name << "只接受一个工单号";
        return {};
    }
    QList<qint64> numbers;
    for (const auto& value : values) {
        bool ok = false;
        const auto number = value.toLongLong(&ok);
        if (!ok || number <= 0 || QString::number(number) != value) {
            qWarning().noquote() << name << "忽略无效工单号" << value;
            continue;
        }
        if (!numbers.contains(number)) numbers.append(number);
    }
    return numbers;
}
qint64 ticketArgument(const QString& name) {
    return ticketNumbers(name, false).value(0);
}
}

SessionModule::GuardianGrant SessionModule::EligibleGuardianGrant(qint64 number) const {
    if (number <= 0) return {};
    for (const auto& project : projects_->Projects()) {
        const auto main = MainSessionId(project.id);
        for (const auto& r : collaboration_->Requests(project.id, main)) {
            if (r.number != number || r.requesterId != main) continue;
            const auto owner = sessions_.value(r.responderId);
            if (owner.projectId == project.id && owner.parentSessionId == main && owner.approvalMode == AgentApprovalMode::Ask &&
                (r.status == "open" || r.status == "accepted" || r.status == "returned" || r.status == "delivered"))
                return {number, project.id, owner.id};
        }
    }
    return {};
}

void SessionModule::ReadGuardianGrant() {
    const auto saved = guardianGrant_;
    // Persisted explicit consent is bound to the original recipient. A historic turn's
    // effective policy only describes that turn and cannot authorize another one.
    if (saved != EligibleGuardianGrant(saved.number)) guardianGrant_ = {};
    const auto requested = ticketArgument(QStringLiteral("--review-with-guardian"));
    if (requested) {
        const auto eligible = EligibleGuardianGrant(requested);
        if (eligible.number) guardianGrant_ = eligible;
        else qWarning().noquote() << QStringLiteral("忽略 #%1 的自动审查授权：未找到符合条件的 Ask 工单").arg(requested);
    }
    if (saved != guardianGrant_) {
        QString error;
        if (!Save(error)) {
            guardianGrant_ = {};
            qWarning().noquote() << "Cannot persist collaboration review grant:" << error;
            return;
        }
    }
    if (!guardianGrant_.number) return;
    auto job = dispatches_.find(guardianGrant_.number);
    if (job != dispatches_.end() && IsGuardianDispatch(*job) && !job->guardianApplied &&
        !job->guardianRecoveryUsed && !job->work.turnId.isEmpty() && job->userStoppedTurn != job->work.turnId) {
        recoveringAskTurn_ = job->work.turnId;
        if (job->work.phase == "blocked") {
            job->work.phase = "starting";
            job->work.detail = QStringLiteral("恢复原回合，核对已执行的工作");
        }
    }
    qInfo().noquote() << QStringLiteral("工单 #%1 保留执行方自动审查授权，至签收、撤回或修改审批模式结束").arg(guardianGrant_.number);
}

void SessionModule::ReadContinuation() {
    for (const auto number : ticketNumbers(QStringLiteral("--continue-collaboration"), true))
        ReadContinuation(number);
}

void SessionModule::ReadContinuation(qint64 number) {
    auto job = dispatches_.find(number);
    if (job != dispatches_.end() && job->work.kind == "execute") {
        const auto session = sessions_.value(job->owner);
        for (const auto& r : collaboration_->Requests(session.projectId, session.id)) {
            if (r.number != number || r.revision != job->work.revision || r.responderId != session.id ||
                session.parentSessionId != MainSessionId(session.projectId) || r.requesterId != session.parentSessionId ||
                (r.status != "accepted" && r.status != "returned")) continue;
            if (job->work.phase == "queued" && job->work.turnId.isEmpty()) {
                // The durable intent changes to starting *before* submitting a turn.
                if (!job->resumedFrom.isEmpty()) return; // The preceding resume is already queued.
                job->resumedFrom = QStringLiteral("queued");
                job->receiptOnly = true;
                job->work.detail = QStringLiteral("继续已排队工作");
                SaveDispatches();
            } else if (!session.threadId.isEmpty() && !job->continuedTurns.contains(job->work.turnId) &&
                       (!job->work.turnId.isEmpty() || job->work.phase == "starting")) {
                continuations_.insert(number, {number, r.revision, session.id, session.threadId, job->work.turnId});
                if (job->work.phase == "blocked") {
                    job->work.phase = "starting";
                    job->work.detail = QStringLiteral("核对原回合终态后接续");
                }
            } else break;
            qInfo().noquote() << QStringLiteral("本次启动核对 #%1 修订 %2 的原执行回合；空闲且有终态依据后仅接续一次")
                                     .arg(number).arg(r.revision);
            return;
        }
    }
    qInfo().noquote() << QStringLiteral("忽略 #%1 的升级接续：无匹配的待执行记录或该来源回合已接续").arg(number);
}

bool SessionModule::MatchesContinuation(const Dispatch& job) const {
    const auto grant = continuations_.constFind(job.work.number);
    return grant != continuations_.cend() && grant->revision == job.work.revision && grant->owner == job.owner &&
           grant->thread == sessions_.value(job.owner).threadId && job.work.kind == "execute" &&
           !job.continuedTurns.contains(job.work.turnId);
}

bool SessionModule::IsGuardianDispatch(const Dispatch& job) const {
    if (guardianGrant_.number <= 0 || job.work.number != guardianGrant_.number || job.owner != guardianGrant_.originalOwner ||
        job.work.kind != "execute" || sessions_.value(job.owner).approvalMode != AgentApprovalMode::Ask) return false;
    for (const auto& r : collaboration_->Requests(guardianGrant_.project, guardianGrant_.originalOwner)) {
        if (r.number == guardianGrant_.number)
            return r.responderId == guardianGrant_.originalOwner && r.requesterId == MainSessionId(guardianGrant_.project) &&
                   r.revision == job.work.revision && (r.status == "accepted" || r.status == "returned");
    }
    return false;
}

AgentApprovalMode SessionModule::DispatchMode(const AgentSession& session, qint64 number) const {
    const auto job = dispatches_.constFind(number);
    if (job != dispatches_.cend() && job->owner == session.id && IsGuardianDispatch(*job))
        return AgentApprovalMode::AutoReview;
    return session.approvalMode;
}

AgentCollaborationWork SessionModule::CollaborationTurn(const QString& owner, const QString& turnId) const {
    const auto known = lastDispatchTurn_.constFind(owner);
    if (turnId.isEmpty() || known == lastDispatchTurn_.cend() || known->turnId != turnId) return {};
    return {known->number, known->revision, known->kind, {}, known->turnId, {}};
}

QList<AgentCollaborationWork> SessionModule::CollaborationWork(const QString& owner) const {
    QList<AgentCollaborationWork> result;
    qint64 queuedTicket = 0;
    if (execution_) {
        const auto candidate = submitting_.value(owner,preparedDispatch_.value(owner));
        if (candidate) {
            for (const auto& slot : execution_->Work(sessions_.value(owner).projectId)) {
                if (slot.actor == owner && slot.owner == owner && slot.phase == "queued") {
                    queuedTicket = candidate;
                    break;
                }
            }
        }
    }
    for (const auto& job : dispatches_) {
        if (job.owner != owner) continue;
        auto work = job.work;
        if (!dispatchStorageError_.isEmpty()) {
            work.phase = "blocked";
            work.detail = dispatchStorageError_;
        } else if (work.number == queuedTicket && (work.phase == "starting" || work.phase == "queued")) {
            work.phase = "queued";
        } else if (openingDispatch_.value(owner) == work.number && work.phase == "queued") {
            work.phase = "starting";
        }
        result.append(work);
    }
    return result;
}

bool SessionModule::LoadDispatches(QString& error) {
    QJsonObject index;
    if (!AgentApp::StateFile::Load(dispatchPath_, index, error)) return false;
    if (index.isEmpty()) return true;
    if (index["version"].toInt() != 1 || !index["jobs"].isArray() ||
        (index.contains("turns") && !index["turns"].isArray())) return false;
    for (const auto value : index["turns"].toArray()) {
        const auto row = value.toObject();
        const auto owner = row["owner"].toString();
        AgentCollaborationWork identity{row["number"].toInteger(), row["revision"].toInt(), row["kind"].toString(),
                                        {}, row["turn"].toString(), {}};
        if (!sessions_.contains(owner) || lastDispatchTurn_.contains(owner) || identity.number <= 0 ||
            identity.revision < 1 || identity.turnId.isEmpty() ||
            (identity.kind != "execute" && identity.kind != "review")) {
            error = QStringLiteral("协作回合身份索引无效");
            return false;
        }
        lastDispatchTurn_.insert(owner, identity);
        // Earlier clients saved the turn identity without its terminal flag.
        // A serial project checks that turn's actual snapshot before starting new work.
        if (row["unfinished"].toBool(true)) unfinishedOwners_.insert(owner);
    }
    for (const auto value : index["jobs"].toArray()) {
        const auto row = value.toObject();
        Dispatch job;
        job.work = {row["number"].toInteger(), row["revision"].toInt(), row["kind"].toString(),
                    row["phase"].toString(), row["turn"].toString(), row["detail"].toString()};
        job.owner = row["owner"].toString();
        job.title = row["title"].toString();
        job.promptHash = row["promptHash"].toString();
        job.deliveryVersion = row["deliveryVersion"].toInt();
        job.readyMs = row["readyMs"].toInteger();
        job.receiptOnly = row["receiptOnly"].toBool();
        if (row["awaitingAdmission"].toBool() && job.work.phase == "starting" && job.work.turnId.isEmpty()) {
            job.work.phase = "queued";
            job.work.detail = job.title;
        }
        job.guardianApplied = row["guardianApplied"].toBool();
        job.guardianRecoveryUsed = row["guardianRecoveryUsed"].toBool();
        job.resumedFrom = row["resumedFrom"].toString();
        for (const auto source : row["continuedTurns"].toArray()) job.continuedTurns.append(source.toString());
        if (!job.resumedFrom.isEmpty() && job.resumedFrom != "queued" && !job.continuedTurns.contains(job.resumedFrom))
            job.continuedTurns.append(job.resumedFrom); // Previous journals stored only the latest source.
        job.userStoppedTurn = row["userStoppedTurn"].toString();
        job.closingTurn = row["closingTurn"].toString();
        if (job.work.number <= 0 || job.work.revision < 1 || !sessions_.contains(job.owner) ||
            dispatches_.contains(job.work.number) || (job.work.kind != "execute" && job.work.kind != "review") ||
            !QStringList{"starting","running","blocked","queued"}.contains(job.work.phase)) {
            error = QStringLiteral("协作派发索引含无效记录");
            return false;
        }
        dispatches_.insert(job.work.number, job);
        // Older journals already persisted running turn IDs on the active job.
        if (!index.contains("turns") && job.work.phase == "running" && !job.work.turnId.isEmpty()) {
            lastDispatchTurn_.insert(job.owner, job.work);
            unfinishedOwners_.insert(job.owner);
        }
    }
    return true;
}

bool SessionModule::SaveDispatches() {
    QJsonArray jobs;
    for (const auto& job : dispatches_) {
        const auto& w = job.work;
        jobs.append(QJsonObject{{"number",w.number},{"revision",w.revision},{"kind",w.kind},{"phase",w.phase},
            {"turn",w.turnId},{"detail",w.detail},{"owner",job.owner},{"title",job.title},{"promptHash",job.promptHash},
            {"deliveryVersion",job.deliveryVersion},{"readyMs",job.readyMs},{"receiptOnly",job.receiptOnly},
            {"guardianApplied",job.guardianApplied},{"guardianRecoveryUsed",job.guardianRecoveryUsed},{"resumedFrom",job.resumedFrom},
            {"continuedTurns",QJsonArray::fromStringList(job.continuedTurns)},{"userStoppedTurn",job.userStoppedTurn},
            {"closingTurn", job.closingTurn},{"awaitingAdmission",job.awaitingAdmission}});
    }
    QString error;
    QJsonArray turns;
    for (auto it = lastDispatchTurn_.cbegin(); it != lastDispatchTurn_.cend(); ++it) {
        const auto& w = it.value();
        turns.append(QJsonObject{{"owner",it.key()},{"turn",w.turnId},{"kind",w.kind},{"unfinished",unfinishedOwners_.contains(it.key())},
                                 {"number",w.number},{"revision",w.revision}});
    }
    if (AgentApp::StateFile::Save(dispatchPath_, {{"version",1},{"jobs",jobs},{"turns",turns}}, error)) return true;
    dispatchStorageError_ = QStringLiteral("无法保存协作调度记录：%1").arg(error);
    qCritical().noquote() << dispatchStorageError_;
    Notify({});
    return false;
}

QString SessionModule::DispatchMarker(const Dispatch& job) {
    const QString operation = job.work.kind == "review" ? QStringLiteral("验收 R%1").arg(job.deliveryVersion)
                                                        : QStringLiteral("执行");
    return QStringLiteral("【项目协作 #%1 · %2 · 修订 %3】%4")
        .arg(job.work.number).arg(operation).arg(job.work.revision)
        .arg(!job.resumedFrom.isEmpty() ? QStringLiteral("（接续）") :
             job.receiptOnly ? QStringLiteral("（核对回执）") : QString{});
}

QString SessionModule::DispatchPrompt(const Dispatch& job) {
    const bool review = job.work.kind == "review";
    QString prompt = DispatchMarker(job) + QStringLiteral("\n这是桌面端从本项目主会话派发的协作回合。请先用 collaboration_inbox(number=%1) "
        "核对身份、最新状态、验收条件和历史。只处理本单，在配置的职责目录和审批权限内操作，保留已有未提交修改。\n")
        .arg(job.work.number);
    if (!job.resumedFrom.isEmpty())
        prompt += QStringLiteral("正在接续上一轮工作，原调度位置为 %1。先核对上一轮的命令、已有文件差异和验证记录，"
            "在已有成果上直接完成仍缺少的实现、测试与交付。保留已有修改；运行过的有副作用操作不得盲目重做。\n").arg(job.resumedFrom);
    else if (job.guardianRecoveryUsed)
        prompt += QStringLiteral("原回合已停止。本次是该工单的一次接续。先检查原回合的命令、实际输出、现有文件差异及未结束进程；"
            "复用已有结果，只完成仍缺少的测试和交付。若原命令明确被拒绝，请报告阻塞，不要重复该命令。\n");
    else if (job.receiptOnly)
        prompt += QStringLiteral("上轮已结束但工单尚无回执。先检查上轮实际成果与验证记录，避免重复修改；若确有阻塞，说明原因。\n");
    if (review)
        prompt += QStringLiteral("你是项目主会话，负责验收对方交付的 R%1。用 collaboration_inbox 的 delivery_version "
            "读取版本清单和快照，核查实际修改、构建或测试证据；有必要时自行运行验证。结合已有相关工单协调联调，避免重复建单。"
            "符合本单验收条件时调用 collaboration_request(action=sign, number=%2, revision=最新修订号)；"
            "存在已确认的具体缺陷时用 return 和可操作的 note 退回。不要以文字代替验收回执，不要在没有证据时签收。")
            .arg(job.deliveryVersion).arg(job.work.number);
    else
        prompt += QStringLiteral("本单已由宿主接单。请立即在本会话执行属于本职责的具体工作并验证结果；修改前检查现有改动。"
            "有明确实现目标时，定位直接相关文件、接口契约和验证入口后即做第一处最小改动并验证。后续每次读取都应解决一个会影响实现或验证的具体问题。"
            "已指派给其他会话的部分使用现有工单对接，避免重复全仓扫描。"
            "其他职责会话负责的部分请引用已有工单及其状态，由项目主会话联调，不得替其他会话写入或编造验证。"
            "实际完成后调用 collaboration_request(action=deliver, number=%1, revision=最新修订号, note=实际改动/证据/遗留项)。"
            "有文件改动时给出 paths 并用 path_base=project 提交准确的项目相对路径。收到工具成功回执后再结束。"
            "若无法取得权限或执行失败，留下实际错误，不要把未完成工作标作交付。").arg(job.work.number);
    return prompt;
}

void SessionModule::ScheduleDispatch() {
    if (!dispatchContext_ || dispatchScheduled_ || !dispatchStorageError_.isEmpty()) return;
    dispatchScheduled_ = true;
    QTimer::singleShot(0, dispatchContext_, [this] {
        dispatchScheduled_ = false;
        PumpDispatch();
    });
}

void SessionModule::Block(Dispatch& job, const QString& reason) {
    job.work.phase = "blocked";
    job.work.detail = reason;
}

QString SessionModule::ActiveDispatchDetail(const Dispatch& job) {
    if (!job.resumedFrom.isEmpty() || job.guardianRecoveryUsed) return QStringLiteral("接续 · %1").arg(job.title);
    if (job.receiptOnly) return QStringLiteral("核对回执 · %1").arg(job.title);
    return job.title;
}

void SessionModule::PumpDispatch() {
    QSet<qint64> live;
    QSet<QString> changed;
    QHash<QString, QString> withdrawnTurns;
    for (const auto& project : projects_->Projects()) {
        const auto main = MainSessionId(project.id);
        for (auto request : collaboration_->Requests(project.id, main)) {
            if (request.requesterId != main || sessions_.value(request.responderId).parentSessionId != main) continue;
            if (request.number == guardianGrant_.number && project.id == guardianGrant_.project && request.responderId == guardianGrant_.originalOwner &&
                (request.status == "signed" || request.status == "withdrawn")) {
                guardianGrant_ = {};
                recoveringAskTurn_.clear();
                QString error;
                if (!Save(error)) qWarning().noquote() << "Cannot clear finished review grant:" << error;
            }
            if (request.status == "withdrawn") {
                const auto prior = dispatches_.constFind(request.number);
                if (prior != dispatches_.cend() && prior->work.phase == "running")
                    withdrawnTurns.insert(prior->owner, prior->work.turnId);
                if (prior != dispatches_.cend() && prior->work.phase == "starting" && submitting_.value(prior->owner) == request.number) {
                    const auto owner = prior->owner;
                    if (!execution_ || !execution_->CancelQueued(owner)) stopPendingTurns_.insert(owner);
                }
                continue;
            }
            if (request.status == "signed") continue;
            live.insert(request.number);
            auto existing = dispatches_.find(request.number);
            if (existing != dispatches_.end() && existing->work.revision == request.revision) continue;

            QString error;
            if (request.status == "open") {
                CollaborationRequest accepted;
                const auto operation = QStringLiteral("scheduler:accept:%1:%2").arg(request.number).arg(request.revision);
                if (collaboration_->Apply(project.id, request.responderId, request.number, request.revision, "accept",
                                          {}, {}, operation, accepted, error)) request = accepted;
            }
            const bool review = request.status == "delivered";
            Dispatch job;
            job.owner = review ? main : request.responderId;
            job.title = request.title;
            job.work = {request.number, request.revision, review ? "review" : "execute", "queued", {}, request.title};
            job.readyMs = request.history.last().createdMs;
            job.deliveryVersion = request.deliveryVersion;
            if (!error.isEmpty()) Block(job, error);
            if (existing != dispatches_.end()) changed.insert(existing->owner);
            dispatches_.insert(request.number, job);
            changed.insert(job.owner);
        }
    }
    for (auto it = dispatches_.begin(); it != dispatches_.end();) {
        if (live.contains(it.key())) { ++it; continue; }
        const auto owner = it->owner;
        if (execution_ && (preparedDispatch_.value(owner) == it.key() ||
            (it->awaitingAdmission && submitting_.value(owner) == it.key()))) execution_->CancelQueued(owner);
        if (preparedDispatch_.value(owner) == it.key()) preparedDispatch_.remove(owner);
        changed.insert(it->owner);
        it = dispatches_.erase(it);
    }
    for (auto it = withdrawnTurns.cbegin(); it != withdrawnTurns.cend(); ++it) {
        const auto state = states_.constFind(it.key());
        if (state == states_.cend() || state->turnId != it.value() || !state->chat.canInterrupt) continue;
        QString error;
        if (!InterruptTurn(it.key(), error, false)) qWarning().noquote() << error;
    }
    if (!changed.isEmpty()) {
        const bool saved = SaveDispatches();
        for (const auto& owner : changed) Notify(owner);
        if (!saved) return;
    }

    // Resume an already submitted turn before taking newer work. Within each lane use
    // the time its current revision became eligible, including a returned delivery.
    QMap<QString, qint64> heads;
    for (const auto& job : dispatches_) {
        if (job.work.phase == "blocked") continue;
        const auto prior = dispatches_.constFind(heads.value(job.owner));
        const bool active = job.work.phase != "queued";
        if (prior == dispatches_.cend() || (active && prior->work.phase == "queued") ||
            (active == (prior->work.phase != "queued") && job.readyMs < prior->readyMs))
            heads.insert(job.owner, job.work.number);
    }
    QList<qint64> ready;
    QSet<QString> occupied, serialProjects, readyProjects;
    for (const auto& project : projects_->Projects())
        if (projects_->CollaborationMode(project.id) == ProjectCollaborationMode::Serial) serialProjects.insert(project.id);
    for (auto it = heads.cbegin(); it != heads.cend() && dispatchStorageError_.isEmpty(); ++it) {
        const auto number = it.value();
        if (dispatches_[number].work.phase == "queued") {
            ready.append(number);
            readyProjects.insert(sessions_.value(it.key()).projectId);
        }
        else {
            occupied.insert(sessions_.value(it.key()).projectId);
            AdvanceQueue(it.key(), number); // Reconcile all outstanding turns, even after switching to serial.
        }
    }
    if (ready.isEmpty()) return;
    for (const auto& owner : openingDispatch_.keys()) occupied.insert(sessions_.value(owner).projectId);
    for (const auto& owner : submitting_.keys()) occupied.insert(sessions_.value(owner).projectId);
    // A successful deliver/sign may move or remove a job before its model turn ends.
    // Other sessions can start only after that exact turn has actually settled.
    const auto tails = unfinishedOwners_.values();
    for (const auto& owner : tails) {
        const auto session = sessions_.value(owner);
        occupied.insert(session.projectId);
        const auto state = states_.constFind(owner);
        if (serialProjects.contains(session.projectId) && readyProjects.contains(session.projectId) &&
            !tailRestoreAttempted_.contains(owner) && !reconnectPending_.contains(owner) &&
            (state == states_.cend() || (!state->opened && !state->opening))) {
            tailRestoreAttempted_.insert(owner);
            Open(session);
            const auto after = states_.constFind(owner);
            if (after != states_.cend() && !after->opened && !after->opening) RetryTailRestore(owner);
        }
    }
    std::sort(ready.begin(), ready.end(), [this](qint64 left, qint64 right) {
        const auto l = dispatches_.constFind(left)->readyMs, r = dispatches_.constFind(right)->readyMs;
        return l == r ? left < right : l < r;
    });
    for (const auto number : ready) {
        if (!dispatchStorageError_.isEmpty()) return;
        const auto owner = dispatches_[number].owner;
        const auto project = sessions_.value(owner).projectId;
        // The native transport admits manual, automatic and child turns through the same project FIFO.
        if (!adapter_->UsesProjectExecution() && serialProjects.contains(project) && occupied.contains(project)) continue;
        if (AdvanceQueue(owner, number)) occupied.insert(project);
    }
}

bool SessionModule::AdvanceQueue(const QString& owner, qint64 number) {
    auto& state = states_[owner];
    auto& job = dispatches_[number];
    if (state.opening || state.chat.busy || reconnectPending_.contains(owner)) return false;
    if (!state.opened) {
        if (tailRetryForTurn_.contains(owner)) return false;
        if (job.work.phase == "queued") PrepareExecution(sessions_.value(owner),number);
        openingDispatch_[owner] = number;
        Open(sessions_.value(owner), number);
        // Directory validation can fail before the adapter receives an open request.
        if (openingDispatch_.contains(owner) && !state.opening && !state.opened) {
            openingDispatch_.remove(owner);
            if (execution_) execution_->Release(owner,{});
            Block(job, state.chat.error);
            SaveDispatches();
            Notify(owner);
            ScheduleDispatch();
        }
        return true;
    }
    if (job.work.phase != "queued") return false;
    job.work.phase = "starting";
    job.awaitingAdmission = adapter_->UsesProjectExecution();
    job.work.turnId.clear();
    job.guardianApplied = IsGuardianDispatch(job);
    job.work.detail = ActiveDispatchDetail(job);
    const auto prompt = DispatchPrompt(job);
    job.promptHash = hashPrompt(prompt);
    if (!SaveDispatches()) { Notify(owner); return false; }
    submitting_[owner] = number;
    preparedDispatch_.remove(owner);
    QString error;
    if (!SendText(owner, prompt, error, number)) {
        submitting_.remove(owner);
        Block(job, error);
        SaveDispatches();
        Notify(owner);
        ScheduleDispatch();
    }
    return true;
}

bool SessionModule::RecordProjectTurnSubmission(const QString& owner,const QString& text) {
    const auto number = submitting_.value(owner);
    if (!number) return true;
    auto job = dispatches_.find(number);
    if (job == dispatches_.end() || job->owner != owner || job->work.phase != "starting" ||
        !job->awaitingAdmission || job->promptHash != hashPrompt(text)) return false;
    job->awaitingAdmission = false;
    return SaveDispatches();
}

void SessionModule::RetryDispatchConnection(const QString& owner) {
    if (reconnectPending_.contains(owner)) return;
    const int delay = nextReconnectDelay_.value(owner,500);
    nextReconnectDelay_[owner] = std::min(30000, 2 * delay);
    reconnectPending_.insert(owner);
    QTimer::singleShot(delay,dispatchContext_,[this,owner] {
        if (reconnectPending_.remove(owner)) ScheduleDispatch();
    });
}

void SessionModule::RetryTailRestore(const QString& owner) {
    if (!dispatchContext_ || !unfinishedOwners_.contains(owner)) return;
    const auto turn = lastDispatchTurn_.value(owner).turnId;
    if (turn.isEmpty() || tailRetryForTurn_.value(owner) == turn) return;
    const int delay = tailRetryDelayMs_.value(owner, 250);
    tailRetryDelayMs_[owner] = std::min(30000, 2 * delay);
    tailRetryForTurn_[owner] = turn;
    tailRestoreAttempted_.insert(owner);
    QTimer::singleShot(delay, dispatchContext_, [this,owner,turn] {
        if (tailRetryForTurn_.value(owner) != turn) return;
        tailRetryForTurn_.remove(owner);
        if (!unfinishedOwners_.contains(owner) || lastDispatchTurn_.value(owner).turnId != turn) return;
        tailRestoreAttempted_.remove(owner);
        ScheduleDispatch();
    });
}

void SessionModule::FinishDispatch(Dispatch& job, const QString& status, const QString& error) {
    const auto& turn = job.work.turnId;
    const bool closedWithApp = status == "interrupted" && !turn.isEmpty() && job.closingTurn == turn &&
                               job.userStoppedTurn != turn && !job.continuedTurns.contains(turn);
    job.closingTurn.clear();
    const bool requested = (status == "completed" || status == "interrupted" || status == "failed") &&
                           MatchesContinuation(job) && !turn.isEmpty() && turn == continuations_.value(job.work.number).turn;
    if (closedWithApp || requested) {
        job.resumedFrom = job.work.turnId;
        job.continuedTurns.append(job.work.turnId);
        continuations_.remove(job.work.number);
        job.receiptOnly = true;
        job.work.phase = "queued";
        job.work.turnId.clear();
        job.work.detail = QStringLiteral("已核对原回合终态，接续未完成工作");
    } else if (!job.work.turnId.isEmpty() && job.work.turnId == job.userStoppedTurn) {
        Block(job, QStringLiteral("用户已停止 · %1").arg(job.title));
    } else if ((status == "interrupted" || status == "failed") && IsGuardianDispatch(job) &&
        !job.guardianApplied && !job.guardianRecoveryUsed && !recoveringAskTurn_.isEmpty() &&
        job.work.turnId == recoveringAskTurn_) {
        recoveringAskTurn_.clear();
        job.guardianRecoveryUsed = true;
        job.receiptOnly = true;
        job.work.phase = "queued";
        job.work.turnId.clear();
        job.work.detail = QStringLiteral("原回合已结束，核对既有结果后继续");
    } else if (status == "completed" && !job.receiptOnly) {
        // An explicit tool response may have changed the request before turn/completed.
        // PumpDispatch reconciles that revision before this bounded follow-up can run.
        job.receiptOnly = true;
        job.work.phase = "queued";
        job.work.turnId.clear();
        job.work.detail = QStringLiteral("等待核对上轮协作回执");
    } else {
        Block(job, !error.isEmpty() ? error : status == "completed"
            ? QStringLiteral("回合结束但尚无交付或验收回执，详见会话")
            : QStringLiteral("协作回合已中断或失败，详见会话"));
    }
}

void SessionModule::DispatchEvent(const CodexChatEvent& event) {
    if (!dispatchContext_ || !dispatchStorageError_.isEmpty()) return;
    if (event.kind == CodexChatEvent::AssistantMessage || event.kind == CodexChatEvent::UserMessage) return;
    const auto& owner = event.sessionId;
    const qint64 pending = submitting_.value(owner);
    const qint64 opening = openingDispatch_.value(owner);
    if (event.kind == CodexChatEvent::Snapshot) {
        reconnectPending_.remove(owner);
        nextReconnectDelay_.remove(owner);
    }
    if (event.kind == CodexChatEvent::TurnStarted && stopPendingTurns_.remove(owner)) {
        QString error;
        if (!InterruptTurn(owner, error, false)) qWarning().noquote() << error;
    }
    bool changed = false;
    if (unfinishedOwners_.contains(owner)) {
        const auto original = lastDispatchTurn_.value(owner).turnId;
        const bool terminal = event.kind == CodexChatEvent::TurnFinished ||
                              (event.kind == CodexChatEvent::Failure && event.lastTurnStatus == "failed");
        const bool lastEnded = event.lastTurnId == original &&
                               (event.lastTurnStatus == "completed" || event.lastTurnStatus == "interrupted" ||
                                event.lastTurnStatus == "failed");
        const bool restored = event.kind == CodexChatEvent::Snapshot && event.turnId != original &&
                              (lastEnded || states_[owner].restoredTurnResults.contains(original));
        if ((terminal && original == event.turnId) || restored) {
            unfinishedOwners_.remove(owner);
            tailRestoreAttempted_.remove(owner);
            tailRetryDelayMs_.remove(owner);
            tailRetryForTurn_.remove(owner);
            changed = true;
        } else if (event.kind == CodexChatEvent::Failure && event.needsReopen) {
            RetryTailRestore(owner);
        } else if (event.kind == CodexChatEvent::Snapshot && event.turnId == original) {
            tailRetryDelayMs_.remove(owner);
            tailRetryForTurn_.remove(owner);
        }
    }
    for (auto& job : dispatches_) {
        auto& w = job.work;
        if (job.owner != owner || w.phase == "blocked") continue;
        if (event.kind == CodexChatEvent::Snapshot && (w.phase == "starting" || w.phase == "running")) {
            // thread/resume gives the authoritative user items. In the short interval
            // before turn/started was journaled, recover the turn from our own envelope.
            if (w.turnId.isEmpty()) {
                const auto expected = job.promptHash.isEmpty() ? hashPrompt(DispatchPrompt(job)) : job.promptHash;
                for (const auto& item : event.history) {
                    if (item.role == "user" && item.id.contains('/') && hashPrompt(item.text) == expected)
                        w.turnId = item.id.section('/', 0, 0);
                }
                if (IsGuardianDispatch(job) && !job.guardianApplied && !job.guardianRecoveryUsed)
                    recoveringAskTurn_ = w.turnId;
                if (MatchesContinuation(job) && continuations_[w.number].turn.isEmpty())
                    continuations_[w.number].turn = w.turnId;
            }
            if (w.turnId.isEmpty()) {
                Block(job, QStringLiteral("重启后未找到已派发回合的回执，已暂停以避免重复执行"));
            } else if (w.turnId == event.turnId) {
                job.closingTurn.clear(); // The transport retained the original turn; it still owns its side effects.
                w.phase = "running";
                w.detail = ActiveDispatchDetail(job);
                lastDispatchTurn_.insert(owner, w);
                unfinishedOwners_.insert(owner);
            } else if (w.turnId == event.lastTurnId) {
                FinishDispatch(job, event.lastTurnStatus, event.lastTurnError);
            } else {
                const auto& history = states_[owner].restoredTurnResults;
                const auto prior = history.constFind(w.turnId);
                if (prior != history.cend()) FinishDispatch(job, prior->status, prior->error);
                else Block(job, QStringLiteral("未取得原协作回合的终态，等待核对已有成果"));
            }
            changed = true;
        } else if (event.kind == CodexChatEvent::QueueCancelled && pending == w.number && w.phase == "starting") {
            Block(job, QStringLiteral("工单排队已取消，未启动回合"));
            changed = true;
        } else if (event.kind == CodexChatEvent::TurnStarted && pending == w.number && w.phase == "starting") {
            w.turnId = event.turnId;
            w.phase = "running";
            if (!w.turnId.isEmpty()) {
                lastDispatchTurn_.insert(owner, w);
                unfinishedOwners_.insert(owner);
            }
            changed = true;
        } else if (event.kind == CodexChatEvent::InterruptFailed && job.userStoppedTurn == event.turnId && !event.turnId.isEmpty()) {
            job.userStoppedTurn.clear();
            changed = true;
        } else if (event.kind == CodexChatEvent::TurnFinished && !w.turnId.isEmpty() && w.turnId == event.turnId) {
            FinishDispatch(job, event.text, {});
            changed = true;
        } else if (event.kind == CodexChatEvent::Failure &&
                   (opening == w.number || pending == w.number || (!w.turnId.isEmpty() && w.turnId == event.turnId))) {
            if (event.needsReopen && (event.lastTurnStatus == "disconnected" || nextReconnectDelay_.contains(owner))) {
                // Only unsubmitted work may return to the queue. Otherwise resume the same thread
                // and match the original turn or input, including the interval before turn/started.
                if (job.awaitingAdmission) {
                    job.awaitingAdmission = false;
                    w.phase = "queued";
                }
                w.detail = QStringLiteral("连接中断，等待恢复原会话：%1").arg(job.title);
                RetryDispatchConnection(owner);
            } else if (event.lastTurnStatus == "failed" && !w.turnId.isEmpty() && event.turnId == w.turnId)
                FinishDispatch(job, "failed", event.text);
            else Block(job, event.text);
            changed = true;
        }
    }
    if (event.kind == CodexChatEvent::Snapshot || event.kind == CodexChatEvent::Failure)
        openingDispatch_.remove(owner);
    if (event.kind == CodexChatEvent::Failure) preparedDispatch_.remove(owner);
    if (event.kind == CodexChatEvent::TurnFinished || event.kind == CodexChatEvent::Failure ||
        event.kind == CodexChatEvent::QueueCancelled) {
        submitting_.remove(owner);
        stopPendingTurns_.remove(owner);
    }
    if (changed) SaveDispatches();
    ScheduleDispatch();
}
