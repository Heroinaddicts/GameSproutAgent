#include "SessionModule.h"
#include "AgentStateFile.h"
#include "../Shared/ProjectFileAccess.h"

#include <QDir>

#include <QCryptographicHash>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QScopedValueRollback>
#include <algorithm>

namespace {
QString taskKey(const AgentSession& session, const QString& id) {
    const auto bytes = QJsonDocument(QJsonArray{session.projectId,session.id,session.threadId,id})
                           .toJson(QJsonDocument::Compact);
    return QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());
}

QString digest(const QString& key) {
    return QString::fromLatin1(QCryptographicHash::hash(key.toUtf8(),QCryptographicHash::Sha256).toHex());
}

// A continuation reads just one immutable turn binding. No history scan or
// rewrite of unrelated tasks is required on load, admission or confirmation.
QString indexDirectory(const QString& profile, const AgentSession& session, bool create = false) {
    auto path = profile;
    for (const auto& name : QStringList{"session-turns",digest(session.id),digest(session.threadId)}) {
        path = QDir(path).filePath(name);
        if (ProjectFileAccess::isLink(QFileInfo(path)) ||
            (create && !QFileInfo::exists(path) && !QDir().mkdir(path))) return {};
    }
    return path;
}

bool lookupTurn(const QString& profile, const AgentSession& session, const QString& turn,
                QString& task, QString& error, const QString& claim = {}) {
    const auto dir = indexDirectory(profile,session,!claim.isEmpty());
    const auto path = QDir(dir).filePath(digest(turn)+".json");
    task.clear();
    if (dir.isEmpty() || turn.trimmed().isEmpty() || ProjectFileAccess::isLink(QFileInfo(path))) {
        error = QStringLiteral("无法安全访问会话回合索引。");
        return false;
    }
    QJsonObject row{{"project",session.projectId},{"actor",session.id},{"thread",session.threadId},
                    {"turn",turn},{"version",1}};
    if (QFileInfo::exists(path)) {
        QJsonObject saved;
        if (!AgentApp::StateFile::Load(path,saved,error)) return false;
        const auto value = saved.take("task").toString();
        static const QRegularExpression key(QStringLiteral(R"(\A[0-9a-f]{64}\z)"));
        if (row != saved || !value.contains(key) || (!claim.isEmpty() && value != claim)) {
            error = QStringLiteral("回合归属记录损坏或与当前提交冲突，已保留原件。");
            return false;
        }
        task = value;
        return true;
    }
    if (claim.isEmpty()) return false;
    row["task"] = claim;
    if (!AgentApp::StateFile::Save(path,row,error)) return false;
    task = claim;
    return true;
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

bool SessionModule::HasTurnIndex(const AgentSession& session) const {
    const auto dir = indexDirectory(projects_->DataDirectory(),session);
    return dir.isEmpty() || QFileInfo::exists(dir);
}

bool SessionModule::ValidSkillSpans(const AgentDraft& draft) const {
    if (draft.skillSpans.size() != draft.skills.size()) return false;
    const auto* codec = dynamic_cast<const INativeSkills*>(adapter_);
    qsizetype end = 0;
    for (qsizetype i=0; i<draft.skillSpans.size(); ++i) {
        const auto& span = draft.skillSpans.at(i);
        if (!codec || !draft.skills.at(i) || span.start < end ||
            !span.Matches(draft.text,codec->SkillName(draft.skills.at(i)))) return false;
        end = span.start + span.text.size();
    }
    return true;
}

bool SessionModule::LoadDrafts(const AgentSession& session, const QJsonObject& row, State& state, QString& error) const {
    const auto invalid = [&] {
        error = QStringLiteral("会话 %1 的草稿、技能或回合归属记录无效，原记录未改动。").arg(session.name);
        return false;
    };
    if (row.contains("unconfirmedInput") || row.contains("queuedSubmissionId") ||
        (row.contains("drafts") && !row.value("drafts").isArray()) ||
        !readTasks(row.value("pendingTasks"),state.pendingTasks) ||
        row.contains("turnTasks") || (row.contains("pendingWork") && !row["pendingWork"].isObject()))
        return invalid();
    if (!state.pendingTasks.isEmpty() && (session.threadId.isEmpty() || row.value("taskThread") != session.threadId))
        return invalid();
    state.pendingWork = row.value("pendingWork").toObject();
    for (auto it = state.pendingWork.constBegin(); it != state.pendingWork.constEnd(); ++it) {
        const auto work = it.value().toObject();
        if (!state.pendingTasks.contains(it.key()) || work["actor"] != session.id ||
            work["thread"] != session.threadId || work["project"] != session.projectId ||
            work["number"].toInteger() <= 0 || work["submission"] != it.key()) return invalid();
    }
    const auto* codec = dynamic_cast<const INativeSkills*>(adapter_);
    QSet<QString> ids, claims;
    for (const auto& value : row.value("drafts").toArray()) {
        const auto item = value.toObject();
        AgentDraft draft{item["id"].toString(),item["threadId"].toString(),item["submissionId"].toString(),
                         item["text"].toString(),{},{}};
        if (!item["skillSpans"].isArray()) return invalid();
        for (const auto& entry : item["skillSpans"].toArray()) {
            const auto span = entry.toObject();
            if (span["start"].toInt(-1) < 0 || span["text"].toString().isEmpty()) return invalid();
            draft.skillSpans.append({span["start"].toInt(),span["text"].toString()});
        }
        const auto skills = item["skills"].toArray();
        if (draft.id.trimmed().isEmpty() || ids.contains(draft.id) || draft.text.trimmed().isEmpty() ||
            !item["threadId"].isString() || !item["submissionId"].isString() || !item["skills"].isArray() ||
            (!skills.isEmpty() && (!codec || !codec->DecodeSkills(skills,draft.skills) ||
                                  draft.skills.size() != skills.size()))) return invalid();
        // An editable draft with stale offsets can still restore its text.
        // The UI drops those selections. In-flight bindings must match exactly.
        if (draft.skillSpans.size() != draft.skills.size() ||
            (!draft.submissionId.isEmpty() && !ValidSkillSpans(draft))) return invalid();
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
        QJsonArray spans;
        for (const auto& span : draft.skillSpans)
            spans.append(QJsonObject{{"start",span.start},{"text",span.text}});
        drafts.append(QJsonObject{{"skillSpans",spans},{"id",draft.id},{"threadId",draft.threadId},{"submissionId",draft.submissionId},
                                  {"text",draft.text},{"skills",skills}});
    }
    if (!drafts.isEmpty()) row["drafts"] = drafts;
    if (!state.pendingTasks.isEmpty()) {
        row["taskThread"] = row.value("threadId");
        row["pendingTasks"] = writeTasks(state.pendingTasks);
        if (!state.pendingWork.isEmpty()) row["pendingWork"] = state.pendingWork;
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
            if (items.at(i).id != id || !items.at(i).submissionId.isEmpty()) continue;
            draft = items.at(i);
            return true;
        }
    }
    error = QStringLiteral("该草稿已送达、已取走或尚在核对，请刷新后重试。");
    return false;
}

