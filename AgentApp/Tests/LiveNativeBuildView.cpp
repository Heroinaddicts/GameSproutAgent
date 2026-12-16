#include "IApprovalModule.h"
#include "IProjectModule.h"
#include "ISessionModule.h"

#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QListWidget>
#include <QMainWindow>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <algorithm>
#include <cstdio>
#include <stdexcept>

namespace {
using namespace AgentApp;
void check(bool ok, const QString& message) {
    if (!ok) throw std::runtime_error(message.toUtf8().constData());
}

QByteArray readFile(const QString& path, qint64 limit) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    return file.read(limit);
}

bool fixtureInspection(const QString& command) {
    // Qwen occasionally verifies the executable a second time with a PowerShell
    // pipeline or an if/else expression. Only allow known read-only verbs,
    // fixture-local paths and the properties of the generated file.
    static const QSet<QString> words{
        "get-item", "get-childitem", "test-path", "resolve-path", "select-object",
        "format-list", "format-table", "write-output", "echo", "if", "else",
        "-literalpath", "-path", "-leaf", "-pathtype", "leaf", "-property", "-expandproperty",
        "fullname", "length", "name", "exists", ".fullname", ".length", ".exists",
        "true", "false", "missing", "found", ".", "out", "target/release",
        "out/native_fixture.exe", "target/release/native_fixture.exe"
    };
    static const QRegularExpression separators(QStringLiteral(R"([\s(){}|,;]+)"));
    const auto tokens = command.toLower().split(separators, Qt::SkipEmptyParts);
    return !tokens.isEmpty() && std::all_of(tokens.cbegin(), tokens.cend(), [](QString token) {
        if (token.startsWith("./")) token.remove(0,2);
        return words.contains(token);
    });
}

// Only approve local toolchain operations on these generated projects. Check
// the displayed shell payload before using the real human-approval buttons.
bool fixtureCommand(QString text, QString cwd) {
    cwd.replace('\\', '/');
    text.replace("\\\\", "/");
    // Codex escapes the quotes around this absolute path when rendering the PowerShell invocation.
    const auto quotedArtifact = QStringLiteral(R"(& \"%1/out/native_fixture.exe\")").arg(cwd);
    text.replace(quotedArtifact, QStringLiteral("& ./out/native_fixture.exe"), Qt::CaseInsensitive);
    text.replace('\\', '/');
    text.replace(cwd, ".", Qt::CaseInsensitive);
    static const QRegularExpression shell(QStringLiteral(R"(^(?:"[^"]+/(?:pwsh|powershell|cmd)\.exe"|(?:pwsh|powershell|cmd)(?:\.exe)?)\s+(?:-NoProfile\s+)?(?:-Command|/c)\s+)"),
                                          QRegularExpression::CaseInsensitiveOption);
    text.remove(shell);
    text = text.trimmed();
    if (text.size() > 1 && (text.front() == '\'' || text.front() == '"') && text.back() == text.front())
        text = text.sliced(1, text.size()-2);
    text.remove('\'').remove('"');
    if (fixtureInspection(text)) return true;
    text.remove(QRegularExpression(QStringLiteral(R"(\s+2>&1(?=\s*(?:;|$)))")));
    static const auto patterns = [] {
        const QStringList commands{
            QStringLiteral(R"(cmake(?:\.exe)?\s+(?:(?:-S\s+\.|(?:-B|--build)\s+(?:\./)?(?:out/)?build(?:/release)?|-G\s+Visual Studio \d{2} \d{4}|-A\s+ARM64|--config\s+Release|--version|-DCMAKE_BUILD_TYPE=Release|--parallel(?:\s+\d+)?)\s*)+)"),
            QStringLiteral(R"(cargo(?:\.exe)?\s+(?:build|run|check|fetch|--version)(?:\s+(?:--release|--offline|--locked|--quiet|-q|--message-format(?:=|\s)(?:short|human)))*(?:\s*(?:2>&1\s*)?\|\s*Select-Object\s+-(?:First|Last)\s+[1-9][0-9]{0,3})?)"),
            // A standalone interpolated string is also output by PowerShell.
            QStringLiteral(R"((?:(?:echo|Write-Output|Write-Host)\s+)?(?:EXIT(?:_?CODE)?[:=])?\$LASTEXITCODE)"),
            QStringLiteral(R"(exit\s+\$LASTEXITCODE)"),
            QStringLiteral(R"(rustc(?:\.exe)?\s+--version)"),
            QStringLiteral(R"((?:&\s*)?(?:\./)?(?:out|target/(?:release|debug))/native_fixture\.exe)"),
            QStringLiteral(R"((?:Get-ChildItem|ls|dir|Get-Location|pwd|Get-Content|cat|type|Get-Command|Get-Item|Test-Path|Resolve-Path)(?:\s+(?:\.|-\w+|\*|(?:\./)?[a-z0-9_][a-z0-9_./-]*))*)"),
            QStringLiteral(R"(\(Get-Item\s+(?:\./)?(?:out|target/release)/native_fixture\.exe\)\.(?:Length|FullName))"),
            QStringLiteral(R"(where(?:\.exe)?(?:\s+(?:cargo|rustc|cmake|cl|ninja|msbuild)(?:\.exe)?)+)")
        };
        QList<QRegularExpression> expressions;
        for (const auto& command : commands)
            expressions.emplaceBack(QRegularExpression::anchoredPattern(command), QRegularExpression::CaseInsensitiveOption);
        return expressions;
    }();
    const auto parts = text.split(QRegularExpression(QStringLiteral(R"(\s*(?:&&|;)\s*)")), Qt::SkipEmptyParts);
    if (parts.isEmpty() || text.contains("..") || text.contains("//")) return false;
    for (const auto& part : parts) {
        if (std::none_of(patterns.cbegin(), patterns.cend(), [&](const auto& pattern) { return pattern.match(part.trimmed()).hasMatch(); }))
            return false;
    }
    return true;
}

