#include "SessionModule.h"

#include <QCryptographicHash>
#include <QJsonDocument>
#include <QRegularExpression>
#include <algorithm>

namespace {
QString taskKey(const AgentSession& session, const QString& id) {
    const auto bytes = QJsonDocument(QJsonArray{session.projectId,session.id,session.threadId,id})
                           .toJson(QJsonDocument::Compact);
    return QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());
}

bool readTasks(const QJsonValue& value, QMap<QString,QString>& tasks) {
    if (value.isUndefined()) return true;
    if (!value.isObject()) return false;
    static const QRegularExpression key(QStringLiteral(R"(\A[0-9a-f]{64}\z)"));
    const auto object = value.toObject();
    for (auto it = object.begin(); it != object.end(); ++it) {
        if (it.key().trimmed().isEmpty() || !it.value().toString().contains(key)) return false;
        tasks.insert(it.key(),it.value().toString());
    }
    return true;
}

QJsonObject writeTasks(const QMap<QString,QString>& tasks) {
    QJsonObject result;
    for (auto it = tasks.cbegin(); it != tasks.cend(); ++it) result.insert(it.key(),it.value());
    return result;
}
}

bool SessionModule::LoadDrafts(const AgentSession& session, const QJsonObject& row, State& state, QString& error) const {
    const auto invalid = [&] {
        error = QStringLiteral("会话 %1 的草稿、技能或回合归属记录无效，原记录未改动。").arg(session.name);
        return false;
    };
    if (row.contains("unconfirmedInput") || row.contains("queuedSubmissionId") ||
        (row.contains("drafts") && !row.value("drafts").isArray()) ||
        !readTasks(row.value("pendingTasks"),state.pendingTasks) ||
        !readTasks(row.value("turnTasks"),state.turnTasks)) return invalid();
    if ((!state.pendingTasks.isEmpty() || !state.turnTasks.isEmpty()) &&
        (session.threadId.isEmpty() || row.value("taskThread") != session.threadId)) return invalid();
    const auto* codec = dynamic_cast<const INativeSkills*>(adapter_);
    QSet<QString> ids, claims;
    for (const auto& value : row.value("drafts").toArray()) {
        const auto item = value.toObject();
        AgentDraft draft{item["id"].toString(),item["threadId"].toString(),item["submissionId"].toString(),
                         item["text"].toString(),{}};
        const auto skills = item["skills"].toArray();
        if (draft.id.trimmed().isEmpty() || ids.contains(draft.id) || draft.text.trimmed().isEmpty() ||
            !item["threadId"].isString() || !item["submissionId"].isString() || !item["skills"].isArray() ||
            (!skills.isEmpty() && (!codec || !codec->DecodeSkills(skills,draft.skills) ||
                                  draft.skills.size() != skills.size()))) return invalid();
        ids.insert(draft.id);
        if (!draft.submissionId.isEmpty()) {
            if (draft.submissionId.trimmed().isEmpty() || draft.threadId.isEmpty() ||
                draft.threadId != session.threadId || claims.contains(draft.submissionId)) return invalid();
            claims.insert(draft.submissionId);
            state.reconcilingDrafts = true;
            if (!state.pendingTasks.contains(draft.submissionId)) return invalid();
        }
        state.chat.drafts.append(std::move(draft));
    }
    return true;
}

bool SessionModule::SaveDrafts(const State& state, QJsonObject& row, QString& error) const {
    const auto* codec = dynamic_cast<const INativeSkills*>(adapter_);
    QJsonArray drafts;
    for (const auto& draft : state.chat.drafts) {
        QJsonArray skills;
        if (!draft.skills.isEmpty()) {
            if (!codec || (skills = codec->EncodeSkills(draft.skills)).size() != draft.skills.size()) {
                error = QStringLiteral("无法保存所选技能，请重新选择后再发送。");
                return false;
            }
        }
        drafts.append(QJsonObject{{"id",draft.id},{"threadId",draft.threadId},{"submissionId",draft.submissionId},
                                  {"text",draft.text},{"skills",skills}});
    }
    if (!drafts.isEmpty()) row["drafts"] = drafts;
    if (!state.pendingTasks.isEmpty() || !state.turnTasks.isEmpty()) {
        row["taskThread"] = row.value("threadId");
        if (!state.pendingTasks.isEmpty()) row["pendingTasks"] = writeTasks(state.pendingTasks);
        if (!state.turnTasks.isEmpty()) row["turnTasks"] = writeTasks(state.turnTasks);
    }
    return true;
}

