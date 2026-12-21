#include "CodexAdapterModule.h"
#include "NativeHistory.h"
#include "AgentStateFile.h"
#include "../Shared/ProjectFileAccess.h"
#include <QDir>

#include <QCryptographicHash>
#include <QDebug>
#include <QJsonDocument>
#include <QTimer>
#include <QUuid>
#include <utility>

namespace {
// This nonce and digest protect the input between queue/add and queue/start.
// They never identify a turn. Only the server's queuedSubmissionId can do that.
QString messageKey(const QString& actor, const QString& thread, const QString& text, const QString& nonce) {
    const auto bytes = QJsonDocument(QJsonArray{actor,thread,text,nonce}).toJson(QJsonDocument::Compact);
    return nonce + '/' + QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());
}

QString verifiedText(const QString& actor, const QString& thread, const QJsonObject& row) {
    const auto client = row["clientUserMessageId"].toString();
    const auto nonce = client.section('/',0,0);
    const auto input = row["input"].toArray();
    const auto metadata = row["responsesapiClientMetadata"];
    if (row["id"].toString().trimmed().isEmpty() || QUuid(nonce).isNull() || input.size() != 1 ||
        (!metadata.isUndefined() && !metadata.isNull())) return {};
    auto message = input.first().toObject();
    if (message.value("text_elements") == QJsonArray{}) message.remove("text_elements");
    if (message.size() != 2 || message.value("type") != "text") return {};
    const auto text = message.value("text").toString();
    return client == messageKey(actor,thread,text,nonce) ? text : QString{};
}
}

// A positive queue observation survives a failed resume and a process restart.
// Only a verified resume followed by successful queue reconciliation clears it.
bool CodexAdapterModule::QueueEvidenceFor(const QString& actor, const QString& thread,
                                           QueueEvidence action, const QString& id) {
    const auto key = qMakePair(actor,thread);
    if (action == QueueEvidence::Record) seenQueues_.insert(key);
    if (action == QueueEvidence::CheckAbsent && seenQueues_.contains(key)) return false;
    const auto project = ProductSession(actor).projectId;
    const auto root = projects_->DataDirectory();
    if (project.isEmpty() || actor.isEmpty() || thread.isEmpty() || !QDir::isAbsolutePath(root)) return false;
    const QDir dir(QDir(root).filePath("native-queue-evidence"));
    if (ProjectFileAccess::isLink(QFileInfo(dir.path())) ||
        (action == QueueEvidence::Record && !dir.mkpath(".")) ||
        (QFileInfo::exists(dir.path()) && (!dir.exists() || !dir.isReadable()))) return false;
    const auto bytes = QJsonDocument(QJsonArray{project,actor,thread}).toJson(QJsonDocument::Compact);
    const auto file = dir.filePath(QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex()) + ".json");
    const QFileInfo info(file);
    if (ProjectFileAccess::isLink(info) || (info.exists() && !info.isFile())) return false;
    if (action == QueueEvidence::CheckAbsent) return !info.exists();
    if (action == QueueEvidence::Clear) {
        if (info.exists() && !QFile::remove(file)) return false;
        seenQueues_.remove(key);
        return true;
    }
    QString error;
    return !id.isEmpty() && id.size() <= 512 &&
        AgentApp::StateFile::Save(file,{{"project",project},{"actor",actor},{"thread",thread},{"submission",id}},error);
}

void CodexAdapterModule::ReadNativeQueue(const QString& actor, const QString& thread, Reply reply, RpcReply unavailable) {
    // The managed add operation admits one pending input per thread. Reject a
    // second page or a foreign queue before adding anything to an auto-draining server.
    RequestRpc("thread/queue/list",{{"threadId",thread},{"limit",2}},
        [actor,thread,reply=std::move(reply),unavailable=std::move(unavailable)](const QJsonObject& response) {
            if (response.contains("error")) {
                if (unavailable) return unavailable(response);
                const auto error = response["error"].toObject()["message"].toString();
                return reply({},error.isEmpty() ? QStringLiteral("无法读取原生待发队列。") : error);
            }
            const auto result = response["result"].toObject();
            const auto data = result["data"].toArray();
            if (result["manualStart"] != true || !result["data"].isArray() || data.size() > 1 ||
                (!result["nextCursor"].isUndefined() && !result["nextCursor"].isNull()) ||
                (!data.isEmpty() && verifiedText(actor,thread,data.first().toObject()).isEmpty())) {
                reply({},QStringLiteral("原生队列未确认显式启动或存在多条待核输入，已停止提交。"));
                return;
            }
            reply(data.isEmpty() ? QJsonObject{} : data.first().toObject(),{});
        },30000);
}

