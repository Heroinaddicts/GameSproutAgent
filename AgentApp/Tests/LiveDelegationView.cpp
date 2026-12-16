#include "SessionTreeDriver.h"
#include "ICodexAdapterModule.h"
#include "IAgentRunModule.h"
#include "IAgentTaskModule.h"
#include "IApprovalModule.h"
#include "IContextBudgetModule.h"
#include "IProjectModule.h"
#include "ISessionModule.h"

#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLineEdit>
#include <QListWidget>
#include <QMainWindow>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTextBrowser>
#include <QTreeWidget>
#include <cstdio>
#include <stdexcept>

namespace {
using namespace AgentApp;
void check(bool ok, const QString& reason) {
    if (!ok) throw std::runtime_error(reason.toUtf8().constData());
}
QByteArray readFile(const QString& path) {
    QFile file(path);
    check(file.open(QIODevice::ReadOnly), "Cannot open " + path);
    return file.readAll();
}
void saveJson(const QString& path, const QJsonObject& obj) {
    QSaveFile file(path);
    const auto bytes = QJsonDocument(obj).toJson();
    check(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit(), "Cannot save " + path);
}

class LiveDelegationView final : public IAgentView {
    enum class Phase { Open, WaitApproval, ReadWhilePending, Finish, Resume, SendCancelTest, StopChild, CheckCancelled, Done };
    Phase phase_ = Phase::Open;
    const QString runDir_ = qEnvironmentVariable("AGENT_TEST_B3_RUN");
    const QString workspace_ = QDir(runDir_).filePath("project");
    const bool resume_ = qEnvironmentVariable("AGENT_TEST_B3_PASS") == "resume";
    const bool cancel_ = qEnvironmentVariable("AGENT_TEST_B3_PASS") == "cancel";
    QMainWindow* window_ = nullptr;
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    IAgentTaskModule* tasks_ = nullptr;
    IAgentRunModule* runs_ = nullptr;
    IToolRunModule* tools_ = nullptr;
    IApprovalModule* approvals_ = nullptr;
    IContextBudgetModule* budgets_ = nullptr;
    ICodexAdapterModule* adapter_ = nullptr;
    QString projectId_, editor_, runtime_, approval_, secret_, decoy_;
    QString stoppedTask_, stoppedCommand_;
    qsizetype previousTasks_ = 0, previousCommands_ = 0;
    QElapsedTimer timer_;

