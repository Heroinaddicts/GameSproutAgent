#include "CodexAdapterModule.h"
#include "NativeApproval.h"

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#ifdef Q_OS_WIN
#include "../Shared/NativeCommandGrant.h"
#include <QWinEventNotifier>

// PowerShell's launcher may be waiting already or may still be initializing.
// Keep a single asynchronous grant attached to the authenticated native item.
class NativeCommandPublisher {
public:
    NativeCommandPublisher(DWORD kernel,const QString& thread,const QString& call)
        : name_(NativeCommandGrant::channel(kernel,thread,call)), ready_(NativeCommandGrant::readyEvent(name_)) {}
    ~NativeCommandPublisher() {
        if (recover_) *recover_ = true;
        notifier_.reset();
        if (pipe_ != INVALID_HANDLE_VALUE) CloseHandle(pipe_);
        if (ready_) CloseHandle(ready_);
    }
    bool arm(std::function<void()> publish) {
        if (!ready_) return false;
        notifier_ = std::make_unique<QWinEventNotifier>(ready_);
        QObject::connect(notifier_.get(),&QWinEventNotifier::activated,notifier_.get(),
            [this,publish=std::move(publish)] {
                notifier_->setEnabled(false);
                publish();
            });
        return notifier_->isEnabled();
    }
    void normalExit() { recover_.reset(); }
    bool send(DWORD kernel,const QString& helper,quint64 start,const QByteArray& bytes,
              QObject* owner,IToolRunModule* tools,DocumentOutput::Scratch target) {
        if (!kernel || !start || bytes.isEmpty() || bytes.size() > NativeCommandGrant::Capacity ||
            pipe_ != INVALID_HANDLE_VALUE) return false;
        const auto path = NativeCommandGrant::pipeName(name_);
        pipe_ = CreateFileW(reinterpret_cast<LPCWSTR>(path.utf16()),GENERIC_WRITE | FILE_READ_ATTRIBUTES,
                            0,nullptr,OPEN_EXISTING,SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS,nullptr);
        if (pipe_ == INVALID_HANDLE_VALUE) return false;
        ULONG peer = 0;
        DWORD mode = PIPE_NOWAIT, written = 0;
        if (!GetNamedPipeServerProcessId(pipe_,&peer) || NativeCommandGrant::parentId(peer) != kernel) return false;
        const auto handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,FALSE,peer);
        if (!handle) return false;
        const std::shared_ptr<void> process(handle,CloseHandle);
        if (!NativeCommandGrant::matchesImage(handle,helper,start) ||
            !SetNamedPipeHandleState(pipe_,&mode,nullptr,nullptr)) return false;

        // Job termination can be acknowledged before the helper drops its
        // lease. Watch the verified handle, not a PID that could be reused.
        // This one-shot watch outlives turn cleanup, but not plugin release.
        auto* exit = new QWinEventNotifier(handle,owner);
        if (!exit->isEnabled()) { delete exit; return false; }
        recover_ = std::make_shared<bool>(false);
        QObject::connect(exit,&QWinEventNotifier::activated,exit,
            [exit,process,recover=recover_,tools,target=std::move(target)] {
                exit->setEnabled(false);
                exit->deleteLater();
                if (*recover) tools->RecoverNativeScratch(target.directory,target.driveIdentity);
            });
        return WriteFile(pipe_,bytes.constData(),DWORD(bytes.size()),&written,nullptr) && written == DWORD(bytes.size());
    }
private:
    QString name_;
    HANDLE ready_ = nullptr, pipe_ = INVALID_HANDLE_VALUE;
    std::unique_ptr<QWinEventNotifier> notifier_;
    std::shared_ptr<bool> recover_;
};
#endif

namespace {
QByteArray itemKey(const QString& thread, const QString& turn, const QString& item) {
    return QJsonDocument(QJsonArray{thread, turn, item}).toJson(QJsonDocument::Compact);
}

QString boundedOutput(const QString& text) {
    constexpr qsizetype limit = 64 * 1024;
    if (text.size() <= limit) return text;
    return QStringLiteral("〔较早的终端输出已截断〕\n") + text.right(limit);
}
}