bool SessionModule::DiscardDraft(const QString& sessionId, const QString& id, QString& error) {
    AgentDraft draft;
    if (!TakeDraft(sessionId,id,draft,error)) return false;
    auto& items = states_[sessionId].chat.drafts;
    const auto original = items;
    items.removeIf([&](const AgentDraft& item) { return item.id == id; });
    if (!Save(error)) {
        items = original;
        return false;
    }
    Notify(sessionId);
    return true;
}

QJsonObject SessionModule::PendingSessionWork(const QString& actor,const QString& thread,
                                               const QString& submission) const {
    if (PendingTaskIdentity(actor,thread,submission).isEmpty()) return {};
    return states_.constFind(actor)->pendingWork.value(submission).toObject();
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
    if (task.isEmpty() || states_.constFind(actor)->confirmedClaims.contains(submissionId)) {
        error = QStringLiteral("提交号与会话、线程或待核记录不符，未撤销。");
        return false;
    }
    auto& state = states_[actor];
    const auto previous = state.chat.drafts;
    const auto work = state.pendingWork.take(submissionId);
    state.pendingTasks.remove(submissionId);
    for (auto& draft : state.chat.drafts) {
        if (draft.threadId != thread || draft.submissionId != submissionId) continue;
        draft.submissionId.clear();
        break;
    }
    if (!Save(error)) {
        state.chat.drafts = previous;
        state.pendingTasks.insert(submissionId,task);
        if (!work.isUndefined()) state.pendingWork.insert(submissionId,work);
        return false;
    }
    if (!work.isUndefined())
        if (auto* flow = dynamic_cast<ISessionWorkflow*>(collaboration_)) flow->DiscardSessionPreparation(actor,thread);
    // A failure notification follows on the same call stack. Do not notify
    // listeners while the adapter is unwinding the rejected RPC.
    return true;
}