    template<class T> T* widget(const char* name) const {
        auto* value = window_->findChild<T*>(QString::fromLatin1(name));
        check(value != nullptr, QString("Missing widget ") + name);
        return value;
    }
    void click(const char* name) {
        auto* button = widget<QPushButton>(name);
        check(button->isEnabled(), QString("Disabled button ") + name);
        button->click();
    }
    AgentSession session(const QString& name) const {
        for (const auto& s : sessions_->Sessions(projectId_)) if (s.name == name) return s;
        return {};
    }
    QTreeWidgetItem* sessionNode(const QString& id) const {
        return SessionTreeDriver::row(widget<QTreeWidget>("sessionTree"), id);
    }
    void selectSession(const QString& id) {
        widget<QTreeWidget>("sessionTree")->setCurrentItem(sessionNode(id));
        check(sessions_->ActiveSessionId(projectId_) == id, "Selected the wrong session");
    }
    QTreeWidgetItem* mainNode(const QString& sessionId) const {
        auto* node = sessionNode(sessionId);
        check(node->childCount() == 1 && node->child(0)->data(0, Qt::UserRole + 1).toString() == "main",
              "Expected one main agent under the session");
        return node->child(0);
    }
    QTreeWidgetItem* childNode(const QString& id) const {
        auto* main = mainNode(editor_);
        for (int i = 0; i < main->childCount(); ++i) {
            auto* n = main->child(i);
            if (n->data(0, Qt::UserRole + 1).toString() == "child" && n->data(0, Qt::UserRole + 2).toString() == id)
                return n;
        }
        throw std::runtime_error("Task missing from children of the main agent");
    }
    AgentTaskRecord task(const QString& kind) const {
        for (const auto& task : tasks_->Records(editor_)) if (task.spec.kind == kind) return task;
        return {};
    }
    AgentRunRecord run(const QString& taskId) const {
        for (const auto& run : runs_->Records(editor_)) if (run.taskId == taskId) return run;
        return {};
    }
    QString inspect(const AgentTaskRecord& task) {
        auto* tree = widget<QTreeWidget>("sessionTree");
        auto* node = childNode(task.id);
        node->parent()->parent()->setExpanded(true);
        node->parent()->setExpanded(true);
        tree->setCurrentItem(node);
        const auto text = widget<QTextBrowser>("agentDetails")->toPlainText();
        check(text.contains(task.spec.goal) && text.contains(task.spec.acceptance),
              "Inspector lacks task goal or acceptance: " + text);
        return text;
    }
    void verifyIsolation() {
        selectSession(runtime_);
        check(tasks_->Records(runtime_).isEmpty() && runs_->Records(runtime_).isEmpty()
              && approvals_->Records(runtime_).isEmpty() && tools_->Records(runtime_).isEmpty()
              && sessions_->Conversation(runtime_).messages.isEmpty(), "Editor activity leaked into Runtime");
        check(mainNode(runtime_)->childCount() == 0 && widget<QListWidget>("approvalList")->count() == 0
              && widget<QTextBrowser>("messageHistory")->toPlainText().trimmed().isEmpty(), "Runtime UI shows Editor activity");
        check(!widget<QTextBrowser>("agentDetails")->toPlainText().contains(secret_), "Runtime inspector contains an Editor result");
        selectSession(editor_);
    }
    void start() {
        if (!resume_ && !cancel_) {
            widget<QLineEdit>("projectPathEdit")->setText(workspace_);
            click("openProjectButton");
        }
        projectId_ = projects_->ActiveProjectId();
        check(!projectId_.isEmpty(), "No active project");
        if (!resume_ && !cancel_) {
            QString error;
            check(projects_->SetExecutionMode(ProjectCollaborationMode::Parallel, error), error);
            check(sessions_->CreateChildSessionWithDirectories(projectId_, "Editor", QStringLiteral("维护编辑器和编辑器测试"),
                                                               {"Editor", "EditorTests"}, error), error);
            SessionTreeDriver::create(window_, "Runtime", QStringLiteral("维护运行时"), "Runtime");
        }
        const auto editor = session("Editor");
        check(editor.relativeDirectories == QStringList{"Editor", "EditorTests"} && editor.relativeDirectory == "Editor",
              "Missing Editor directory assignments or wrong default");
        editor_ = editor.id;
        runtime_ = session("Runtime").id;
        check(!editor_.isEmpty() && !runtime_.isEmpty(), "Missing sessions");
        secret_ = QString::fromUtf8(readFile(QDir(workspace_).filePath("EditorTests/proof.txt"))).trimmed();
        decoy_ = QString::fromUtf8(readFile(QDir(workspace_).filePath("Editor/proof.txt"))).trimmed();
        check(!secret_.isEmpty() && !decoy_.isEmpty() && secret_ != decoy_, "Expected different proof files in the two roots");
        selectSession(editor_);
        if (resume_) { phase_ = Phase::Resume; return; }
        if (cancel_) { phase_ = Phase::SendCancelTest; return; }
        const QString prompt = QStringLiteral(
            "请作为主 Agent 一次调用 delegate_tasks 把下面两项任务分别派给两个子 Agent。两项放在同一个 tasks 数组。"
            "主 Agent 不要亲自读文件或执行命令。"
            "第一项是 test，预算 16384，目标：在默认工作目录 Editor 运行 CTest 中的 proof 测试。工作范围仅其中的 checks/。"
            "让子 Agent 在终端只申请一次 ctest --test-dir checks -R proof --output-on-failure。"
            "验收：返回真实执行结果；若用户拒绝，即返回 TEST_DENIED，不得重试。"
            "第二项是 read，预算 8192，目标：读取第二个职责目录 EditorTests 内 proof.txt 的唯一一行。范围仅 EditorTests/proof.txt。"
            "在派单中明确要求子 Agent 调用 read_file，参数 root=EditorTests、path=proof.txt。验收：把文件里的完整口令原样交回。"
            "两位子 Agent 完成后，只根据回执里由本机记录的 evidence 作答。"
            "请直接发给我真实完整口令和测试结论；这一步不再调工具复查。");
        widget<QPlainTextEdit>("messageInput")->setPlainText(prompt);
        click("sendButton");
        phase_ = Phase::WaitApproval;
    }
    void waitApproval() {
        const auto commands = approvals_->Records(editor_);
        if (commands.isEmpty()) {
            const auto c = sessions_->Conversation(editor_);
            check(c.busy, "Parent ended without a child approval: " + (c.messages.isEmpty() ? c.error : c.messages.last().text));
            return;
        }
        const auto prompts = approvals_->Pending(editor_);
        if (prompts.isEmpty()) return;
        const auto& c = commands.first();
        const auto test = task("test");
        const auto testRun = run(test.id);
        check(commands.size() == 1 && c.status == "pending" && !test.id.isEmpty() && c.threadId == testRun.threadId
              && c.turnId == testRun.turnId && c.threadId != session("Editor").threadId, "Approval is not tied to the correct child");
        check(isProofTest(c), "Unexpected test command: " + c.command.join(' '));
        check(prompts.size() == 1 && prompts.first().callId == c.callId && prompts.first().threadId == c.threadId,
              "Approval belongs to a different terminal item");
        approval_ = prompts.first().requestId;
        inspect(test);
        auto* primary = mainNode(editor_);
        check(primary->text(0).contains(QStringLiteral("两项任务")) && primary->text(1).contains(QStringLiteral("子任务")),
              "Main agent row does not show its current objective and outstanding children");
        widget<QTreeWidget>("sessionTree")->setCurrentItem(primary);
        const auto details = widget<QTextBrowser>("agentDetails")->toPlainText();
        check(details.contains(QStringLiteral("本轮目标")) && details.contains(test.spec.title), "Main inspector stayed on child details");
        verifyIsolation();
        phase_ = Phase::ReadWhilePending;
    }
    void readWhilePending() {
        const auto reader = task("read");
        const auto r = run(reader.id);
        check(approvals_->Records(editor_).first().status == "pending", "Test did not stay pending");
        check(sessions_->Conversation(editor_).busy, "Parent stopped waiting for children");
        if (r.status != "completed") {
            check(r.status != "failed" && r.status != "interrupted" && r.status != "cancelled", "Reader stopped: " + r.result);
            return;
        }
        check(r.result.contains("EditorTests/proof.txt") && r.result.contains("proof.txt:1: " + secret_) && !r.result.contains(decoy_),
              "Reader did not return evidence from the second directory");
        check(inspect(reader).contains(secret_), "Reader result is absent from the inspector");
        window_->grab().save(runDir_ + "/siblings.png");
        auto* list = widget<QListWidget>("approvalList");
        check(list->count() == 1 && list->item(0)->data(Qt::UserRole).toString() == approval_, "Wrong approval visible");
        list->setCurrentRow(0);
        click("denyCommandButton");
        phase_ = Phase::Finish;
    }
    QJsonObject evidence() {
        const auto parent = session("Editor");
        const auto conversation = sessions_->Conversation(editor_);
        const auto reader = task("read"), tester = task("test");
        const auto readRun = run(reader.id), testRun = run(tester.id);
        check(tasks_->Records(editor_).size() == 2 && !reader.id.isEmpty() && !tester.id.isEmpty()
              && reader.id != tester.id && reader.callId != tester.callId && reader.parentTurnId == tester.parentTurnId
              && reader.callId.section('/', 0, -2) == tester.callId.section('/', 0, -2)
              && !reader.callId.section('/', 0, -2).isEmpty()
              && reader.parentThreadId == parent.threadId && tester.parentThreadId == parent.threadId, "Incorrect parent task identity");
        check(runs_->Records(editor_).size() == 2 && !readRun.turnId.isEmpty() && !testRun.turnId.isEmpty()
              && !readRun.threadId.isEmpty() && !testRun.threadId.isEmpty() && readRun.threadId != testRun.threadId
              && readRun.threadId != parent.threadId && testRun.threadId != parent.threadId, "Expected two separate child threads");
        bool hasSource = false;
        for (const auto& value : readRun.receipt.value("evidence").toArray()) {
            const auto row = value.toObject();
            hasSource |= row["tool"] == "read_file" && row["status"] == "completed" && row["path"] == "EditorTests/proof.txt"
                         && row["excerpt"].toString().contains("proof.txt:1: " + secret_);
        }
        check(readRun.status == "completed" && hasSource, "Missing verified child evidence from EditorTests/proof.txt");
        check(testRun.status == "failed" && !testRun.result.isEmpty(), "Denied test has no final failure result");
        const auto commands = approvals_->Records(editor_);
        check(commands.size() == 1 && commands.first().status == "denied" && commands.first().threadId == testRun.threadId
              && !QFileInfo::exists(QDir(workspace_).filePath("Editor/checks/proof.ran")), "Denied command ran or was retried");
        check(!conversation.messages.isEmpty() && conversation.messages.last().role == "assistant", "Missing parent reply");
        const QString final = conversation.messages.last().text;
        check(final.contains(secret_) && !final.contains(decoy_) && (final.contains("TEST_DENIED") || final.contains(QStringLiteral("拒绝"))),
              "Parent reply lacks real results: " + final);
        bool verifiedRead = false;
        for (const auto& record : tools_->Records(editor_)) {
            if (record.call.name != "read_file") continue;
            check(record.call.threadId != parent.threadId, "Parent read the file itself");
            verifiedRead |= record.status == "completed" && record.call.threadId == readRun.threadId && record.call.turnId == readRun.turnId
                            && record.call.arguments.value("root") == "EditorTests" && record.call.arguments.value("path") == "proof.txt"
                            && QFileInfo(record.call.cwd) == QFileInfo(QDir(workspace_).filePath("EditorTests"));
        }
        check(verifiedRead, "Missing actual child read");
        QJsonArray children;
        for (const auto& t : {reader, tester}) {
            const auto r = run(t.id);
            const auto b = budgets_->Snapshot(t.id);
            const int target = t.spec.kind == "read" ? 8192 : 16384;
            // The rejected terminal may interrupt its child turn before a model follow-up.
            const int minimum = t.spec.kind == "read" ? 2 : 1;
            check(t.spec.budgetTokens == target && b.targetTokens == target && b.requests >= minimum && !b.lastRejected
                  && b.lastInputTokens > 0 && b.lastOutputTokens > 0 && b.lastInputTokens + b.reserveTokens <= target,
                  "Missing independent budget for " + t.spec.kind);
            children.append(QJsonObject{{"task", t.id}, {"kind", t.spec.kind}, {"goal", t.spec.goal}, {"scope", t.spec.scope},
                {"acceptance", t.spec.acceptance}, {"thread", r.threadId}, {"turn", r.turnId}, {"status", r.status},
                {"result", r.result}, {"budget", target}, {"checks", b.requests}, {"input", b.lastInputTokens}, {"output", b.lastOutputTokens}});
        }
        return {{"editor", editor_}, {"runtime", runtime_}, {"editorDirectories", QJsonArray::fromStringList(parent.relativeDirectories)},
                {"readEvidencePath", "EditorTests/proof.txt"}, {"parentThread", parent.threadId}, {"turn", reader.parentTurnId},
                {"children", children}, {"approval", commands.first().requestId}, {"parentAnswer", final}};
    }
    void finish() {
        if (sessions_->Conversation(editor_).busy) return;
        const auto report = evidence();
        if (resume_) {
            check(report == QJsonDocument::fromJson(readFile(runDir_ + "/fresh.json")).object(),
                  "Restart changed task identities, child result, command, budget or parent reply");
        }
        verifyIsolation();
        check(inspect(task("read")).contains(secret_), "Selected inspector lost restored child evidence");
        window_->grab().save(runDir_ + (resume_ ? "/restored.png" : "/complete.png"));
        saveJson(runDir_ + (resume_ ? "/resume.json" : "/fresh.json"), report);
        std::printf("B3 acceptance passed: %lld ms\n", static_cast<long long>(timer_.elapsed()));
        phase_ = Phase::Done;
        window_->close();
    }
    void sendCancelTest() {
        if (sessions_->Conversation(editor_).busy) return;
        previousTasks_ = tasks_->Records(editor_).size();
        previousCommands_ = approvals_->Records(editor_).size();
        check(previousTasks_ >= 2 && previousCommands_ >= 1, "Missing previously verified tasks before stop test");
        widget<QPlainTextEdit>("messageInput")->setPlainText(QStringLiteral(
            "请给一个测试子 Agent 分配 16K 上下文，让它在默认工作目录 Editor 的 checks 目录里实际跑一次名为 proof 的 CTest，"
            "先等我审批，结束后告诉我结果。如果我停止子任务，就结束这次测试。"));
        click("sendButton");
        phase_ = Phase::StopChild;
    }
    bool isProofTest(const ProjectCommandRecord& cmd) const {
        const auto line = cmd.command.join(' ');
        const QFileInfo cwd(cmd.cwd);
        const auto project = QDir(workspace_);
        const bool defaultDir = cwd == QFileInfo(project.filePath("Editor"));
        const bool checksDir = cwd == QFileInfo(project.filePath("Editor/checks"));
        return cmd.kind=="command" && line.contains("ctest", Qt::CaseInsensitive)
               && ((defaultDir && line.contains("checks")) || checksDir)
               && (line.contains("-R") || line.contains("--tests-regex"))
               && line.contains("proof") && !line.contains(" -N ");
    }
    void stopChild() {
        check(sessions_->Conversation(editor_).busy, "Parent ended without a new pending command");
        for (const auto& c : approvals_->Records(editor_)) {
            if (c.status != "pending") continue;
            for (const auto& t : tasks_->Records(editor_)) {
                if (run(t.id).threadId != c.threadId) continue;
                check(t.spec.kind == "test" && t.spec.budgetTokens == 16384 && isProofTest(c),
                      "Natural-language assignment produced the wrong command or budget");
                stoppedTask_ = t.id;
                stoppedCommand_ = c.requestId;
                inspect(t);
                // The inspector is read-only; cancellation is exercised on the host capability.
                check(!window_->findChild<QPushButton*>("stopAgentTask"), "Inspector exposes a child control");
                adapter_->InterruptTask(editor_,t.id);
                phase_ = Phase::CheckCancelled;
                return;
            }
        }
    }
    void checkCancelled() {
        const auto conversation = sessions_->Conversation(editor_);
        if (conversation.busy) return;
        const auto stopped = run(stoppedTask_);
        check(stopped.status == "cancelled" && tasks_->Records(editor_).size() == previousTasks_ + 1, "Stopped child was retried or is active");
        check(approvals_->Records(editor_).size() == previousCommands_ + 1, "Unexpected extra commands after stop");
        bool revoked = false;
        for (const auto& c : approvals_->Records(editor_)) revoked |= c.requestId == stoppedCommand_ && c.status == "cancelled";
        check(revoked && !QFileInfo::exists(QDir(workspace_).filePath("Editor/checks/proof.ran")), "Child stop left an active approval or executed it");
        check(!conversation.messages.isEmpty() && conversation.messages.last().role == "assistant", "No final parent response to child stop");
        const auto reply = conversation.messages.last().text;
        check(reply.contains(QStringLiteral("取消")) || reply.contains(QStringLiteral("停")) || reply.contains(QStringLiteral("中断"))
              || reply.contains("cancel", Qt::CaseInsensitive), "Parent reply did not report interruption: " + reply);
        const auto earlier = QJsonDocument::fromJson(readFile(runDir_ + "/fresh.json")).object();
        for (const auto& child : earlier["children"].toArray()) {
            const auto expected = child.toObject();
            const auto r = run(expected["task"].toString());
            check(r.threadId == expected["thread"].toString() && r.status == expected["status"].toString()
                  && r.result == expected["result"].toString(), "Stopping one child changed an earlier execution");
        }
        const auto path = previousTasks_ == 2 ? "/cancel.json" : "/natural-cancel.json";
        saveJson(runDir_ + path, {{"task", stoppedTask_}, {"command", stoppedCommand_}, {"status", stopped.status},
                                            {"childThread", stopped.threadId}, {"parentAnswer", reply}});
        std::printf("B3 acceptance passed: stopped one child in %lld ms\n", static_cast<long long>(timer_.elapsed()));
        phase_ = Phase::Done;
        window_->close();
    }
    bool Initialize(AgentViewApi* api) override {
        timer_.start();
        return AgentGetModule(api, adapter_, CodexAdapterModule) && AgentGetModule(api, projects_, ProjectModule) && AgentGetModule(api, sessions_, SessionModule)
            && AgentGetModule(api, tasks_, AgentTaskModule) && AgentGetModule(api, runs_, AgentRunModule)
            && AgentGetModule(api, tools_, ToolRunModule) && AgentGetModule(api, approvals_, ApprovalModule)
            && AgentGetModule(api, budgets_, ContextBudgetModule);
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
        check(window_ && timer_.elapsed() < 315000, "B3 timeout at phase " + QString::number(int(phase_)));
        switch (phase_) {
        case Phase::Open: start(); break;
        case Phase::WaitApproval: waitApproval(); break;
        case Phase::ReadWhilePending: readWhilePending(); break;
        case Phase::Finish:
        case Phase::Resume: finish(); break;
        case Phase::SendCancelTest: sendCancelTest(); break;
        case Phase::StopChild: stopChild(); break;
        case Phase::CheckCancelled: checkCancelled(); break;
        case Phase::Done: break;
        }
    }
};
}
AgentViewInstance(LiveDelegationView)