QByteArray CodexAdapterModule::NativeRpcKey(const QJsonValue& id) {
    return QJsonDocument(QJsonArray{id}).toJson(QJsonDocument::Compact);
}

bool CodexAdapterModule::NativeRequest(const QString& method, const QJsonValue& id, const QJsonObject& params) {
    if (method != "item/commandExecution/requestApproval" && method != "item/fileChange/requestApproval" &&
        method != "item/permissions/requestApproval") return false;
    const auto thread = params["threadId"].toString();
    const auto turn = params["turnId"].toString();
    const auto itemId = params["itemId"].toString();
    const auto sessionKey = sessionByThread_.value(thread);
    const auto session = sessions_.constFind(sessionKey);
    const auto child = children_.constFind(sessionKey);
    const bool isChild = child != children_.cend();
    const auto changes = session == sessions_.cend() ? QJsonArray{} : session->patchChanges.value(itemId);
    const auto offer = NativeApproval::describe(method, params, changes);
    if (!ready_ || session == sessions_.cend() || thread.isEmpty() || turn.isEmpty() || itemId.isEmpty() ||
        session->threadId != thread || session->turnId != turn || session->interrupting || offer.action.isEmpty() ||
        !CanUseTerminal(sessionKey,*session) || (isChild && child->stopping)) {
        Write({{"id",id},{"result",offer.reply("cancel")}});
        return true;
    }

    const auto owner = isChild ? child->task.sessionId : sessionKey;
    const auto reported = params["cwd"].toString(session->roots.first());
    const auto logical = session->workspace.logical(reported,true);
    if (logical.isEmpty() && (session->workspace.mapped() || QDir::fromNativeSeparators(reported).startsWith("//"))) {
        Write({{"id",id},{"result",offer.reply("cancel")}});
        return true;
    }
    const NativeCommandItem item{owner,thread,turn,itemId,offer.action,logical.isEmpty() ? reported : logical,offer.kind};
    const auto key = NativeRpcKey(id);
    if (nativePrompts_.contains(key)) return true;
    nativePrompts_.insert(key, {thread,turn,{}});
    const auto generation = connectionGeneration_;
    const auto approval = params["approvalId"].toString(QString::number(generation) + ":rpc:" + QString::fromUtf8(key));
    if (isChild) ChildActivity(sessionKey,"waiting_approval",QStringLiteral("等待批准 ") + offer.action);
    const auto reply = [this,id,key,sessionKey,thread,turn,itemId,generation,offer,changes](const QString& decision) {
            if (!ready_ || generation != connectionGeneration_ || !nativePrompts_.remove(key)) return;
            const auto session = sessions_.constFind(sessionKey);
            const auto child = children_.constFind(sessionKey);
            const bool current = session != sessions_.cend() && session->threadId == thread && session->turnId == turn &&
                !session->interrupting && CanUseTerminal(sessionKey,*session) &&
                session->workspace.current(*projects_,ProductSession(ExecutionOwner(sessionKey))) &&
                (child == children_.cend() || !child->stopping) &&
                (offer.kind != "fileChange" || session->patchChanges.value(itemId) == changes);
            Write({{"id",id},{"result",offer.reply(decision == "accept" && !current ? QStringLiteral("cancel") : decision)}});
            ResumeDelegation(sessionKey,turn);
    };
    const auto promptId = approvals_->RequestNativeApproval(item,approval,offer.reason,
        [this,key,sessionKey,generation,reply](const QString& decision) {
            if (generation != connectionGeneration_ || !nativePrompts_.contains(key)) return;
            const auto live = sessions_.constFind(sessionKey);
            if (decision != "accept" || live == sessions_.cend() || !live->workspace.mapped()) return reply(decision);
            // A mapping may have been replaced while the user was deciding.
            workspaceChecks_.Post([expected=live->workspace,owner=ProductSession(ExecutionOwner(sessionKey))] {
                const auto checked = NativeWorkspace::check(expected.project,owner,true);
                return checked.error.isEmpty() && checked.roots == expected.roots &&
                       checked.driveIdentities == expected.driveIdentities;
            }, [reply](bool valid) { reply(valid ? QStringLiteral("accept") : QStringLiteral("cancel")); });
        });
    const auto pending = nativePrompts_.find(key);
    if (pending != nativePrompts_.end()) pending->id = promptId;
    return true;
}