QString SessionModule::TaskIdentity(const QString& sessionId, const QString& threadId, const QString& sourceTurn) const {
    const auto session = sessions_.constFind(sessionId);
    const auto state = states_.constFind(sessionId);
    if (session == sessions_.cend() || state == states_.cend() || threadId.isEmpty() || session->threadId != threadId)
        return {};
    if (!sourceTurn.isEmpty()) {
        QString task,error;
        lookupTurn(projects_->DataDirectory(),*session,sourceTurn,task,error);
        return task;
    }
    if (state->sendingDraft.isEmpty()) return {};
    return taskKey(*session,state->sendingDraft);
}

bool SessionModule::ConfirmInput(const CodexChatEvent& event, State& state) {
    if (event.threadId.isEmpty() || sessions_.value(event.sessionId).threadId != event.threadId ||
        state.pendingTasks.isEmpty()) return false;
    for (auto it=state.pendingTasks.cbegin(); it!=state.pendingTasks.cend(); ++it) {
        const auto turn = event.kind == CodexChatEvent::Snapshot ? event.confirmedTurns.value(it.key())
            : (event.clientTurnId == it.key() ? event.turnId : QString{});
        if (turn.trimmed().isEmpty()) continue;
        auto& confirmed = state.confirmedClaims[it.key()];
        if (confirmed.isNull()) confirmed = turn;
        else if (confirmed != turn) confirmed = QStringLiteral("");
    }
    return PersistConfirmed(sessions_.value(event.sessionId),state);
}

bool SessionModule::PersistConfirmed(const AgentSession& session, State& state) {
    if (state.confirmedClaims.isEmpty() || state.savingClaims) return false;
    QScopedValueRollback<bool> saving(state.savingClaims,true);
    const auto priorTasks = state.pendingTasks;
    const auto priorWork = state.pendingWork;
    const auto priorDrafts = state.chat.drafts;
    const auto sending = state.sendingDraft;
    bool changed = false;
    for (auto it = state.pendingTasks.begin(); it != state.pendingTasks.end();) {
        const auto submission = it.key();
        const auto turn = state.confirmedClaims.value(submission);
        if (turn.isEmpty()) {
            if (!turn.isNull()) state.chat.error = QStringLiteral("原生提交对应多个回合，已保留待核记录。");
            ++it;
            continue;
        }
        QString task,error;
        if (!lookupTurn(projects_->DataDirectory(),session,turn,task,error,it.value())) {
            state.chat.error = error;
            ++it;
            continue;
        }
        if (state.pendingWork.contains(submission)) {
            QJsonObject binding;
            auto* flow = dynamic_cast<ISessionWorkflow*>(collaboration_);
            if (!flow || !flow->ConfirmSessionSubmission(session.projectId,session.id,session.threadId,
                                                          submission,turn,binding,error)) {
                state.chat.error = error.isEmpty() ? QStringLiteral("无法确认直接任务归属，请核对本轮提交。") : error;
                ++it;
                continue;
            }
            state.pendingWork.remove(submission);
        }
        it = state.pendingTasks.erase(it);
        state.chat.drafts.removeIf([&](const AgentDraft& draft) {
            if (draft.threadId != session.threadId || draft.submissionId != submission) return false;
            if (state.sendingDraft == draft.id) state.sendingDraft.clear();
            return true;
        });
        changed = true;
    }
    if (changed) {
        const bool provisional = provisionalThreads_.remove(session.id);
        QString error;
        if (!Save(error)) {
            if (provisional) provisionalThreads_.insert(session.id);
            state.pendingTasks = priorTasks;
            state.pendingWork = priorWork;
            state.chat.drafts = priorDrafts;
            state.sendingDraft = sending;
            state.chat.error = error;
            return false;
        }
        for (const auto& submission : priorTasks.keys())
            if (!state.pendingTasks.contains(submission)) state.confirmedClaims.remove(submission);
    }
    return changed;
}
