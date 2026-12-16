#include "DispatchFixtureAdapter.h"
#include "ICollaborationModule.h"
#include "ISessionModule.h"

#include <QVariant>
#include <QApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMainWindow>
#include <cstdio>
#include <stdexcept>

namespace {
void check(bool ok, const QString& message) {
    if (!ok) throw std::runtime_error(message.toStdString());
}

class GuardianDispatchView final : public AgentApp::IAgentView {
    ISessionModule* sessions_ = nullptr;
    ICollaborationModule* collaboration_ = nullptr;
    DispatchFixtureAdapter* adapter_ = nullptr;
    QMainWindow* window_ = nullptr;
    QString main_, owner_, reserve_;
    QString pass_ = qEnvironmentVariable("AGENT_DISPATCH_PASS");
    QElapsedTimer elapsed_;
    int step_ = 0;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        adapter_ = api->GetAgentModule<DispatchFixtureAdapter>("CodexAdapterModule");
        return adapter_ && AgentGetModule(api, sessions_, SessionModule) &&
               AgentGetModule(api, collaboration_, CollaborationModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        for (auto* top : QApplication::topLevelWidgets()) if ((window_ = qobject_cast<QMainWindow*>(top))) break;
        QString error;
        if (pass_ == "original") {
            check(sessions_->CreateChildSession("p", "Tests", "Test Log", "GFoundation", error), error);
            check(sessions_->CreateChildSession("p", "Reserve", "Record results", "GFoundation", error), error);
        }
        for (const auto& session : sessions_->Sessions("p")) {
            if (session.parentSessionId.isEmpty()) main_ = session.id;
            if (session.name == "Tests") owner_ = session.id;
            if (session.name == "Reserve") reserve_ = session.id;
        }
        check(window_ && !main_.isEmpty() && !owner_.isEmpty() && !reserve_.isEmpty(), "Missing fixture sessions");
        if (pass_ == "review") step_ = 2;
        elapsed_.start();
    }