void CodexAdapterModule::DeleteNativeInput(const QString& thread, const QString& id, std::function<void(QString)> done) {
    RequestRpc("thread/queue/delete",{{"threadId",thread},{"queuedSubmissionId",id}},
        [done=std::move(done)](const QJsonObject& response) {
            QString error;
            if (response.contains("error") || response.value("result").toObject()["deleted"] != true) {
                error = response.value("error").toObject().value("message").toString().trimmed();
                if (error.isEmpty()) error = QStringLiteral("原生队列未确认撤销待发输入，需重新核对。");
            }
            if (done) done(error);
            else if (!error.isEmpty()) qWarning().noquote() << error;
        },30000);
}

void CodexAdapterModule::ReconcileNativeQueue(const QString& actor, const QString& thread,
                                              std::function<void(QString)> done, std::optional<QSet<QString>> observed) {
    ReadNativeQueue(actor,thread,[this,actor,thread,done=std::move(done),observed=std::move(observed)]
                    (const QJsonObject& row, const QString& error) {
        if (!error.isEmpty() || row.isEmpty()) { done(error); return; }
        const auto id = row["id"].toString();
        const bool pending = productSessions_->PendingSubmissionIds(actor,thread).contains(id);
        if ((pending && !observed) || (observed && observed->contains(id)) ||
            nativeQueue_.value(actor).client == row["clientUserMessageId"]) {
            done(QStringLiteral("原生待发输入的归属或授权尚未确认，未删除或提交。"));
            return;
        }
        // A lost connection revokes admission. The composer's unconfirmed
        // draft survives independently and must be sent by an explicit action.
        DeleteNativeInput(thread,id,[this,actor,thread,id,pending,done=std::move(done)](QString problem) {
            // Only the successful deletion of this exact, still unstarted
            // manual entry can revoke a prepared submission after reconnect.
            if (pending && problem.isEmpty()) {
                if (!productSessions_->RejectPendingSubmission(actor,thread,id,problem)) {
                    if (problem.isEmpty()) problem = QStringLiteral("无法撤销原生待发任务。");
                } else {
                    NativeSpecBinding spec{ProductSession(actor).projectId,actor,thread};
                    spec.submission = id;
                    spec.cancel(projects_->DataDirectory());
                }
            }
            done(problem);
        });
    });
}

void CodexAdapterModule::CancelNativeQueue(const QString& actor) {
    // Once submitted only the native claim can resolve this entry.
    if (QueueStarting(actor)) return;
    const auto entry = nativeQueue_.take(actor);
    if (entry.client.isEmpty()) return;
    // A preparation failure may invalidate the reservation while either
    // queue RPC is outstanding. No admission callback will run in that case.
    execution_->Release(actor,{});
    const auto live = sessions_.find(actor);
    if (live != sessions_.end() && live->threadId == entry.thread) live->queued = false;
    if (!entry.id.isEmpty() && ready_) DeleteNativeInput(entry.thread,entry.id);
}

