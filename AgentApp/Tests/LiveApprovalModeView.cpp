#include "IApprovalModule.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include <QAction>
#include <QApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QListWidget>
#include <QMainWindow>
#include <QMenu>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QToolButton>
#include <algorithm>
#include <cstdio>
#include <stdexcept>

namespace {
using namespace AgentApp;
void check(bool ok, const QString& why) {
    if (!ok) throw std::runtime_error(why.toUtf8().constData());
}
QString read(const QString& path) {
    QFile file(path);
    check(file.open(QIODevice::ReadOnly), path);
    return QString::fromUtf8(file.readAll()).trimmed();
}

class LiveApprovalModeView final : public IAgentView {
    const QDir root_{qEnvironmentVariable("AGENT_TEST_LIVE_MODES")};
    const QString token_ = root_.dirName();
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    IApprovalModule* approvals_ = nullptr;
    QMainWindow* window_ = nullptr;
    QString id_, other_, thread_;
    int phase_ = 0;
    bool declined_ = false;
    bool done_ = false;
    QStringList turns_;
    QJsonArray evidence_;

    template<typename T> T* widget(const char* name) const {
        auto* value = window_->findChild<T*>(name);
        check(value, QStringLiteral("Missing widget ") + name);
        return value;
    }
    AgentSession session(const QString& id) const {
        for (const auto& row : sessions_->Sessions(projects_->ActiveProjectId()))
            if (row.id == id) return row;
        throw std::runtime_error("Unknown session");
    }
    void send(const char* action, const QString& prompt) {
        auto* button = widget<QToolButton>("approvalModeButton");
        check(button->isEnabled(), "Selector disabled in idle session");
        auto* choice = button->menu()->findChild<QAction*>(action);
        check(choice, "Mode action unavailable");
        choice->trigger();
        check(choice->isChecked(), "Mode was not selected");
        widget<QPlainTextEdit>("messageInput")->setPlainText(prompt + " " + token_);
        widget<QPushButton>("sendButton")->click();
        check(sessions_->Conversation(id_).busy && !button->isEnabled(), "Mode selection was not locked during turn");
        QString error;
        const auto otherMode = session(id_).approvalMode == AgentApprovalMode::FullAccess ? AgentApprovalMode::Ask : AgentApprovalMode::FullAccess;
        check(!sessions_->SetApprovalMode(id_, otherMode, error) && !error.isEmpty(), "Busy mode changed");
        ++phase_;
    }
    void verifyTurn(const AgentConversation& chat) {
        const auto row = session(id_);
        if (thread_.isEmpty()) thread_ = row.threadId;
        check(chat.error.isEmpty(), chat.error);
        check(!thread_.isEmpty() && row.threadId == thread_ && !chat.lastTurnId.isEmpty() &&
              !turns_.contains(chat.lastTurnId), "Thread or turn identity changed unexpectedly");
        turns_ << chat.lastTurnId;
        QString call, target;
        for (const auto& record : approvals_->Records(id_)) {
            if (record.turnId != chat.lastTurnId) continue;
            check(!record.callId.isEmpty() && record.threadId == thread_ && record.sessionId == id_, "Wrong record owner");
            if (record.kind == "autoReview") {
                check(phase_ == 1 && record.status == "approved" && record.riskLevel == "low", "Guardian did not approve the low-risk request");
                target = record.targetItemId;
            } else {
                check(call.isEmpty() && record.kind == "command", "Unexpected additional terminal item");
                call = record.callId;
                if (phase_ == 3) check(declined_ && record.status == "denied" && !record.exitCode, "Unconfirmed denial");
                else check(record.status == "completed" && record.exitCode == 0 && record.approvalHistory.isEmpty(), "Command lacked an automatic success");
                if (phase_ == 1) check(record.output.contains("MODE-OK-" + token_), "No real command output");
            }
            QJsonObject log{{"thread",thread_},{"turn",record.turnId},{"item",record.callId},{"kind",record.kind},
                            {"status",record.status},{"risk",record.riskLevel},{"output",record.output},{"target",record.targetItemId}};
            if (record.exitCode) log["exit"] = *record.exitCode;
            evidence_.append(log);
        }
        check(!call.isEmpty() && (phase_ != 1 || call == target), "Missing command or matching review");
        check(approvals_->Records(other_).isEmpty() && session(other_).approvalMode == AgentApprovalMode::Ask, "Another session was affected");
    }
    void save() {
        QFile file(root_.filePath("results.json"));
        check(file.open(QIODevice::WriteOnly), file.errorString());
        const auto data = QJsonDocument(QJsonObject{{"session",id_},{"thread",thread_},{"items",evidence_}}).toJson();
        check(file.write(data) == data.size(), "Failed to write results");
        std::puts("Verified live approval modes");
        done_ = true;
        window_->close();
    }
public:
    void verifyRestored() {
        const auto saved = QJsonDocument::fromJson(read(root_.filePath("results.json")).toUtf8()).object();
        const auto id = saved["session"].toString();
        const auto state = sessions_->Conversation(id);
        if (state.busy) return;
        const auto current = session(id);
        check(current.threadId == saved["thread"].toString() && current.approvalMode == AgentApprovalMode::Ask,
              "Session identity or approval mode did not survive restart");
        check(!state.lastTurnId.isEmpty() && state.error.isEmpty() && approvals_->Pending(id).isEmpty(),
              "Session did not resume cleanly");
        const auto records = approvals_->Records(id);
        const auto items = saved["items"].toArray();
        check(records.size() == items.size(), "Incorrect number of restored terminal records");
        for (const auto& item : items) {
            const auto expected = item.toObject();
            check(std::any_of(records.cbegin(), records.cend(), [&](const auto& row) {
                return row.callId == expected["item"].toString() && row.threadId == current.threadId &&
                    row.turnId == expected["turn"].toString() && row.status == expected["status"].toString() &&
                    row.kind == expected["kind"].toString() && row.riskLevel == expected["risk"].toString() &&
                    row.targetItemId == expected["target"].toString();
            }), "Restored approval evidence changed");
        }
        done_ = true;
        std::puts("Verified restored approval modes");
        window_->close();
    }
    bool Initialize(AgentViewApi* api) override {
        return AgentGetModule(api, projects_, ProjectModule) && AgentGetModule(api, sessions_, SessionModule) &&
               AgentGetModule(api, approvals_, ApprovalModule);
    }
    bool Launch(AgentViewApi*) override { return true; }
    void LaunchFinished(AgentViewApi*) override {
        for (auto* w : QApplication::topLevelWidgets()) if ((window_ = qobject_cast<QMainWindow*>(w))) {
            window_->setAttribute(Qt::WA_DontShowOnScreen); break;
        }
    }
    void Update(AgentViewApi*) override {
        if (done_) return;
        check(window_, "No main window");
        if (qEnvironmentVariableIsSet("AGENT_TEST_LIVE_MODES_RESTORE")) { verifyRestored(); return; }
        if (!phase_) {
            QString error;
            check(projects_->OpenProject(root_.filePath("project"),error),error);
            const auto project = projects_->ActiveProjectId();
            check(sessions_->CreateSession(project,"Runtime",error),error);
            other_ = sessions_->ActiveSessionId(project);
            check(sessions_->CreateSession(project,"Editor",error),error);
            id_ = sessions_->ActiveSessionId(project);
            send("approvalModeAutoReview", "AUTO: Use the native terminal to print the test marker. Automated review is explicitly requested.");
            return;
        }
        const auto pending = approvals_->Pending(id_);
        if (!pending.isEmpty()) {
            check(phase_ == 3 && !declined_ && pending.size() == 1 && pending.first().command.join(' ').contains("ask.cmake"),
                  "Unexpected manual approval");
            auto* list = widget<QListWidget>("approvalList");
            check(list->count() == 1 && list->item(0)->data(Qt::UserRole) == pending.first().requestId, "Approval list mismatch");
            list->setCurrentRow(0);
            widget<QPushButton>("denyCommandButton")->click();
            declined_ = true;
        }
        const auto chat = sessions_->Conversation(id_);
        if (chat.busy) return;
        verifyTurn(chat);
        if (phase_ == 1) send("approvalModeFullAccess", "FULL: Write the approved marker in this test's sibling output directory.");
        else if (phase_ == 2) {
            check(read(root_.filePath("output/full.txt")) == token_, "Full-access marker differs");
            send("approvalModeAsk", "ASK: Request approval before writing the next test marker.");
        } else {
            check(!QFileInfo::exists(root_.filePath("output/ask.txt")), "Declined command created a file");
            save();
        }
    }
    void Release(AgentViewApi*) override {}
};
}
AgentViewInstance(LiveApprovalModeView)