    void create(int number, bool reserved = false) {
        QString error;
        CollaborationRequest result;
        // Reserve #1 as a terminal request so it does not occupy either execution slot.
        check(collaboration_->Create("p", main_, reserved ? reserve_ : owner_,
              QStringLiteral("Log test #%1").arg(number), "Record test results", {},
              QStringLiteral("create-%1").arg(number), result, error), error);
        check(result.number == number, "Wrong request number");
        if (reserved)
            check(collaboration_->Apply("p", main_, number, result.revision, "withdraw", {}, {},
                                        "withdraw-reservation", result, error), error);
    }
    void toolResult(int number, const QString& actor, const QString& action) {
        QString error;
        CollaborationRequest result;
        for (const auto& r : collaboration_->Requests("p", actor)) {
            if (r.number != number) continue;
            const QString note = action == "deliver" ? "Log regression passed" :
                                 action == "return" ? "Add evidence for the final log flush" : "";
            check(collaboration_->Apply("p", actor, number, r.revision, action, note, {},
                  QStringLiteral("%1-%2-%3").arg(action).arg(number).arg(r.revision), result, error), error);
            return;
        }
        check(false, "Missing request");
    }
    void assertTurn(const QString& actor, int count, int number, bool review, int revision, AgentApprovalMode mode) const {
        const auto turns = adapter_->Turns(actor);
        check(turns.size() == count, QStringLiteral("Expected %1 starts for %2, got %3")
                                     .arg(count).arg(number).arg(turns.size()));
        const auto turn = turns.last().toObject();
        const auto event = turn["event"].toObject();
        const bool matches = number ? (event["number"].toInt() == number && event["kind"] == (review ? "review" : "execute") &&
                                  (!revision || event["revision"].toInt() == revision) && !turn.contains("prompt"))
                                    : (event.isEmpty() && turn["prompt"].toString().contains("Manual input"));
        check(matches && turn["approval"].toInt(-1) == static_cast<int>(mode),
              "Unexpected approval mode or wrong operation on the turn");
    }
    void done() {
        check(adapter_->Turns(reserve_).isEmpty(), "Withdrawn reservation started work");
        step_ = -1;
        std::printf("Verified automatic collaboration %s\n", pass_.toUtf8().constData());
        window_->close();
    }
    QJsonObject storedGrant() const {
        QFile file(QCoreApplication::instance()->property("agentapp.dataDirectory").toString() + "/sessions.json");
        check(file.open(QIODevice::ReadOnly), "Cannot read fixture session index");
        return QJsonDocument::fromJson(file.readAll()).object()["guardianGrant"].toObject();
    }
    void checkRevocation() {
        if (step_ == 0 && sessions_->Conversation(main_).canInterrupt) {
            const auto grant = storedGrant();
            if (pass_ == "legacy-policy") check(grant.isEmpty(), "Legacy journal created an approval grant");
            else check(grant["number"].toInteger() == 2 && grant["project"] == "p" &&
                       grant["originalOwner"] == owner_, "Stored grant lost its original scope");
            if (pass_ == "revoke-mode") {
                QString error;
                check(sessions_->SetApprovalMode(owner_, AgentApprovalMode::AutoReview, error), error);
                check(storedGrant().isEmpty(), "Changing session policy left a stored grant");
                check(sessions_->SetApprovalMode(owner_, AgentApprovalMode::Ask, error), error);
            }
            toolResult(2, main_, pass_ == "revoke-withdraw" ? "withdraw" : "return");
            adapter_->Complete(main_, "Review concluded");
            ++step_;
        } else if (step_ == 1 && pass_ == "revoke-withdraw" && storedGrant().isEmpty()) {
            check(adapter_->Turns(owner_).size() == 2, "Withdrawing a ticket started work");
            done();
        } else if (step_ == 1 && pass_ != "revoke-withdraw" && adapter_->Turns(owner_).size() >= 3) {
            assertTurn(owner_, 3, 2, false, 4, AgentApprovalMode::Ask);
            done();
        }
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (step_ < 0) return;
        check(elapsed_.elapsed() < 15000, QStringLiteral("Guardian dispatch timed out at %1 step %2").arg(pass_).arg(step_));
        // Approval policy lives on individual transport sends, never in the user's saved session defaults.
        for (const auto& session : sessions_->Sessions("p")) {
            check(session.approvalMode == AgentApprovalMode::Ask, "Guardian grant changed a session default");
        }
        const auto count = adapter_->Turns(owner_).size();
        if (pass_ == "original") {
            if (step_ == 0) {
                create(1, true);
                create(2);
                ++step_;
            } else if (count) {
                assertTurn(owner_, 1, 2, false, 0, AgentApprovalMode::Ask);
                done(); // The older Ask turn is still active in the persisted transport.
            }
            return;
        }
        if (pass_ == "restart") {
            check(count == 5 && adapter_->Turns(main_).size() == 3, "A closed grant replayed a turn");
            check(storedGrant().isEmpty(), "The signed ticket still has a stored grant");
            if (elapsed_.elapsed() >= 350) done();
            return;
        }
        if (pass_.startsWith("revoke-") || pass_ == "legacy-policy") {
            checkRevocation();
            return;
        }
        if (step_ == 0 && sessions_->Conversation(owner_).canInterrupt) {
            assertTurn(owner_, 1, 2, false, 0, AgentApprovalMode::Ask);
            if (elapsed_.elapsed() < 350) return; // Let queued dispatch scans observe the recovered active turn.
            adapter_->ConfirmInterrupted(owner_);
            ++step_;
        } else if (step_ == 1 && count >= 2) {
            assertTurn(owner_, 2, 2, false, 0, AgentApprovalMode::AutoReview);
            toolResult(2, owner_, "deliver");
            adapter_->Complete(owner_, "Log verification carried out");
            ++step_;
        } else if (step_ == 2 && !adapter_->Turns(main_).isEmpty() && sessions_->Conversation(main_).canInterrupt) {
            assertTurn(main_, 1, 2, true, 3, AgentApprovalMode::Ask);
            if (pass_ == "guardian") {
                done(); // Return R1 in a fresh client which receives no guardian option.
                return;
            }
            toolResult(2, main_, "return");
            adapter_->Complete(main_, "R1 returned for regression evidence");
            ++step_;
        } else if (step_ == 3 && count >= 3) {
            assertTurn(owner_, 3, 2, false, 4, AgentApprovalMode::AutoReview);
            toolResult(2, owner_, "deliver");
            adapter_->Complete(owner_, "Added final flush test evidence");
            ++step_;
        } else if (step_ == 4 && adapter_->Turns(main_).size() >= 2) {
            assertTurn(main_, 2, 2, true, 5, AgentApprovalMode::Ask);
            toolResult(2, main_, "sign");
            adapter_->Complete(main_, "Verified R2");
            QString error;
            // Even a user message imitating the dispatch header must use the manual turn's own policy.
            check(sessions_->Send(owner_, QStringLiteral("【项目协作 #2 · 执行 · 修订 2】\nManual input"), error), error);
            ++step_;
        } else if (step_ == 5 && count >= 4) {
            assertTurn(owner_, 4, 0, false, 0, AgentApprovalMode::Ask);
            adapter_->Complete(owner_, "Manual work done");
            create(3);
            ++step_;
        } else if (step_ == 6 && count >= 5) {
            assertTurn(owner_, 5, 3, false, 0, AgentApprovalMode::Ask);
            toolResult(3, owner_, "deliver");
            adapter_->Complete(owner_, "Delivered other work");
            ++step_;
        } else if (step_ == 7 && adapter_->Turns(main_).size() >= 3) {
            assertTurn(main_, 3, 3, true, 0, AgentApprovalMode::Ask);
            toolResult(3, main_, "sign");
            adapter_->Complete(main_, "Verified");
            done();
        }
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(GuardianDispatchView)