void CodexAdapterModule::QueueInput(const QString& project, const QString& owner, const QString& actor,
                                    const QString& thread, const QString& text,
                                    std::function<void(const QString&)> admitted) {
    const auto client = messageKey(actor,thread,text,QUuid::createUuid().toString(QUuid::WithoutBraces));
    auto current = [this,actor,client] { return nativeQueue_.value(actor).client == client; };
    auto cancel = [this,actor,thread,current] {
        if (!current()) return;
        CancelNativeQueue(actor);
        const auto live = sessions_.find(actor);
        if (live == sessions_.end() || live->threadId != thread) return;
        Notify({CodexChatEvent::QueueCancelled,actor,thread});
    };
    if (nativeQueue_.contains(actor) ||
        !execution_->Prepare(project,owner,actor,thread,cancel,true)) {
        sessions_[actor].queued = false;
        Failure(actor,QStringLiteral("项目执行位置尚未核对完成，输入已保留。"));
        return;
    }
    nativeQueue_.insert(actor,{thread,client,{}});
    auto fail = [this,actor,thread,current](const QString& reason) {
        if (!current()) return;
        CancelNativeQueue(actor);
        const auto live = sessions_.find(actor);
        if (live == sessions_.end() || live->threadId != thread) return;
        Failure(actor,reason);
    };
    // Only the admission callback survives while the project has no free slot.
    // Reload the authoritative input after admission, before resolving policy.
    auto permit = [this,actor,thread,client,current,fail,admitted=std::move(admitted)] {
        if (!current()) return;
        ReadNativeQueue(actor,thread,[this,actor,thread,client,current,fail,admitted](const QJsonObject& row,const QString& error) {
            if (!current()) return;
            if (!error.isEmpty()) return fail(error);
            const auto text = verifiedText(actor,thread,row);
            if (text.isEmpty() || row["clientUserMessageId"] != client || row["id"] != nativeQueue_.value(actor).id)
                return fail(QStringLiteral("原生待发输入已变化，本轮未提交。"));
            admitted(text);
        });
    };
    ReconcileNativeQueue(actor,thread,[this,actor,thread,project,owner,client,text,current,fail,cancel,
                                       permit=std::move(permit)](const QString& error) mutable {
        if (!current()) return;
        if (!error.isEmpty()) return fail(error);
        const QJsonArray input{QJsonObject{{"type","text"},{"text",text}}};
        Request("thread/queue/add",{{"threadId",thread},{"input",input},{"clientUserMessageId",client}},
            [this,actor,thread,project,owner,client,current,fail,cancel,permit=std::move(permit)]
            (const QJsonObject& result,const QString& error) mutable {
                const auto row = result["queuedSubmission"].toObject();
                const bool match = error.isEmpty() && row["clientUserMessageId"] == client &&
                                   !verifiedText(actor,thread,row).isEmpty();
                if (!current()) {
                    // Cancellation can precede the enqueue acknowledgement.
                    if (match) DeleteNativeInput(thread,row["id"].toString());
                    return;
                }
                if (!match) return fail(error.isEmpty() ? QStringLiteral("原生队列未确认本次输入。") : error);
                nativeQueue_[actor].id = row["id"].toString();
                if (!execution_->Acquire(project,owner,actor,thread,std::move(permit),cancel))
                    fail(QStringLiteral("项目排队位置已变化，本轮未提交。"));
            },30000);
    });
}

bool CodexAdapterModule::PrepareQueueStart(const QString& actor, QJsonObject& params, QString& error) const {
    // A collaboration event is a tool result. Ephemeral children cannot own a durable queue.
    if (children_.contains(actor) || params.contains("toolOutput")) return !nativeQueue_.contains(actor);
    const auto entry = nativeQueue_.constFind(actor);
    auto input = params["input"].toArray();
    if (entry == nativeQueue_.cend() || entry->request || entry->id.isEmpty() || entry->thread != params["threadId"].toString() ||
        input.isEmpty() || input.first().toObject()["type"] != "text" ||
        messageKey(actor,entry->thread,input.first().toObject()["text"].toString(),
                   entry->client.section('/',0,0)) != entry->client) {
        error = QStringLiteral("原生队列与本次获准的输入不一致。");
        return false;
    }
    input.removeFirst();
    params["input"] = input;
    params["clientUserMessageId"] = entry->client;
    params = QJsonObject{{"threadId",entry->thread},{"queuedSubmissionId",entry->id},{"turn",params}};
    return true;
}

void CodexAdapterModule::StartQueuedTurn(const QString& actor, const QJsonObject& params, Reply reply) {
    if (children_.contains(actor) || params.contains("toolOutput")) {
        Request("turn/start",params,std::move(reply));
        return;
    }
    auto entry = nativeQueue_.find(actor);
    if (entry == nativeQueue_.end() || entry->request || entry->id.isEmpty() ||
        params["queuedSubmissionId"] != entry->id || params["threadId"] != entry->thread) {
        reply({},QStringLiteral("原生提交身份已失效。"));
        return;
    }
    // Keep the RPC live beyond the observation deadline. A late acknowledgement
    // or a matching native event can still identify this exact grant.
    const auto request = sessions_.constFind(actor)->startRequest;
    entry->request = request;
    RequestRpc("thread/queue/start",params,
        [this,actor,request,reply=std::move(reply)](const QJsonObject& response) {
            const auto pending = nativeQueue_.constFind(actor);
            const auto live = sessions_.constFind(actor);
            if (pending == nativeQueue_.cend() || pending->request != request || live == sessions_.cend() ||
                live->threadId != pending->thread || live->startRequest != request ||
                sessionByThread_.value(pending->thread) != actor) return;
            const auto error = response["error"].toObject();
            if (error["code"].isDouble() && !error["message"].toString().isEmpty() && !response.contains("result")) {
                nativeQueue_.remove(actor);
                reply({},error["message"].toString());
                return;
            }
            // Resolve an RPC, an event and a history probe through the same
            // native claim. An ambiguous acknowledgement is not a rejection.
            const auto thread = pending->thread;
            const auto turn = response["result"].toObject()["turn"].toObject();
            if (response.contains("error") || !AcceptQueueTurn(actor,thread,turn))
                CheckQueueStart(actor,request);
        },0);
    auto pending = nativeQueue_.find(actor);
    if (pending == nativeQueue_.end() || pending->request != request) return;
    // RequestRpc allocates the ID synchronously and transport writes are queued.
    pending->rpc = nextRequest_;
    QTimer::singleShot(30000,transport_.get(),[this,actor,request] { CheckQueueStart(actor,request); });
}