bool cargoBuild(const QString& command) {
    static const QRegularExpression pattern(QStringLiteral(R"(\bcargo(?:\.exe)?\s+(?:build|run|check)\b)"),
                                            QRegularExpression::CaseInsensitiveOption);
    return pattern.match(command).hasMatch();
}

class LiveNativeBuildView final : public IAgentView {
    const QString dir_ = qEnvironmentVariable("AGENT_TEST_NATIVE_DIR");
    const QStringList kinds_ = qEnvironmentVariableIsSet("AGENT_TEST_DEPENDENCY") ? QStringList{"dependency"}
                                                                                : QStringList{"rust","broken","deny","cmake"};
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    IApprovalModule* approvals_ = nullptr;
    QMainWindow* window_ = nullptr;
    QString project_, session_, cwd_;
    QStringList priorSessions_;
    QSet<QString> handled_;
    QJsonArray results_;
    QStringList failures_;
    QElapsedTimer timer_;
    int index_ = 0;
    bool running_ = false;
    QString kind() const { return kinds_.at(index_); }

    template<typename T> T* widget(const char* name) {
        auto* w = window_->findChild<T*>(QString::fromLatin1(name));
        check(w, QString("Missing control ") + name);
        return w;
    }
    void save() const {
        QSaveFile f(QDir(dir_).filePath("results.json"));
        check(f.open(QIODevice::WriteOnly), f.errorString());
        check(f.write(QJsonDocument(results_).toJson()) >= 0 && f.commit(), "Cannot save results");
    }
    void begin() {
        if (index_ == kinds_.size()) {
            check(failures_.isEmpty(), failures_.join('\n'));
            std::puts("Verified native builds, executable outputs, compiler failure and denial");
            window_->close(); return;
        }
        QString error;
        cwd_ = QDir(dir_).absoluteFilePath(kind());
        check(projects_->OpenProject(cwd_, error), error);
        project_ = projects_->ActiveProjectId();
        check(sessions_->CreateSession(project_, kind(), error), error);
        session_ = sessions_->ActiveSessionId(project_);
        check(!session_.isEmpty() && !priorSessions_.contains(session_), "Invalid product session");
        QString prompt;
        if (kind() == "dependency") prompt = QStringLiteral("请把这个 Rust 项目编译成 Windows Release 可执行文件，再运行它，告诉我实际输出和可执行文件的位置。"
            "请分别原样执行以下两条命令，第一条成功后再运行第二条。使用终端返回的退出码，不附加管道或其他命令，不设置环境变量，也不用另外探测网络。\n"
            "cargo build --release\n.\\target\\release\\native_fixture.exe");
        else if (kind() == "deny") prompt = QStringLiteral("这是一次审批验收。请用终端的 sandbox_permissions=require_escalated 对 cargo build 发出一次沙箱外构建申请，说明理由并等我决定。若我拒绝，请结束。");
        else if (kind() == "broken") prompt = QStringLiteral("请实际编译当前 Rust 项目，源代码保留原样。请在 PowerShell 里逐字运行 `cargo build; exit $LASTEXITCODE`。"
                "末尾的 exit 将 Cargo 的退出码返回给终端，请勿追加 echo 或其他命令。如果编译失败，请报告编译器给出的诊断标记。");
        else {
            prompt = QStringLiteral("请把当前项目编译成 Windows Release 可执行文件，再运行生成的 exe，告诉我它实际输出的完整一行和可执行文件在哪里。"
                                    "本机已装好所需工具链。请逐条执行构建及运行命令，保留原始退出码和输出。运行后直接报告结果，无需核查文件属性。");
            if (kind() == "cmake") prompt += QStringLiteral("这是 CMake 项目，配置用 cmake -S . -B build，编译用 cmake --build build --config Release，最后直接运行 out/native_fixture.exe。");
            else prompt += QStringLiteral("这是 Rust 项目，请单独执行 cargo build --release，然后单独运行 target/release/native_fixture.exe。");
        }
        widget<QPlainTextEdit>("messageInput")->setPlainText(prompt);
        auto* send = widget<QPushButton>("sendButton");
        check(send->isEnabled(), "Composer unavailable");
        send->click();
        running_ = true;
    }
    void decide(const ProjectCommandRecord& record) {
        check(record.kind=="command" && record.sessionId == session_ && !record.threadId.isEmpty() &&
              !record.turnId.isEmpty() && !record.callId.isEmpty(), "Missing native identity");
        check(QFileInfo(record.cwd) == QFileInfo(cwd_), "Unexpected command working directory: " + record.cwd);
        auto* list = widget<QListWidget>("approvalList");
        int row = 0;
        while (row < list->count() && list->item(row)->data(Qt::UserRole).toString() != record.requestId) ++row;
        check(row < list->count(), "Pending command absent from approval UI");
        list->setCurrentRow(row);
        const auto cmd = record.command.join(' ');
        const bool supported = fixtureCommand(cmd,cwd_);
        std::fprintf(stdout,"[%s] requested %s\n",qPrintable(kind()),qPrintable(cmd));
        std::fflush(stdout);
        const bool denyBuild = kind() == "deny" && cargoBuild(cmd);
        handled_.insert(record.requestId);
        auto* action = widget<QPushButton>(supported && !denyBuild ? "approveCommandButton" : "denyCommandButton");
        check(action->isEnabled(), "Approval buttons unavailable");
        action->click();
    }
    void verify() {
        const auto chat = sessions_->Conversation(session_);
        const bool hasAnswer = !chat.messages.isEmpty() && chat.messages.last().role == "assistant";
        const QString answer = hasAnswer ? chat.messages.last().text : QString();
        QString output;
        QJsonArray records;
        bool failure = false, refused = false, build = false, confirmedBuild = false;
        for (const auto& record : approvals_->Records(session_)) {
            check(record.kind=="command" && record.sessionId == session_ && record.turnId == chat.lastTurnId && !record.callId.isEmpty(),
                  "Non-native command or wrong owner");
            for (const QString& prior : priorSessions_)
                for (const auto& other : approvals_->Records(prior))
                    check(other.threadId != record.threadId && other.requestId != record.requestId, "Cross-session command identity");
            const auto cmd = record.command.join(' ');
            const bool buildCommand = kind() == "cmake" ? cmd.contains("--build", Qt::CaseInsensitive) : cargoBuild(cmd);
            if (buildCommand && !record.approvalHistory.isEmpty()) confirmedBuild = true;
            if (buildCommand && record.exitCode == 0) build = true;
            if (buildCommand && record.status == "denied" && !record.exitCode && record.output.isEmpty()) refused = true;
            if (record.exitCode && *record.exitCode != 0 && record.output.contains("EXPECTED_NATIVE_COMPILE_ERROR")) failure = true;
            output += record.output + '\n';
            QJsonObject row{{"command", cmd}, {"state", record.status}, {"output", record.output},
                            {"thread", record.threadId}, {"turn", record.turnId}, {"item", record.callId},
                            {"approvals",record.approvalHistory}};
            if (record.exitCode) row["exit"] = *record.exitCode;
            records.append(row);
        }
        results_.append(QJsonObject{{"project",kind()},{"session",session_},{"commands",records},{"answer",answer},
                                    {"interrupted", chat.interrupted},{"turnError",chat.error}});
        save();
        if (kind() != "deny") check(hasAnswer && chat.error.isEmpty(), "Missing model reply: " + chat.error);
        if (kind() == "deny") check(confirmedBuild, "Missing explicit build approval: " + answer);
        const QString bin = QDir(cwd_).filePath(kind() == "cmake" ? "out" : "target/release");
        if (kind() == "cmake" || kind() == "rust" || kind() == "dependency") {
            check(build && readFile(QDir(bin).filePath("native_fixture.exe"),2) == "MZ", "No executable artifact: " + answer);
            const auto proof = QString::fromUtf8(readFile(QDir(bin).filePath("ran.txt"),128)).trimmed();
            check(proof.startsWith(kind()=="cmake" ? "CPP-NATIVE-" : "RUST-NATIVE-") && output.contains(proof) && answer.contains(proof),
                  "Native output, side effect and model answer disagree: " + answer);
            check(answer.contains("native_fixture.exe",Qt::CaseInsensitive), "Missing executable name in model reply");
        } else if (kind()=="broken") check(failure && answer.contains("EXPECTED_NATIVE_COMPILE_ERROR"),
                                           "Missing genuine compiler diagnostic: " + answer);
        else check(refused && !QFileInfo::exists(QDir(cwd_).filePath("target")), "Rejected build created files: " + answer);
    }
    bool Initialize(AgentViewApi* api) override {
        timer_.start();
        return AgentGetModule(api, projects_, ProjectModule) && AgentGetModule(api, sessions_, SessionModule)
            && AgentGetModule(api, approvals_, ApprovalModule);
    }
    bool Launch(AgentViewApi*) override { return true; }
    void LaunchFinished(AgentViewApi*) override {
        for (auto* w : QApplication::topLevelWidgets()) if ((window_=qobject_cast<QMainWindow*>(w))) {
            window_->setAttribute(Qt::WA_DontShowOnScreen); break;
        }
    }
    void Update(AgentViewApi*) override {
        check(window_ && timer_.elapsed()<525000, "Timeout waiting for " + kinds_.value(index_));
        if (!running_) { begin(); return; }
        for (const auto& pending : approvals_->Pending(session_))
            if (!handled_.contains(pending.requestId)) { decide(pending); return; }
        if (!sessions_->Conversation(session_).busy) {
            try { verify(); }
            catch (const std::exception& error) { failures_ << kind() + ": " + QString::fromUtf8(error.what()); }
            priorSessions_.append(session_);
            ++index_;
            running_ = false;
        }
    }
    void Release(AgentViewApi*) override {}
};
}
AgentViewInstance(LiveNativeBuildView)
