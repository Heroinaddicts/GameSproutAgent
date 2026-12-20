#include "DispatchFixtureAdapter.h"
#include "INativeSkills.h"
#include "ICollaborationModule.h"
#include "IProjectModule.h"
#include "IProjectRequirements.h"
#include <QCoreApplication>
#include <QVariant>
#include <QFile>
#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QSet>
#include <stdexcept>

namespace {
class DispatchAdapter final : public DispatchFixtureAdapter, public ICodexRequirementResume {
    QJsonObject threads_;
    QSet<QString> failResume_;
    QHash<QString,int> resumes_;
    IProjectModule* projects_ = nullptr;
    IProjectRequirements* requirements_ = nullptr;
    ISessionWorkflow* workflow_ = nullptr;
    ICollaborationFacts* facts_ = nullptr;
    Listener listener_;
    const QString path_ = QCoreApplication::instance()->property("agentapp.dataDirectory").toString() + "/fixture-rollouts.json";

    bool Initialize(AgentApp::AgentModuleApi*) override {
        QFile file(path_);
        if (!file.exists()) return true;
        if (!file.open(QIODevice::ReadOnly)) return false;
        const auto data = QJsonDocument::fromJson(file.readAll());
        threads_ = data.object();
        return data.isObject();
    }
    bool Launch(AgentApp::AgentModuleApi* api) override {
        if (!qEnvironmentVariableIsSet("AGENT_REQUIREMENTS_PASS")) return true;
        workflow_ = api->GetAgentModule<ISessionWorkflow>("CollaborationModule");
        facts_ = api->GetAgentModule<ICollaborationFacts>("CollaborationModule");
        requirements_ = api->GetAgentModule<IProjectRequirements>("AgentTaskModule");
        return workflow_ && facts_ && requirements_ && AgentGetModule(api,projects_,ProjectModule);
    }
    void Release(AgentApp::AgentModuleApi*) override { listener_ = {}; }
    void SetListener(Listener listener) override { listener_ = std::move(listener); }
    QJsonArray Turns(const QString& session) const override { return threads_.value(session).toArray(); }
    void FailNextResume(const QString& session) override { failResume_.insert(session); }
    int ResumeCount(const QString& session) const override { return resumes_.value(session); }
    void DisconnectActive(const QString& session) override {
        const auto turns = Turns(session);
        if (turns.isEmpty() || turns.last().toObject().contains("answer")) throw std::runtime_error("Expected active turn");
        CodexChatEvent event{CodexChatEvent::Failure,session,"thread-" + session,turns.last().toObject()["id"].toString()};
        event.needsReopen = true;
        event.lastTurnStatus = "disconnected";
        event.text = "Fixture lost app-server transport";
        listener_(event);
    }
    void Save(const QString& session, const QJsonArray& turns) {
        threads_[session] = turns;
        QSaveFile file(path_);
        const auto bytes = QJsonDocument(threads_).toJson();
        if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
            throw std::runtime_error("Cannot persist fixture rollout");
    }
    void Open(const QString& session, const QStringList&, const QString& savedThread, AgentApprovalMode) override {
        if (!savedThread.isEmpty()) {
            ++resumes_[session];
            if (failResume_.remove(session)) {
                CodexChatEvent failure{CodexChatEvent::Failure,session,savedThread};
                failure.text = QStringLiteral("Fixture temporarily refused thread/resume");
                failure.needsReopen = true;
                listener_(failure);
                return;
            }
        }
        const auto pass = qEnvironmentVariable("AGENT_DISPATCH_PASS");
        auto persisted = Turns(session);
        if ((pass == "after-close" || pass == "after-review-close") && !persisted.isEmpty()) {
            auto last = persisted.last().toObject();
            if (!last.contains("answer") && last["event"].toObject()["number"].toInt() == 4) {
                // Simulate the native server stopping this turn after the preceding desktop exited.
                last["status"] = "interrupted";
                last["answer"] = "Server closed with previous desktop";
                persisted.replace(persisted.size() - 1, last);
                Save(session, persisted);
            }
        }
        CodexChatEvent event{CodexChatEvent::Snapshot, session, pass=="archive" && !savedThread.isEmpty() ? savedThread : "thread-" + session};
        if (!savedThread.isEmpty() && savedThread != event.threadId) throw std::runtime_error("Wrong thread on resume");
        if (pass=="restore-receipts" && persisted.size()==4 && persisted.first().toObject().contains("prompt")) {
            for (int i=0; i<5000; ++i) {
                const auto id="earlier-"+QString::number(i);
                event.history.append({id+"/input","user","Question "+id});
                event.history.append({id+"/output","assistant","Answer "+id});
            }
        }
        for (const auto value : Turns(session)) {
            const auto turn = value.toObject();
            const auto id = turn["id"].toString();
            if (turn.contains("event")) {
                const auto bytes = QJsonDocument(turn["event"].toObject()).toJson(QJsonDocument::Compact);
                event.collaborationReceipts.insert(QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex()),id);
            } else {
                event.history.append({id + "/input", "user", turn["prompt"].toString()});
            }
            const auto attempts = turn["attempts"].toArray();
            for (qsizetype i = 0; i < attempts.size(); ++i)
                event.history.append({id + "/create-" + QString::number(i), "dispatch_attempt", attempts[i].toString()});
            const auto replies=turn["replies"].toArray();
            for (qsizetype i=0; i<replies.size(); ++i)
                event.history.append({id+"/reply-"+QString::number(i),"assistant",replies[i].toString()});
            const auto answer = turn["answer"].toString();
            event.lastTurnError = turn["error"].toString();
            if (!answer.isEmpty() && event.lastTurnError.isEmpty()) event.history.append({id + "/output", "assistant", answer});
            event.lastTurnId = id;
            event.lastTurnStatus = turn["status"].toString(answer.isEmpty() ? "inProgress" : "completed");
            if (!answer.isEmpty()) {
                CodexChatEvent terminal{CodexChatEvent::RestoredTurnResult, session, event.threadId, id};
                terminal.lastTurnStatus = event.lastTurnStatus;
                terminal.lastTurnError = event.lastTurnError;
                listener_(terminal);
            }
            event.turnId = answer.isEmpty() ? id : QString{};
        }
        listener_(event);
    }
    void Send(const QString& session, const QString& text, AgentApprovalMode mode, const QStringList& roots, CodexInputKind kind, int,
              const INativeSkills::Selection&) override {
        RecordTurn(session,text,mode,roots,kind,{});
    }
    void ResumeRequirement(const QString& session, const QString& id, const QString& text,
                           AgentApprovalMode mode, const QStringList& roots) override {
        if (id.isEmpty() || text.trimmed().isEmpty()) throw std::runtime_error("Missing explicit resume identity");
        RecordTurn(session,text,mode,roots,CodexInputKind::User,id);
    }
    void RecordTurn(const QString& session, const QString& text, AgentApprovalMode mode, const QStringList& roots,
                    CodexInputKind kind, const QString& requirement) {
        auto turns = Turns(session);
        if (!turns.isEmpty() && !turns.last().toObject().contains("answer"))
            throw std::runtime_error("Overlapping starts on the same session");
        const auto id = session + "-" + QString::number(turns.size() + 1);
        QJsonObject turn{{"id",id},{"roots",QJsonArray::fromStringList(roots)},{"approval",static_cast<int>(mode)}};
        if (!requirement.isEmpty()) {
            QString error;
            QJsonObject binding, selected;
            const auto project = projects_->ActiveProjectId(), thread = "thread-" + session;
            QList<CollaborationRequest> tickets;
            QList<QJsonObject> rows;
            if (!requirements_->Requirement(project,requirement,selected,error) ||
                !facts_->RequirementFacts(project,tickets,rows,error))
                throw std::runtime_error(("Cannot read selected work: "+error).toStdString());
            QJsonObject work;
            for (const auto& row : rows)
                if (row["number"] == selected["number"] && row["turnId"] == selected["turnId"] &&
                    row["actor"] == session && row["thread"] == thread && row["current"] == true) work = row;
            if (work.isEmpty() ||
                !workflow_->BeginSessionWork(project,session,thread,work["userRequest"].toString(),
                                              work["workflow"].toObject()["mode"].toString(),true,binding,error,-1,
                                              selected["turnId"].toString()) ||
                binding["number"] != selected["number"] ||
                !facts_->BindSessionTurn(project,session,thread,binding["number"].toInteger(),id,error))
                throw std::runtime_error(("Cannot bind resumed fixture turn: "+error).toStdString());
            turn["requirementId"] = requirement;
            turn["number"] = binding["number"];
        }
        if (kind == CodexInputKind::Collaboration) turn.insert("event",QJsonDocument::fromJson(text.toUtf8()).object());
        else turn.insert("prompt",text);
        turns.append(turn);
        Save(session, turns);
        const auto thread = "thread-" + session;
        listener_({CodexChatEvent::TurnStarted, session, thread, id});
        if (kind == CodexInputKind::User) listener_({CodexChatEvent::UserMessage, session, thread, id, id + "/input", text});
    }
    void Complete(const QString& session, const QString& summary) override {
        Finish(session, summary, "completed");
    }
    void StreamAssistant(const QString& session,const QString& text) override {
        const auto turn=Turns(session).last().toObject();
        const auto id=turn["id"].toString();
        if (id.isEmpty() || turn.contains("answer")) throw std::runtime_error("Expected a running turn");
        // Each update replaces the same item. Finish persists the final snapshot.
        listener_({CodexChatEvent::AssistantMessage,session,"thread-"+session,id,id+"/output",text});
    }
    void AddAssistantReply(const QString& session,const QString& text) override {
        auto turns=Turns(session);
        auto turn=turns.last().toObject();
        auto replies=turn["replies"].toArray();
        const auto id=turn["id"].toString(), item=id+"/reply-"+QString::number(replies.size());
        replies.append(text);
        turn["replies"]=replies;
        turns.replace(turns.size()-1,turn);
        Save(session,turns);
        listener_({CodexChatEvent::AssistantMessage,session,"thread-"+session,id,item,text});
    }
    void RecordDispatchAttempt(const QString& session, const QString& peer) override {
        auto turns = Turns(session);
        if (turns.isEmpty() || turns.last().toObject().contains("answer")) throw std::runtime_error("No active turn");
        auto turn = turns.last().toObject();
        auto attempts = turn["attempts"].toArray();
        const auto id = turn["id"].toString();
        const auto item = id + "/create-" + QString::number(attempts.size());
        attempts.append(peer);
        turn["attempts"] = attempts;
        turns.replace(turns.size() - 1,turn);
        Save(session,turns);
        listener_({CodexChatEvent::DispatchAttempt,session,"thread-" + session,id,item,peer});
    }
    void ConfirmInterrupted(const QString& session) override {
        Finish(session, "Fixture reported interruption", "interrupted");
    }
    void FailTurn(const QString& session, const QString& error) override {
        Finish(session, error, "failed");
    }
    void Finish(const QString& session, const QString& summary, const QString& status) {
        auto turns = Turns(session);
        if (turns.isEmpty() || turns.last().toObject().contains("answer") || summary.isEmpty())
            throw std::runtime_error("Cannot complete inactive turn");
        auto turn = turns.last().toObject();
        turn["answer"] = summary;
        turn["status"] = status;
        if (status == "failed") turn["error"] = summary;
        turns.replace(turns.size() - 1, turn);
        Save(session, turns);
        const auto id = turn["id"].toString(), thread = "thread-" + session;
        if (status == "failed") {
            CodexChatEvent failure{CodexChatEvent::Failure, session, thread, id};
            failure.lastTurnStatus = status;
            failure.text = summary;
            listener_(failure);
            return;
        }
        listener_({CodexChatEvent::AssistantMessage, session, thread, id, id + "/output", summary});
        listener_({CodexChatEvent::TurnFinished, session, thread, id, {}, status});
    }
    void Interrupt(const QString&) override {}
    void InterruptTask(const QString&, const QString&) override {}
};
}
AgentModuleInstance(DispatchAdapter)
