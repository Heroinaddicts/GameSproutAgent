#include "DispatchFixtureAdapter.h"
#include "CommandPresentation.h"
#include "ICollaborationModule.h"
#include "ISessionModule.h"
#include "SessionTreeDriver.h"

#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QLabel>
#include <QMainWindow>
#include <algorithm>
#include <cstdio>
#include <stdexcept>

namespace {
void require(bool ok, const QString& message) {
    if (!ok) throw std::runtime_error(message.toUtf8().constData());
}

class AutomaticDispatchView final : public AgentApp::IAgentView {
    ISessionModule* sessions_ = nullptr;
    ICollaborationModule* collaboration_ = nullptr;
    IApprovalModule* approvals_ = nullptr;
    DispatchFixtureAdapter* transport_ = nullptr;
    QMainWindow* window_ = nullptr;
    QString main_, owner_;
    const QString pass_ = qEnvironmentVariable("AGENT_DISPATCH_PASS");
    QElapsedTimer elapsed_;
    int step_ = 0;
    int previewStep_ = 0;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        transport_ = api->GetAgentModule<DispatchFixtureAdapter>("CodexAdapterModule");
        return transport_ && AgentGetModule(api, approvals_, ApprovalModule) && AgentGetModule(api, sessions_, SessionModule)
                          && AgentGetModule(api, collaboration_, CollaborationModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        for (auto* top : QApplication::topLevelWidgets()) {
            if ((window_ = qobject_cast<QMainWindow*>(top))) break;
        }
        require(window_, "No desktop window");
        main_ = sessions_->ActiveSessionId("p");
        QString error;
        if (pass_ == "start") {
            require(sessions_->CreateChildSession("p", "GFoundation", "Implement Log", "GFoundation", error), error);
        }
        for (const auto& s : sessions_->Sessions("p")) {
            if (s.name == "GFoundation" && s.parentSessionId == main_) owner_ = s.id;
        }
        require(!main_.isEmpty() && !owner_.isEmpty(), "Expected project main and assigned owner");
        if (pass_ == "start") require(sessions_->SetApprovalMode(owner_, AgentApprovalMode::AutoReview, error), error);
        elapsed_.start();
    }