void CodexAdapterModule::NativeFileEvent(const QString& sessionKey,const QString& thread,const QString& turn,
                                         const QJsonObject& raw,bool completed) {
    const auto id = raw["id"].toString();
    auto session = sessions_.find(sessionKey);
    if (id.isEmpty() || turn.isEmpty() || session == sessions_.end() || session->threadId != thread) return;
    const auto changes = raw["changes"].toArray();
    if (!completed) {
        if (session->turnId == turn) session->patchChanges.insert(id,changes);
        return;
    }
    if (session->turnId == turn) session->patchChanges.remove(id);
    const auto child = children_.constFind(sessionKey);
    const auto owner = child == children_.cend() ? sessionKey : child->task.sessionId;
    NativeCommandItem item{owner,thread,turn,id,NativeApproval::patchTargets(changes),session->roots.first(),"fileChange"};
    const auto status = raw["status"].toString();
    approvals_->ObserveNative(item, status == "declined" ? "denied" : status);
}

void CodexAdapterModule::NativeCommandEvent(const QString& sessionKey,const QString& thread,const QString& turn,
                                             const QJsonObject& raw,bool completed) {
    const auto id = raw["id"].toString();
    auto session = sessions_.find(sessionKey);
    if (session == sessions_.end() || session->threadId != thread || turn.isEmpty() || id.isEmpty()) return;
    const auto child = children_.constFind(sessionKey);
    const bool isChild = child != children_.cend();
    const auto owner = isChild ? child->task.sessionId : sessionKey;
    const auto key = itemKey(thread,turn,id);
    const auto cwd = raw["cwd"].toString();
    const auto logical = session->workspace.logical(cwd,true);
    const NativeCommandItem item{owner,thread,turn,id,raw["command"].toString(),logical.isEmpty() ? cwd : logical};
    const bool current = session->turnId == turn && sessionByThread_.value(thread) == sessionKey &&
                         !session->opening && !session->endedTurns.contains(turn);
    const auto process = raw["processId"].toString();
    const auto processNumber = process.toInt();
    const bool validProcess = processNumber > 0 && QString::number(processNumber) == process;
    if (!completed) {
        if (!current) return;
        if (session->dynamicCalls.contains(id) && !nativeItems_.contains(key)) return;
        session->dynamicCalls.insert(id);
        auto& capture = nativeItems_[key];
        capture.item = item;
        if (validProcess && (capture.processId.isEmpty() || capture.processId == process)) {
            capture.processId = process;
            if (session->nativeCommands && session->output.turnId == turn && !session->interrupting &&
                raw["status"] == "inProgress" && CanRunProjectCommands(sessionKey,*session)) {
                capture.scratch = session->output.scratch;
#ifdef Q_OS_WIN
                if (!capture.publisher) {
                    const auto kernel = DWORD(transport_->ProcessId());
                    capture.publisher = std::make_shared<NativeCommandPublisher>(kernel,thread,id);
                    const bool armed = capture.scratch.bound() && kernel && capture.publisher->arm(
                        [this,key,sessionKey,thread,turn,id,process,kernel,generation=connectionGeneration_] {
                            const auto live = sessions_.constFind(sessionKey);
                            const auto request = nativeItems_.constFind(key);
                            if (!ready_ || generation != connectionGeneration_ || !transport_ ||
                                kernel != transport_->ProcessId() || live == sessions_.cend() ||
                                live->threadId != thread || live->turnId != turn || !live->nativeCommands || live->opening ||
                                live->output.turnId != turn || sessionByThread_.value(thread) != sessionKey ||
                                request == nativeItems_.cend() || !request->publisher || request->processId != process ||
                                live->mode != AgentApprovalMode::FullAccess || !CanRunProjectCommands(sessionKey,*live)) return;
                            const auto owner = ProductSession(sessionKey);
                            if (owner.approvalMode != AgentApprovalMode::FullAccess || owner.threadId != thread ||
                                !live->workspace.current(*projects_,owner)) return;
                            const auto& target = request->scratch;
                            const auto bytes = QJsonDocument(QJsonArray{thread,turn,id,target.directory,target.driveIdentity,
                                                                        projects_->DataDirectory()})
                                                   .toJson(QJsonDocument::Compact);
                            if (!request->publisher->send(kernel,managedPowerShell_,live->nativeStart,bytes,
                                                          transport_.get(),tools_,target))
                                qWarning() << "Cannot authenticate native command host for this turn.";
                        });
                    if (!armed) {
                        StopNativeCommands(sessionKey,*session);
                        return;
                    }
                }
#endif
                budgets_->NativeProcess(sessionKey,thread,turn,process,true);
            } else StopNativeCommands(sessionKey,*session);
        } else if (session->nativeCommands) {
            // Missing or conflicting process identity cannot authorize write_stdin.
            StopNativeCommands(sessionKey,*session);
        }
        approvals_->ObserveNative(item,"running",capture.output);
        if (isChild) ChildActivity(sessionKey,"running",item.command);
        return;
    }
    const auto capture = nativeItems_.constFind(key);
    if (current && capture != nativeItems_.cend() && !capture->processId.isEmpty()) {
        if (capture->processId != process) {
            // An inconsistent completion must not drop the actual live handle.
            StopNativeCommands(sessionKey,*session);
            return;
        }
        if (session->nativeCommands) budgets_->NativeProcess(sessionKey,thread,turn,process,false);
    }
    const auto captured = nativeItems_.take(key);
    if (const auto* retired = retiredCommands_.object(key);
        retired && !session->opening && retired->processId == process) {
        const auto target = retired->scratch;
        retiredCommands_.remove(key);
        tools_->RecoverNativeScratch(target.directory,target.driveIdentity);
    }
    const auto aggregate = raw["aggregatedOutput"].toString();
    const QString output = aggregate.isEmpty() ? captured.output : boundedOutput(aggregate);
    const auto exit = raw["exitCode"];
    const auto code = exit.isDouble() ? std::optional<int>(exit.toInt()) : std::nullopt;
    // The job may release its lease after the terminate reply or even after
    // turn/completed discarded the capture. Never scan on history replay or
    // an ordinary PowerShell exit (including a nonzero command result).
    const bool abnormal = captured.terminated || (current && (session->interrupting || !code || *code < 0));
#ifdef Q_OS_WIN
    if (!abnormal && captured.publisher) captured.publisher->normalExit();
#endif
    if (validProcess && captured.scratch.bound() && !session->opening && abnormal)
        tools_->RecoverNativeScratch(captured.scratch.directory,captured.scratch.driveIdentity);
    auto status = raw["status"].toString();
    if (status == "declined") status = "denied";
    if (status == "completed" && code && *code != 0) status = "failed";
    if (status == "completed" && !code) status = "unknown";
    if (status != "completed" && status != "failed" && status != "denied") status = "unknown";
    if (captured.terminated && status == "failed") status = "cancelled";
    auto stop = nativeStops_.find(key);
    if (status == "failed" && stop != nativeStops_.end())
        *stop = {item,output,code,stop->scratch};
    else
        approvals_->ObserveNative(item,status,output,code);
    if (isChild && current) ChildActivity(sessionKey,"running",QStringLiteral("终端已返回 ") + item.command);
}

