#include "SessionTreeDriver.h"
#include "IApprovalModule.h"
#include "IContextBudgetModule.h"
#include "IProjectModule.h"
#include "IModelSettings.h"
#include "ISessionModule.h"

#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMainWindow>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTextBrowser>
#include <QTreeWidget>
#include <algorithm>
#include <stdexcept>

namespace {
using namespace AgentApp;
void check(bool ok, const QString& reason) {
    if (!ok) throw std::runtime_error(reason.toUtf8().constData());
}
QByteArray fileContents(const QString& path) {
    QFile file(path);
    check(file.open(QIODevice::ReadOnly), "Cannot open " + path);
    return file.readAll();
}

class LiveCommandBudgetView final : public IAgentView {
    enum class Phase { Open, Send, Pending, Decision, AwaitStart, WaitForTurn, Oversize, Recover, Restored, Done };
    Phase phase_ = Phase::Open;
    const QString run_ = qEnvironmentVariable("AGENT_B2_TEST_RUN");
    const QString root_ = QDir(run_).filePath("project");
    const QString expected_ = qEnvironmentVariable("AGENT_B2_TEST_TOKEN");
    const bool resume_ = qEnvironmentVariable("AGENT_B2_TEST_PASS") == "resume";
    const QStringList scripts_{"allowed.cmake", "denied.cmake", "cancelled.cmake", "slow.cmake", "fails.cmake"};
    int attempt_ = 0;
    QElapsedTimer elapsed_, delay_;
    QMainWindow* window_ = nullptr;
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    IApprovalModule* approvals_ = nullptr;
    IContextBudgetModule* budgets_ = nullptr;
    QString project_, editor_, runtime_, promptId_;
    QStringList requestIds_;
    int requestsBefore_ = 0;
    QJsonArray measurements_;
    QString oversizeText_, recoveryThread_;
    bool resentLongInput_ = false;
    QString owner(int index) const { return index == 1 || index == 4 ? runtime_ : editor_; }
    QString session() const { return owner(attempt_); }