    CollaborationRequest request(int number) const {
        for (const auto& r : collaboration_->Requests("p", main_)) {
            if (r.number == number) return r;
        }
        throw std::runtime_error("Missing request");
    }
    void create(int number) {
        CollaborationRequest created;
        QString error;
        require(collaboration_->Create("p", main_, owner_, QStringLiteral("Log item %1").arg(number),
            QStringLiteral("Deliver artifact %1").arg(number), {}, "create-" + QString::number(number), created, error), error);
        require(created.number == number && created.status == "open", "Request was not saved");
    }
    void checkTurn(const QString& actor, int expectedCount, int number, const QString& phase) const {
        const auto turns = transport_->Turns(actor);
        require(turns.size() == expectedCount, "Unexpected turn/start count for " + actor);
        const auto turn = turns.last().toObject();
        const auto event = turn["event"].toObject();
        const bool review = phase.startsWith(QStringLiteral("验收 R"));
        require(event["number"].toInt() == number && event["kind"] == (review ? "review" : "execute") &&
                (!review || event["delivery_version"].toInt() == phase.section('R',1).toInt()) &&
                !turn.contains("prompt") && !turn.contains("answer"), "Wrong host collaboration event");
        const auto roots = turn["roots"].toArray();
        const auto directory = actor == owner_ ? "GFoundation" : "project";
        require(!roots.isEmpty() && QDir(roots.first().toString()).dirName() == directory,
                "Turn did not use the assigned directory");
        const auto mode = actor == owner_ ? AgentApprovalMode::AutoReview : AgentApprovalMode::Ask;
        require(turn["approval"].toInt(-1) == static_cast<int>(mode), "Turn did not use its session's approval mode");
    }
    void checkTree(const QString& actor, int number, const QString& activity, bool running = false) const {
        auto* tree = window_->findChild<QTreeWidget*>("sessionTree");
        require(tree, "Session tree is missing");
        auto* row = SessionTreeDriver::row(tree, actor);
        require(row, "Missing session row");
        const auto label = QStringLiteral("#%1 ").arg(number);
        const auto lines=row->toolTip(2).split("<br>");
        const bool found = std::any_of(lines.cbegin(),lines.cend(),[&](const QString& line){
            return line.contains(label) && line.contains(activity);
        });
        require(found, QStringLiteral("Missing activity %1 on request #%2 in the tree").arg(activity).arg(number));
        if (running) require(row->text(2).contains(label) && row->text(2).contains(activity),
                             "Active order was hidden by a queued order");
        if (running) {
            const auto label = QStringLiteral("#%1").arg(number);
            require(row->text(1).contains(label) && row->child(0)->text(0).contains(label),
                    "Session and main Agent did not show the executing request");
        }
    }
    // Represents the actual model tool result, sent by the actor during an asserted active turn.
    // The fixture never accepts, wakes or enqueues a request on behalf of the scheduler.
    void toolResult(int number, const QString& actor, const QString& action) {
        const auto r = request(number);
        require(sessions_->Conversation(actor).busy, "Actor has no active model turn");
        QString error;
        CollaborationRequest result;
        const bool delivering = action == "deliver";
        const QString note = delivering ? QStringLiteral("Built and tested artifact %1").arg(number) : QString{};
        const QStringList paths = delivering ? QStringList{"GFoundation/log-result.txt"} : QStringList{};
        require(collaboration_->Apply("p", actor, number, r.revision, action, note, paths,
            action + QString::number(number), result, error), error);
        require(delivering ? !result.history.last().snapshotId.isEmpty() : result.status == "signed",
                "Missing archived result or review");
    }
    void finishPass() {
        step_ = -1;
        std::printf("Verified automatic collaboration %s\n", pass_.toUtf8().constData());
        window_->close();
    }
    bool checkCommandPreview() {
        const QString payload = "wsl go test -race ./...";
        const QString command = QStringLiteral(R"pwsh("C:\Program Files\WindowsApps\runtime\pwsh.exe" -NoLogo -NoProfile -Command )pwsh") + payload;
        const auto turn = sessions_->Conversation(owner_).lastTurnId;
        const NativeCommandItem item{owner_, "thread-" + owner_, turn, "native-build", command, "GFoundation"};
        auto* tree = window_->findChild<QTreeWidget*>("sessionTree");
        auto* row = SessionTreeDriver::row(tree, owner_);
        // Wait for the real coalesced tree refresh on each transition. Do not
        // emit completion until the running presentation has been checked.
        if (!previewStep_) {
            approvals_->ObserveNative(item, "running", {}, std::nullopt);
            ++previewStep_;
            return false;
        }
        if (!row->text(1).contains(payload) || (previewStep_ == 2 && !row->text(1).contains(QStringLiteral("上步"))))
            return false;
        for (const auto* node : {row, row->child(0)}) {
            require(node->text(1).contains(payload) && !node->text(1).contains("WindowsApps"),
                    "Tree shortened the shell path before reaching the operation");
            require(node->toolTip(1).contains(command.toHtmlEscaped()), "Full shell command missing from tooltip");
        }
        if (previewStep_ == 1) {
            approvals_->ObserveNative(item, "completed", {}, 0);
            ++previewStep_;
            return false;
        }
        auto r = approvals_->Records(owner_).last();
        require(CommandPresentation::commandText(r) == command, "Original command was changed");
        r.command = {"PowerShell.exe -nOnInTeRaCtIvE -C Get-Content 'A B'"};
        require(CommandPresentation::treeCommand(r) == "Get-Content 'A B'", "Lost PowerShell payload quoting");
        for (const auto* script : {"cmd /c pwsh -c echo example", "pwsh.exe -File demo.ps1 -Command X",
                                   "notpwsh -Command command", "pwsh -EncodedCommand abc", "Write-Host 'pwsh -c echo'"}) {
            r.command = {QString::fromLatin1(script)};
            require(CommandPresentation::treeCommand(r) == script, "Mistook a literal script for a shell wrapper");
        }
        return true;
    }
    void start() {
        if (step_ == 0) {
            QString error;
            require(sessions_->Send(main_, "Keep project coordinator occupied", error), error);
            create(1);
            ++step_;
        } else if (step_ == 1 && !transport_->Turns(owner_).isEmpty()) {
            checkTurn(owner_, 1, 1, QStringLiteral("执行"));
            require(request(1).status == "accepted", "Idle recipient did not accept");
            create(2);
            ++step_;
        } else if (step_ == 2 && request(2).status == "accepted") {
            checkTurn(owner_, 1, 1, QStringLiteral("执行"));
            if (!previewStep_) {
                checkTree(owner_, 1, QStringLiteral("正在执行"), true);
                checkTree(owner_, 2, QStringLiteral("排队"));
            }
            if (!checkCommandPreview()) return;
            QString error;
            require(sessions_->SelectSession("p", owner_, error), error);
            const auto* progress = window_->findChild<QLabel*>("collaborationProgress");
            require(progress && progress->text().contains(QStringLiteral("自动协作")), "Missing automatic collaboration label");
            for (const auto* name : {"acceptRequest", "deliverRequest", "signRequest"}) {
                const auto* button = window_->findChild<QPushButton*>(name);
                require(!button || button->isHidden(), "Manual action appeared in automatic collaboration");
            }
            require(sessions_->SelectSession("p", main_, error), error);
            require(transport_->Turns(main_).size() == 1, "Coordinator was started twice");
            finishPass(); // Restart with #1 executing and #2 accepted but queued.
        }
    }
    void resume() {
        const auto turns = transport_->Turns(owner_);
        if (step_ == 0 && sessions_->Conversation(owner_).canInterrupt && sessions_->Conversation(main_).canInterrupt) {
            checkTurn(owner_, 1, 1, QStringLiteral("执行"));
            require(request(1).status == "accepted" && request(2).status == "accepted", "Queue lost on restart");
            toolResult(1, owner_, "deliver");
            step_ = 10;
        } else if (step_ == 10 && !sessions_->CollaborationWork(main_).isEmpty()) {
            const auto id = turns.first().toObject()["id"].toString();
            const auto bound = sessions_->CollaborationTurn(owner_, id);
            require(bound.number == 1 && bound.kind == "execute" && bound.revision == 2 &&
                    !sessions_->CollaborationTurn(main_, id).number && !sessions_->CollaborationTurn(owner_, "forged").number,
                    "An executing turn lost its own scope after delivery, or another actor acquired it");
            transport_->Complete(owner_, "Delivered the first artifact");
            step_ = 1;
        } else if (step_ == 1 && turns.size() >= 2) {
            checkTurn(owner_, 2, 2, QStringLiteral("执行"));
            require(transport_->Turns(main_).size() == 1 && request(1).status == "delivered",
                    "Review preempted an occupied coordinator");
            toolResult(2, owner_, "deliver");
            transport_->Complete(owner_, "Delivered the second artifact");
            transport_->Complete(main_, "Original coordinator work completed");
            ++step_;
        } else if ((step_ == 2 || step_ == 3) && transport_->Turns(main_).size() >= step_) {
            const int number = step_ - 1;
            checkTurn(main_, step_, number, QStringLiteral("验收 R1"));
            checkTree(main_, number, QStringLiteral("正在验收"), true);
            toolResult(number, main_, "sign");
            transport_->Complete(main_, "Verified delivery R1");
            if (++step_ == 4) finishPass();
        }
    }
    void verifyFinished() {
        require(transport_->Turns(owner_).size() == 2 && transport_->Turns(main_).size() == 3,
                "A completed request was replayed");
        const auto id = transport_->Turns(main_).last().toObject()["id"].toString();
        const auto bound = sessions_->CollaborationTurn(main_, id);
        require(bound.number == 2 && bound.kind == "review" && bound.revision == 3,
                "Lost the authenticated review turn when restoring signed requests");
        for (const int n : {1, 2}) {
            const auto r = request(n);
            require(r.status == "signed" && r.deliveryVersion == 1 && r.history.size() == 4,
                    "Duplicate or missing workflow event");
            checkTree(main_, n, QStringLiteral("R1 已签收"));
            const QStringList actions{"create", "accept", "deliver", "sign"};
            for (int i = 0; i < actions.size(); ++i) {
                const auto& e = r.history[i];
                require(e.action == actions[i] && e.actorId == ((i == 0 || i == 3) ? main_ : owner_),
                        "Incorrect event order or attribution");
            }
        }
    }
    void checkMissingReceipt() {
        const auto starts = transport_->Turns(owner_);
        if (step_ == 0) {
            verifyFinished();
            if (elapsed_.elapsed() < 500) return; // Allow restored dispatches to settle before creating more.
            create(3);
            ++step_;
        } else if (step_ == 1 && starts.size() >= 3) {
            checkTurn(owner_, 3, 3, QStringLiteral("执行"));
            transport_->Complete(owner_, "Done"); // Prose without a delivery tool result.
            ++step_;
        } else if (step_ == 2 && starts.size() >= 4) {
            checkTurn(owner_, 4, 3, QStringLiteral("执行"));
            require(starts.last().toObject()["event"].toObject()["reconcile"].toBool(),
                    "Repeated implementation instead of checking for a missing receipt");
            transport_->Complete(owner_, "No evidence to deliver");
            ++step_;
        } else if (step_ == 3) {
            bool blocked = false;
            for (const auto& w : sessions_->CollaborationWork(owner_)) {
                if (w.number == 3 && w.phase == "blocked") blocked = true;
            }
            if (!blocked) return;
            checkTree(owner_, 3, QStringLiteral("受阻"));
            require(request(3).status == "accepted" && request(3).deliveryVersion == 0,
                    "A model statement was recorded as a delivery");
            create(4);
            ++step_;
        } else if (step_ == 4 && starts.size() >= 5) {
            checkTurn(owner_, 5, 4, QStringLiteral("执行"));
            require(transport_->Turns(main_).size() == 3, "Coordinator reviewed a nonexistent delivery");
            finishPass();
        }
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (step_ < 0) return;
        require(elapsed_.elapsed() < 15000, QStringLiteral("Timed out at %1 step %2 (owner sends %3, main sends %4)")
                .arg(pass_).arg(step_).arg(transport_->Turns(owner_).size()).arg(transport_->Turns(main_).size()));
        if (pass_ == "start") start();
        else if (pass_ == "resume") resume();
        else if (pass_ == "after-close") {
            if (step_ == 0 && transport_->Turns(owner_).size() >= 6) {
                checkTurn(owner_, 6, 4, QStringLiteral("执行"));
                toolResult(4, owner_, "deliver");
                transport_->Complete(owner_, "Delivered after restarting the client");
                ++step_;
            } else if (step_ == 1 && transport_->Turns(main_).size() >= 4) {
                checkTurn(main_, 4, 4, QStringLiteral("验收 R1"));
                finishPass();
            }
        } else if (pass_ == "after-review-close") {
            if (transport_->Turns(main_).size() < 5) return;
            checkTurn(main_, 5, 4, QStringLiteral("验收 R1"));
            toolResult(4, main_, "sign");
            transport_->Complete(main_, "Verified the same archived R1");
            require(request(4).history.size() == 4 && request(4).deliveryVersion == 1,
                    "A desktop restart duplicated a receipt");
            finishPass();
        }
        else checkMissingReceipt();
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(AutomaticDispatchView)