void CodexAdapterModule::NativeOutput(const QString& sessionKey,const QString& thread,const QString& turn,
                                     const QJsonObject& params) {
    if (sessionByThread_.value(thread) != sessionKey) return;
    const auto it = nativeItems_.find(itemKey(thread,turn,params["itemId"].toString()));
    if (it == nativeItems_.end()) return;
    it->output = boundedOutput(it->output + params["delta"].toString());
    const auto data = *it;
    approvals_->ObserveNative(data.item,"running",data.output);
}

void CodexAdapterModule::StopNativeCommands(const QString& actor, Session& session) {
    const auto thread = session.threadId;
    // While reopening a live turn the session cursor is not yet published.
    // Its previously verified output binding still identifies that turn.
    const auto turn = session.opening && session.nativeCommands ? session.output.turnId : session.turnId;
    if (thread.isEmpty()) return;
    if (session.nativeCommands) {
        session.nativeCommands = false;
        budgets_->NativeProcess(actor,thread,turn,{},false);
    }
    if (turn.isEmpty()) return;
    // UnifiedExec gives the process handle on item/started. Terminate only
    // outstanding handles from this turn before admitting the next one.
    // A thread-wide clean or late list by item id could affect another turn.
    for (auto it = nativeItems_.begin(); it != nativeItems_.end(); ++it) {
        if (it->item.threadId != thread || it->item.turnId != turn) continue;
        it->publisher.reset();
        if (!ready_ || sessionByThread_.value(thread) != actor || it->processId.isEmpty() ||
            it->terminated || nativeStops_.contains(it.key())) continue;
        nativeStops_.insert(it.key(),{{},{},{},it->scratch});
        Request("thread/backgroundTerminals/terminate",{{"threadId",thread},{"processId",it->processId}},
            [this,key=it.key(),target=it->scratch](const QJsonObject& response,const QString& error) {
                if (!error.isEmpty()) qWarning().noquote() << "Cannot stop native terminal:" << error;
                // turn/interrupt may have already removed the process. In that
                // case terminated is false but its scratch can be abandoned.
                if (target.bound()) tools_->RecoverNativeScratch(target.directory,target.driveIdentity);
                FinishNativeStop(key,response["terminated"] == true);
            },10000);
    }
}