bool CodexAdapterModule::AcceptQueueTurn(const QString& actor,const QString& thread,const QJsonObject& turn) {
    const auto pending = nativeQueue_.find(actor);
    if (pending == nativeQueue_.end() || !pending->request) return false;
    const auto id = turn["id"].toString();
    auto live = sessions_.find(actor);
    if (pending->thread != thread || turn["clientTurnId"] != pending->id || id.trimmed().isEmpty() ||
        (turn.contains("threadId") && turn["threadId"] != thread) ||
        live == sessions_.end() || live->threadId != thread || live->startRequest != pending->request ||
        !live->startingTurn || live->endedTurns.contains(id) || sessionByThread_.value(thread) != actor) return false;
    pending_.remove(pending->rpc);
    nativeQueue_.erase(pending);
    live->startRequest = 0;
    // The terminal notification can also be the first proof that the start succeeded.
    NativeTurnStarted(actor,thread,id,turn["clientTurnId"].toString());
    return true;
}

void CodexAdapterModule::CheckQueueStart(const QString& actor,quint64 request,int attempt) {
    auto pending = nativeQueue_.find(actor);
    const auto live = sessions_.constFind(actor);
    if (!ready_ || pending == nativeQueue_.end() || pending->request != request || pending->probes != attempt ||
        live == sessions_.cend() || live->startRequest != request || live->threadId != pending->thread ||
        sessionByThread_.value(pending->thread) != actor) return;
    const auto thread = pending->thread;
    const auto submission = pending->id;
    ++pending->probes;
    execution_->AwaitingConfirmation(actor,thread,request);
    auto ownsProbe = [this,actor,thread,request,attempt] {
        const auto current = nativeQueue_.constFind(actor);
        const auto session = sessions_.constFind(actor);
        return current != nativeQueue_.cend() && current->request == request && current->probes == attempt + 1 &&
               session != sessions_.cend() && session->threadId == thread && session->startRequest == request;
    };
    if (!ownsProbe()) return;
    NativeHistory::Probe(HistoryRequest(ownsProbe,10000),thread,{},submission,
                         [this,actor,thread,request,attempt,submission,ownsProbe](NativeHistory::Page page,const QString& error) {
        if (!ownsProbe()) return;
        const auto target = page.confirmedTurns.value(submission);
        QJsonObject turn;
        if (!target.isEmpty()) {
            for (const auto& value : std::as_const(page.turns)) {
                const auto candidate = value.toObject();
                if (candidate.value("id") != target) continue;
                turn = candidate;
                break;
            }
        }
        if (error.isEmpty() && !turn.isEmpty() && AcceptQueueTurn(actor,thread,turn)) {
            // Only recover visible messages. Never replay an operation from a history item.
            for (const auto value : turn["items"].toArray()) {
                const auto item = value.toObject();
                if (item["type"] != "userMessage" && item["type"] != "agentMessage") continue;
                const bool finished = turn["status"] != "inProgress" || item["completedAtMs"].isDouble();
                Receive({{"method",finished ? "item/completed" : "item/started"},{"params",QJsonObject{
                    {"threadId",thread},{"turnId",turn["id"]},{"item",item}}}},ReceiptSource::Replay);
            }
            if (turn["status"] != "inProgress")
                Receive({{"method","turn/completed"},{"params",QJsonObject{{"threadId",thread},{"turn",turn}}}},ReceiptSource::Replay);
            return;
        }
        // Missing or unrelated history is not proof of failure. Leave admission
        // blocked for the original RPC/notification or disconnected recovery.
        QTimer::singleShot(5000 * qMin(6,attempt+1),transport_.get(),[this,actor,request,attempt] {
            CheckQueueStart(actor,request,attempt+1);
        });
    });
}
