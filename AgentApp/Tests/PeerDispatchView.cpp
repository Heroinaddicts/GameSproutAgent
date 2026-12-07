#include "DispatchFixtureAdapter.h"
#include "ICollaborationModule.h"
#include "ISessionModule.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonObject>
#include <QMainWindow>
#include <cstdio>
#include <stdexcept>

namespace {
void check(bool ok, const QString& message) {
    if (!ok) throw std::runtime_error(message.toStdString());
}

class PeerDispatchView final : public AgentApp::IAgentView {
    ISessionModule* sessions_ = nullptr;
    ICollaborationModule* collaboration_ = nullptr;
    DispatchFixtureAdapter* adapter_ = nullptr;
    QMainWindow* window_ = nullptr;
    QString main_, editor_, runtime_, foundation_;
    const QString pass_ = qEnvironmentVariable("AGENT_DISPATCH_PASS");
    QElapsedTimer clock_;
    int step_ = 0;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        adapter_ = api->GetAgentModule<DispatchFixtureAdapter>("CodexAdapterModule");
        return adapter_ && AgentGetModule(api, sessions_, SessionModule) &&
               AgentGetModule(api, collaboration_, CollaborationModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        for (auto* widget : QApplication::topLevelWidgets())
            if ((window_ = qobject_cast<QMainWindow*>(widget))) break;
        QString error;
        if (pass_ == "delegate") {
            for (const QString name : {"Editor", "Runtime"})
                check(sessions_->CreateChildSession("p", name, name + " development", ".", error), error);
        }
        if (pass_ == "withdraw")
            check(sessions_->CreateChildSession("p", "Foundation", "Provide common interfaces", ".", error), error);
        for (const auto& session : sessions_->Sessions("p")) {
            if (session.parentSessionId.isEmpty()) main_ = session.id;
            if (session.name == "Editor") editor_ = session.id;
            if (session.name == "Runtime") runtime_ = session.id;
            if (session.name == "Foundation") foundation_ = session.id;
        }
        check(window_ && !main_.isEmpty() && !editor_.isEmpty() && !runtime_.isEmpty(), "Missing project sessions");
        clock_.start();
    }
    CollaborationRequest request(int number) const {
        for (const auto& r : collaboration_->Requests("p", editor_)) if (r.number == number) return r;
        throw std::runtime_error("Editor lost access to its own ticket");
    }
    bool running(const QString& session, int number, const QString& kind) const {
        const auto chat = sessions_->Conversation(session);
        if (!chat.canInterrupt) return false;
        const auto turn = sessions_->CollaborationTurn(session, chat.lastTurnId);
        return turn.number == number && turn.kind == kind;
    }
    bool waiting() const {
        for (const auto& job : sessions_->CollaborationWork(editor_))
            if (job.number == 1 && job.phase == "waiting") return true;
        return false;
    }
    void transition(int number, const QString& actor, const QString& action) {
        const auto r = request(number);
        const QString note = action == "return" ? "Need a stable handle" : action == "deliver" ? "Verified API" : "";
        QString error;
        CollaborationRequest result;
        check(collaboration_->Apply("p", actor, number, r.revision, action, note, {},
                                    action + QString::number(r.revision), result, error), error);
    }
    void done() {
        step_ = -1;
        std::printf("Verified automatic collaboration %s\n", pass_.toUtf8().constData());
        window_->close();
    }
    void delegate() {
        QString error;
        CollaborationRequest result;
        if (step_ == 0) {
            check(collaboration_->Create("p", main_, editor_, "Editor change", "Verify with Runtime", {},
                                         "editor-feature", result, error), error);
            ++step_;
        } else if (step_ == 1 && running(editor_, 1, "execute")) {
            check(collaboration_->Create("p", editor_, runtime_, "Runtime API", "Provide stable handle", {},
                                         "runtime-api", result, error, 1, request(1).revision), error);
            check(result.parentNumber == 1 && result.number == 2, "Dependency lost its original parent");
            check(!collaboration_->Apply("p", editor_, 1, request(1).revision, "deliver", "Premature", {},
                                         "early-deliver", result, error), "Parent delivered before its dependency");
            ++step_;
        } else if (step_ == 2 && request(2).status == "accepted") {
            check(adapter_->Turns(runtime_).isEmpty(), "Nested execution overlapped its caller in serial mode");
            adapter_->Complete(editor_, "Waiting for the delegated API");
            ++step_;
        } else if (step_ == 3 && running(runtime_, 2, "execute")) {
            check(waiting() && adapter_->Turns(editor_).size() == 1, "Missing dependency receipt caused an immediate retry");
            const auto event = adapter_->Turns(runtime_).last().toObject()["event"].toObject();
            check(event["requester"].toString() == editor_ && event["responder"].toString() == runtime_,
                  "Peer execution envelope lost its caller or fixed recipient");
            check(collaboration_->Requests("p", main_).size() == 1, "Project lead received a peer's private ticket");
            done();
        }
    }
    void review() {
        if (step_ == 0 && running(runtime_, 2, "execute")) {
            check(waiting() && adapter_->Turns(runtime_).size() == 1, "Restart replayed the nested execution");
            transition(2, runtime_, "deliver");
            adapter_->Complete(runtime_, "First delivery");
            ++step_;
        } else if (step_ == 1 && running(editor_, 2, "review")) {
            check(waiting() && adapter_->Turns(main_).isEmpty(), "Review went to project lead or resumed parent early");
            transition(2, editor_, "return");
            adapter_->Complete(editor_, "Return to Runtime");
            ++step_;
        } else if (step_ == 2 && running(runtime_, 2, "execute")) {
            check(waiting() && request(2).status == "returned", "Return woke the original parent");
            transition(2, runtime_, "deliver");
            adapter_->Complete(runtime_, "Second delivery");
            ++step_;
        } else if (step_ == 3 && running(editor_, 2, "review")) {
            transition(2, editor_, "sign");
            done(); // Restart after a durable signature but before the review turn ends.
        }
    }
    void resume() {
        if (step_ == 0 && running(editor_, 2, "review")) {
            check(request(2).status == "signed" && request(2).deliveryVersion == 2 &&
                  adapter_->Turns(editor_).size() == 3, "Peer signature was lost or the review replayed");
            adapter_->Complete(editor_, "Verified Runtime's second delivery");
            ++step_;
        } else if (step_ == 1 && running(editor_, 1, "execute")) {
            check(adapter_->Turns(editor_).size() == 4, "Original work was resumed more than once");
            const auto event = adapter_->Turns(editor_).last().toObject()["event"].toObject();
            const QJsonArray expected{QJsonObject{{"number",2},{"status","signed"},{"delivery_version",2}}};
            check(event["dependencies"].toArray() == expected && event["requester"].toString() == main_ &&
                  event["responder"].toString() == editor_, "Original caller did not receive the signed dependency's R2");
            transition(1, editor_, "deliver");
            adapter_->Complete(editor_, "Verified the Editor feature");
            ++step_;
        } else if (step_ == 2 && running(main_, 1, "review")) {
            transition(1, main_, "sign");
            adapter_->Complete(main_, "Project accepted the Editor feature");
            done();
        }
    }
    void withdraw() {
        QString error;
        CollaborationRequest result;
        if (step_ == 0 && running(runtime_, 2, "execute")) {
            check(collaboration_->Create("p", runtime_, foundation_, "Foundation contract", "Verify interface", {},
                                         "foundation-api", result, error, 2, request(2).revision), error);
            adapter_->Complete(runtime_, "Await Foundation contract");
            ++step_;
        } else if (step_ == 1 && running(foundation_, 3, "execute")) {
            check(collaboration_->Create("p", main_, editor_, "Independent work", "Verify separately", {},
                                         "independent", result, error), error);
            transition(1, main_, "withdraw");
            done(); // Restore from the durable withdrawal while the grandchild may still be running.
        }
    }
    void verifyWithdrawal() {
        if (step_ == 0) {
            const auto grandchild = collaboration_->Requests("p", foundation_);
            const auto chat = sessions_->Conversation(foundation_);
            if (grandchild.isEmpty() || grandchild.front().status != "withdrawn" || !chat.busy || chat.canInterrupt) return;
            check(request(1).status == "withdrawn" && request(2).status == "withdrawn" &&
                  request(2).history.size() == 3 && grandchild.front().history.size() == 3,
                  "A dependent withdrawal was skipped or duplicated");
            check(adapter_->Turns(foundation_).size() == 1 && adapter_->Turns(editor_).size() == 1,
                  "A withdrawn execution replayed or an independent turn overlapped it");
            adapter_->ConfirmInterrupted(foundation_);
            ++step_;
        } else if (step_ == 1 && running(editor_, 4, "execute")) {
            check(adapter_->Turns(runtime_).size() == 1 && adapter_->Turns(main_).isEmpty(),
                  "A withdrawn parent was resumed or reviewed");
            transition(4, editor_, "deliver");
            adapter_->Complete(editor_, "Independent work completed");
            done();
        }
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (step_ < 0) return;
        check(clock_.elapsed() < 15000, QStringLiteral("Peer dispatch timeout at %1/%2").arg(pass_).arg(step_));
        int active = 0;
        for (const auto& id : {main_, editor_, runtime_, foundation_}) if (sessions_->Conversation(id).canInterrupt) ++active;
        check(active <= 1, "Two active model turns in serial mode");
        if (pass_ == "delegate") delegate();
        else if (pass_ == "review") review();
        else if (pass_ == "resume") resume();
        else if (pass_ == "withdraw") withdraw();
        else if (pass_ == "withdraw-recover") verifyWithdrawal();
        else if (clock_.elapsed() >= 300) {
            check(adapter_->Turns(main_).size() == 1 && adapter_->Turns(editor_).size() == 4 &&
                  adapter_->Turns(runtime_).size() == 2 && request(1).status == "signed" &&
                  request(2).parentNumber == 1 && request(2).history.size() == 6, "Restart replayed or lost a receipt");
            done();
        }
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(PeerDispatchView)