void CodexAdapterModule::RecoverNativeTerminals() {
    QSet<QPair<QString,QString>> targets;
    for (auto& capture : nativeItems_) {
        capture.publisher.reset();
        if (capture.scratch.bound()) targets.insert({capture.scratch.directory,capture.scratch.driveIdentity});
    }
    for (const auto& stop : std::as_const(nativeStops_))
        if (stop.scratch.bound()) targets.insert({stop.scratch.directory,stop.scratch.driveIdentity});
    for (const auto& key : retiredCommands_.keys()) {
        const auto& target = retiredCommands_.object(key)->scratch;
        targets.insert({target.directory,target.driveIdentity});
    }
    retiredCommands_.clear();
    for (const auto& [directory,identity] : std::as_const(targets))
        tools_->RecoverNativeScratch(directory,identity);
}

void CodexAdapterModule::FinishNativeStop(const QByteArray& key,bool terminated) {
    // Codex can report the process exit before or after replying to terminate.
    const auto stop = nativeStops_.take(key);
    if (!stop.failedItem.itemId.isEmpty()) {
        approvals_->ObserveNative(stop.failedItem,terminated ? "cancelled" : "failed",stop.output,stop.code);
    } else if (auto it = nativeItems_.find(key); it != nativeItems_.end()) {
        it->terminated = terminated;
    }
}

void CodexAdapterModule::ForgetNativeTurn(const QString& thread,const QString& turn) {
    for (auto it = nativeItems_.begin(); it != nativeItems_.end();) {
        if (it->item.threadId != thread || it->item.turnId != turn) { ++it; continue; }
        if (it->scratch.bound() && !it->processId.isEmpty())
            retiredCommands_.insert(it.key(),new RetiredCommand{it->processId,it->scratch});
        it = nativeItems_.erase(it);
    }
    for (auto it = nativePrompts_.begin(); it != nativePrompts_.end();) {
        if (it->thread == thread && it->turn == turn) it = nativePrompts_.erase(it);
        else ++it;
    }
}