bool SessionModule::TakeDraft(const QString& sessionId, const QString& id, AgentDraft& draft, QString& error) {
    draft = {};
    error.clear();
    auto state = states_.find(sessionId);
    if (state != states_.end() && !id.isEmpty() && state->sendingDraft != id) {
        auto& items = state->chat.drafts;
        for (qsizetype i = 0; i < items.size(); ++i) {
            if (items.at(i).id != id || (state->reconcilingDrafts && !items.at(i).submissionId.isEmpty())) continue;
            auto selected = items.takeAt(i);
            if (!Save(error)) {
                items.insert(i,std::move(selected));
                return false;
            }
            draft = std::move(selected);
            Notify(sessionId);
            return true;
        }
    }
    error = QStringLiteral("该草稿已送达、已取走或尚在核对，请刷新后重试。");
    return false;
}

QStringList SessionModule::PendingSubmissionIds(const QString& actor, const QString& thread) const {
    const auto session = sessions_.constFind(actor);
    const auto state = states_.constFind(actor);
    if (thread.isEmpty() || session == sessions_.cend() || session->threadId != thread || state == states_.cend())
        return {};
    return state->pendingTasks.keys();
}

QString SessionModule::PendingTaskIdentity(const QString& actor, const QString& thread, const QString& submissionId) const {
    const auto session = sessions_.constFind(actor);
    const auto state = states_.constFind(actor);
    if (thread.isEmpty() || session == sessions_.cend() || session->threadId != thread || state == states_.cend())
        return {};
    return state->pendingTasks.value(submissionId);
}

bool SessionModule::RejectPendingSubmission(const QString& actor, const QString& thread,
                                            const QString& submissionId, QString& error) {
    error.clear();
    const auto task = PendingTaskIdentity(actor,thread,submissionId);
    if (task.isEmpty()) {
        error = QStringLiteral("提交号与会话、线程或待核记录不符，未撤销。");
        return false;
    }
    auto& state = states_[actor];
    const auto previous = state.chat.drafts;
    state.pendingTasks.remove(submissionId);
    for (auto& draft : state.chat.drafts) {
        if (draft.threadId != thread || draft.submissionId != submissionId) continue;
        draft.submissionId.clear();
        break;
    }
    if (!Save(error)) {
        state.chat.drafts = previous;
        state.pendingTasks.insert(submissionId,task);
        return false;
    }
    // A failure notification follows on the same call stack. Do not notify
    // listeners while the adapter is unwinding the rejected RPC.
    return true;
}

QString SessionModule::TaskIdentity(const QString& sessionId, const QString& threadId, const QString& sourceTurn) const {
    const auto session = sessions_.constFind(sessionId);
    const auto state = states_.constFind(sessionId);
    if (session == sessions_.cend() || state == states_.cend() || threadId.isEmpty() || session->threadId != threadId)
        return {};
    if (!sourceTurn.isEmpty()) return state->turnTasks.value(sourceTurn);
    if (state->sendingDraft.isEmpty()) return {};
    return taskKey(*session,state->sendingDraft);
}

bool SessionModule::ConfirmInput(const CodexChatEvent& event, State& state) {
    if (event.threadId.isEmpty() || sessions_.value(event.sessionId).threadId != event.threadId ||
        state.pendingTasks.isEmpty()) return false;
    bool changed = false;
    for (auto it = state.pendingTasks.begin(); it != state.pendingTasks.end();) {
        const auto submission = it.key();
        const auto turn = event.kind == CodexChatEvent::Snapshot ? event.confirmedTurns.value(submission)
            : (event.clientTurnId == submission ? event.turnId : QString{});
        if (turn.trimmed().isEmpty()) { ++it; continue; }
        const auto existing = state.turnTasks.value(turn);
        if (!existing.isEmpty() && existing != it.value()) {
            state.chat.error = QStringLiteral("同一原生回合对应不同提交，已保留待核对记录。");
            ++it;
            continue;
        }
        state.turnTasks.insert(turn,it.value());
        it = state.pendingTasks.erase(it);
        state.chat.drafts.removeIf([&](const AgentDraft& draft) {
            if (draft.threadId != event.threadId || draft.submissionId != submission) return false;
            if (state.sendingDraft == draft.id) state.sendingDraft.clear();
            return true;
        });
        changed = true;
    }
    if (changed) {
        provisionalThreads_.remove(event.sessionId);
        QString error;
        if (!Save(error)) state.chat.error = error;
    }
    return changed;
}