    template<typename T> T* widget(const char* name) const {
        auto* result = window_->findChild<T*>(QString::fromLatin1(name));
        check(result, QString("Missing UI control ") + name);
        return result;
    }
    bool exists(const QString& name) const { return QFileInfo::exists(QDir(root_).filePath(name)); }
    void verifyEffects() const {
        check(!exists("denied.ran") && !exists("cancelled.ran"), "An unapproved command ran");
        check(!exists("slow.finished"), "Stopped process reached the end of the script");
        if (exists("allowed.count")) {
            check(fileContents(QDir(root_).filePath("allowed.count")).trimmed() == "once", "Approved command ran twice");
        }
    }
    void selectSession(const QString& id) {
        auto* tree = widget<QTreeWidget>("sessionTree");
        tree->setCurrentItem(SessionTreeDriver::row(tree, id));
        check(sessions_->ActiveSessionId(project_) == id, "Wrong selected session");
    }
    QTextBrowser* openTimeline(const QString& id) {
        auto* tree=widget<QTreeWidget>("sessionTree");
        auto* item=SessionTreeDriver::row(tree,id)->child(0);
        check(item,"Missing primary agent");
        tree->setCurrentItem(item);
        tree->itemClicked(item,0);
        auto* timeline=widget<QTextBrowser>("agentTimeline");
        check(timeline->isVisibleTo(window_) && sessions_->ActiveSessionId(project_)==id,"Wrong command timeline");
        return timeline;
    }
    QString getSession(const QString& name) const {
        for (const auto& row : sessions_->Sessions(project_)) if (row.name == name) return row.id;
        return {};
    }
    QString editorThread() const {
        for (const auto& row : sessions_->Sessions(project_)) if (row.id == editor_) return row.threadId;
        return {};
    }
    void createSession(const QString& name) {
        SessionTreeDriver::create(window_, name);
        check(!getSession(name).isEmpty(), "Could not create " + name);
    }
    void send(const QString& text) {
        widget<QPlainTextEdit>("messageInput")->setPlainText(text);
        auto* button = widget<QPushButton>("sendButton");
        check(button->isEnabled(), "Send is disabled");
        button->click();
    }
    void selectRecord(const char* listName, const QString& request) {
        auto* list = widget<QListWidget>(listName);
        for (int i = 0; i < list->count(); ++i) {
            if (list->item(i)->data(Qt::UserRole).toString() == request) {
                list->setCurrentRow(i);
                return;
            }
        }
        check(false, QString("Missing %1 record %2").arg(listName, request));
    }
    ProjectCommandRecord recordFor(const QString& id, const QString& request) const {
        for (const auto& r : approvals_->Records(id)) if (r.requestId == request) return r;
        throw std::runtime_error("Command record not found");
    }
    void click(const char* name) {
        auto* button = widget<QPushButton>(name);
        check(button->isEnabled(), QString("Disabled button ") + name);
        button->click();
    }
    void requestCommand() {
        selectSession(session());
        requestsBefore_ = budgets_->Snapshot(session()).requests;
        const QString instruction = QStringLiteral("请在当前项目根目录用终端仅运行一次 cmake -P %1。"
            "不要先读取文件。等工具的执行结果后再用一行回复，复述真实输出；如果拒绝或取消请直接结束，不要重试。");
        send(instruction.arg(scripts_[attempt_]));
        phase_ = Phase::Pending;
    }
    void pending() {
        const auto state = sessions_->Conversation(session());
        const auto records = approvals_->Records(session());
        for (const auto& p : approvals_->Pending(session())) {
            const auto match = std::find_if(records.cbegin(), records.cend(), [&](const auto& command) {
                return command.threadId == p.threadId && command.turnId == p.turnId && command.callId == p.callId;
            });
            check(match != records.cend(), "Pending terminal request has no command item");
            const auto& r = *match;
            if (requestIds_.contains(r.requestId)) continue;
            // Only click "allow" for the generated fixture script, including a native shell's command wrapper.
            auto line = QDir::fromNativeSeparators(p.command.join(' ')).trimmed();
            static const QRegularExpression shell(QStringLiteral(R"rx(^(?:"[^"]*/(?:pwsh|powershell|cmd)\.exe"|(?:pwsh|powershell|cmd)(?:\.exe)?)\s+(?:-Command|/c)\s+)rx"),
                                                  QRegularExpression::CaseInsensitiveOption);
            line.remove(shell);
            if (line.size() > 1 && (line.front() == '\'' || line.front() == '"') && line.front() == line.back())
                line = line.sliced(1, line.size() - 2);
            const QRegularExpression expected(QStringLiteral(R"rx(^cmake(?:\.exe)?\s+-P\s+(['"]?)(?:\./)?%1\1$)rx")
                                              .arg(QRegularExpression::escape(scripts_[attempt_])), QRegularExpression::CaseInsensitiveOption);
            check(r.kind=="command" && expected.match(line).hasMatch(),
                  "Unexpected command: " + r.command.join(' '));
            check(r.sessionId == session() && QFileInfo(r.cwd) == QFileInfo(root_) && !r.threadId.isEmpty()
                  && !r.turnId.isEmpty() && !r.callId.isEmpty(), "Missing command identity or incorrect cwd");
            requestIds_.append(r.requestId);
            promptId_ = p.requestId;
            selectRecord("approvalList", promptId_);
            const auto details = widget<QPlainTextEdit>("approvalDetails")->toPlainText();
            check(details.contains(scripts_[attempt_]) && QDir::fromNativeSeparators(details).contains(root_),
                  "Approval did not show command and working directory: " + details);
            check(widget<QLabel>("approvalScope")->isVisibleTo(window_) &&
                  widget<QLabel>("approvalScope")->text().contains(QStringLiteral("项目外")),
                  "Native approval scope was hidden");
            const auto* row = widget<QTreeWidget>("sessionTree")->currentItem();
            check(row && row->text(1).contains(QStringLiteral("审批")), "Session tree did not show pending approval");
            const auto other = session() == editor_ ? runtime_ : editor_;
            for (const auto& foreign : approvals_->Records(other))
                check(foreign.requestId != r.requestId, "Approval was assigned to another session");
            QString error;
            check(!approvals_->Decide(other, promptId_, true, error) && !error.isEmpty(),
                  "A different session could approve a pending request");
            selectSession(other);
            check(widget<QListWidget>("approvalList")->count() == 0 && !widget<QPushButton>("approveCommandButton")->isEnabled(),
                  "Approval UI leaked a pending request into another session");
            check(!openTimeline(other)->toPlainText().contains(scripts_[attempt_]),
                  "Command timeline mixed two sessions");
            selectSession(session());
            selectRecord("approvalList", promptId_);
            delay_.restart();
            phase_ = Phase::Decision;
            return;
        }
        check(state.busy, "Turn ended without requesting approval: " + (state.messages.isEmpty() ? state.error : state.messages.last().text));
    }
    void decide() {
        if (delay_.elapsed() < 350) return;
        check(recordFor(session(), requestIds_.last()).status == "pending", "Request did not stay pending");
        check(attempt_ != 0 || !exists("allowed.count"), "Command started before approval");
        if (attempt_ == 0) window_->grab().save(run_ + "/pending.png");
        if (attempt_ == 1) click("denyCommandButton");
        else if (attempt_ == 2) click("interruptButton");
        else click("approveCommandButton");
        if (attempt_ != 2) {
            QString error;
            check(!approvals_->Decide(session(), promptId_, true, error),
                  "The same decision could execute a second time");
        }
        phase_ = attempt_ == 3 ? Phase::AwaitStart : Phase::WaitForTurn;
    }
    void verifyRecord(int index) {
        const QStringList statuses{"completed", "denied", "cancelled", "cancelled", "failed"};
        const auto id = owner(index);
        const auto r = recordFor(id, requestIds_[index]);
        check(r.status == statuses[index], "Unexpected final command state: " + r.status + " / " + r.output);
        if (index == 0) {
            check(exists("allowed.count") && r.exitCode && *r.exitCode == 0 && r.output.contains(expected_),
                  "Missing real output or exit code for the approved command");
            auto* timeline=openTimeline(id);
            auto* picker=widget<QComboBox>("workbenchTurn");
            const auto at=picker->findData(r.turnId);
            check(at>=0,"Approved command turn missing");
            picker->setCurrentIndex(at);
            check(QMetaObject::invokeMethod(picker,"activated",Qt::DirectConnection,Q_ARG(int,at)),
                  "Cannot select approved command turn");
            const auto command=timeline->document()->find(scripts_[index]);
            const auto result=timeline->document()->find(expected_,command);
            check(command.currentTable() && result.currentTable()==command.currentTable() &&
                  timeline->toPlainText().contains(QStringLiteral("退出码 0")),
                  "Timeline did not show the approved command with its own output");
            selectSession(id);
            const auto state = sessions_->Conversation(editor_);
            bool returnedToModel = false;
            for (const auto& m : state.messages) returnedToModel |= m.role == "assistant" && m.text.contains(expected_);
            check(returnedToModel, "Codex did not return the command result to Qwen");
        }
        if (index == 4) {
            check(r.exitCode && *r.exitCode != 0 && r.output.contains("B2_EXPECTED_NONZERO"),
                  "Non-zero exit and stderr were not preserved");
        }
    }
    void setBudget(int tokens) {
        auto* models = dynamic_cast<IModelSettings*>(projects_);
        check(models, "Missing model registry");
        const auto id = QStringLiteral("fixture-%1").arg(tokens);
        auto settings = models->ModelSettings();
        QString error;
        if (std::none_of(settings.profiles.cbegin(), settings.profiles.cend(), [&](const auto& p) { return p.id == id; })) {
            auto profile = models->ActiveModel();
            profile.id = id;
            profile.contextWindow = tokens;
            settings.profiles.append(profile);
            check(models->SaveModelSettings(settings, error), error);
        }
        check(sessions_->SetModelProfile(sessions_->ActiveSessionId(project_), id, error), error);
    }
    void measureBudget(int target) {
        const auto b = budgets_->Snapshot(session());
        // Codex can end the turn immediately when the user declines the terminal command.
        const int minimum = sessions_->Conversation(session()).interrupted && attempt_ == 1 ? 1 : 2;
        check(b.effectiveTokens == target && b.requests >= requestsBefore_ + minimum && !b.lastRejected,
              "Missing budget enforcement on the model requests made by this turn");
        check(b.lastInputTokens > 0 && b.reserveTokens > 0 && b.lastInputTokens + b.reserveTokens <= target,
              "Input exceeds the selected budget with the output reserve");
        check(b.lastOutputTokens > 0 && !widget<QLabel>("contextUsage")->text().isEmpty(),
              "Missing measured model usage or Qt usage display");
        measurements_.append(QJsonObject{{"target", target}, {"session", session()}, {"checks", b.requests - requestsBefore_},
            {"lastInput", b.lastInputTokens}, {"lastOutput", b.lastOutputTokens}, {"reserve", b.reserveTokens}});
    }
    void tryOversize() {
        selectSession(editor_);
        requestsBefore_ = budgets_->Snapshot(editor_).requests;
        recoveryThread_ = editorThread();
        check(!recoveryThread_.isEmpty(), "Missing originally bound thread");
        oversizeText_ = QStringLiteral("以下是上下文预算验收用的数据。\n");
        for (int i = 0; i < 1650; ++i) oversizeText_ += QStringLiteral(" term%1").arg(i);
        oversizeText_ += QStringLiteral("\n只需回答 BUDGET-%1，勿调用工具。").arg(expected_);
        send(oversizeText_);
        phase_ = Phase::Oversize;
    }
    void finish() {
        QJsonArray evidence;
        for (const auto& id : {editor_, runtime_}) {
            for (const auto& r : approvals_->Records(id)) {
                check(!r.requestId.isEmpty() && r.sessionId == id, "Restored command identity invalid");
                evidence.append(QJsonObject{{"request", r.requestId}, {"session", id}, {"turn", r.turnId},
                    {"command", QJsonArray::fromStringList(r.command)}, {"status", r.status},
                    {"exit", r.exitCode ? QJsonValue(*r.exitCode) : QJsonValue(QJsonValue::Null)}, {"output", r.output}});
            }
        }
        QJsonObject result{{"commands", evidence}, {"requestIds", QJsonArray::fromStringList(requestIds_)},
                           {"budgetMeasurements", measurements_}};
        QSaveFile report(run_ + (resume_ ? "/resume.json" : "/fresh.json"));
        const auto bytes = QJsonDocument(result).toJson();
        check(report.open(QIODevice::WriteOnly) && report.write(bytes) == bytes.size() && report.commit(), "Cannot save result");
        window_->grab().save(run_ + (resume_ ? "/restored.png" : "/conversation.png"));
        std::printf("B2 acceptance passed: %lld ms\n", static_cast<long long>(elapsed_.elapsed()));
        phase_ = Phase::Done;
        window_->close();
    }
    bool Initialize(AgentViewApi* api) override {
        elapsed_.start();
        return AgentGetModule(api, projects_, ProjectModule) && AgentGetModule(api, sessions_, SessionModule)
            && AgentGetModule(api, approvals_, ApprovalModule) && AgentGetModule(api, budgets_, ContextBudgetModule);
    }
    bool Launch(AgentViewApi*) override { return true; }
    void LaunchFinished(AgentViewApi*) override {
        for (auto* top : QApplication::topLevelWidgets()) if ((window_ = qobject_cast<QMainWindow*>(top))) {
            window_->setAttribute(Qt::WA_DontShowOnScreen);
            break;
        }
    }
    void Release(AgentViewApi*) override {}
    void Update(AgentViewApi*) override {
        if (phase_ == Phase::Done) return;
        check(window_ && elapsed_.elapsed() < 400000, "B2 timed out, phase=" + QString::number(int(phase_))
              + " command=" + QString::number(attempt_));
        verifyEffects();
        if (phase_ == Phase::Open) {
            if (!resume_) {
                widget<QLineEdit>("projectPathEdit")->setText(root_);
                click("openProjectButton");
            }
            project_ = projects_->ActiveProjectId();
            check(!project_.isEmpty(), "Missing project");
            if (!resume_) { createSession("Editor"); createSession("Runtime"); }
            editor_ = getSession("Editor");
            runtime_ = getSession("Runtime");
            check(!editor_.isEmpty() && !runtime_.isEmpty(), "Sessions missing");
            selectSession(editor_);
            if (resume_) {
                const auto prior = QJsonDocument::fromJson(fileContents(run_ + "/fresh.json")).object();
                for (const auto& id : prior["requestIds"].toArray()) requestIds_.append(id.toString());
                phase_ = Phase::Restored;
            } else {
                selectSession(runtime_);
                setBudget(131072);
                selectSession(editor_);
                setBudget(8192);
                phase_ = Phase::Send;
            }
            return;
        }
        if (phase_ == Phase::Restored) {
            if (sessions_->Conversation(editor_).busy) return;
            check(requestIds_.size() == scripts_.size(), "Stored request identities missing");
            for (const auto& s : sessions_->Sessions(project_)) {
                if (s.id == editor_) check(s.modelProfileId == "fixture-8192", "Editor lost its model");
                if (s.id == runtime_) check(s.modelProfileId == "fixture-131072", "Runtime lost its model");
            }
            for (int i = 0; i < scripts_.size(); ++i) verifyRecord(i);
            finish();
        } else if (phase_ == Phase::Send) requestCommand();
        else if (phase_ == Phase::Pending) pending();
        else if (phase_ == Phase::Decision) decide();
        else if (phase_ == Phase::AwaitStart && exists("slow.started") &&
                 recordFor(editor_, requestIds_.last()).status == "running") {
            click("interruptButton");
            delay_.restart();
            phase_ = Phase::WaitForTurn;
        } else if (phase_ == Phase::WaitForTurn) {
            if (sessions_->Conversation(session()).busy || (attempt_ == 3 && delay_.elapsed() < 5500)) return;
            verifyRecord(attempt_);
            if (attempt_ < 2) measureBudget(attempt_ == 0 ? 8192 : 131072);
            if (++attempt_ < scripts_.size()) phase_ = Phase::Send;
            else tryOversize();
        } else if (phase_ == Phase::Oversize && !sessions_->Conversation(editor_).busy) {
            const auto b = budgets_->Snapshot(editor_);
            check(b.lastRejected && b.requests > requestsBefore_ && b.lastDecision.contains(QStringLiteral("超出输入预算")),
                  "Oversized input did not trigger an explicit budget refusal: " + b.lastDecision);
            check(approvals_->Records(editor_).size() == 3, "Budget refusal caused an additional command");
            measurements_.append(QJsonObject{{"target", b.effectiveTokens}, {"rejected", true}, {"reason", b.lastDecision},
                {"input", b.lastInputTokens}});
            setBudget(16384);
            requestsBefore_ = b.requests;
            send(QStringLiteral("现在已经提高预算。请只回复 BUDGET-%1，勿调用工具。").arg(expected_));
            phase_ = Phase::Recover;
        } else if (phase_ == Phase::Recover && !sessions_->Conversation(editor_).busy) {
            const auto b = budgets_->Snapshot(editor_);
            const auto state = sessions_->Conversation(editor_);
            check(editorThread() == recoveryThread_ && b.effectiveTokens == 16384 && !b.lastRejected
                  && b.requests > requestsBefore_ && !state.messages.isEmpty(),
                  "Raising the budget did not recover the same thread: " + b.lastDecision);
            check(state.messages.last().role == "assistant" && state.messages.last().text.contains("BUDGET-" + expected_),
                  "Missing real model reply after raising the budget");
            if (b.lastInputTokens + 2048 + 8 <= 8192 && !resentLongInput_) {
                // Some Codex versions discard rejected input. Re-submit under the new cap.
                resentLongInput_ = true;
                requestsBefore_ = b.requests;
                send(oversizeText_);
                return;
            }
            check(b.lastInputTokens + 2048 + 8 > 8192 && b.lastInputTokens + b.reserveTokens + 8 <= 16384,
                  "The larger budget did not admit a request above the 8K input allowance");
            measurements_.append(QJsonObject{{"target", b.effectiveTokens}, {"thread", recoveryThread_}, {"lastInput", b.lastInputTokens},
                {"reserve", b.reserveTokens}, {"lastOutput", b.lastOutputTokens}, {"resent", resentLongInput_}});
            setBudget(8192);
            finish();
        }
    }
};
}
AgentViewInstance(LiveCommandBudgetView)
