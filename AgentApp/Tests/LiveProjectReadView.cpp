#include "IProjectModule.h"
#include "ISessionModule.h"
#include "IToolRunModule.h"

#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMainWindow>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSaveFile>
#include <QSet>
#include <QTextBrowser>
#include <QTreeWidget>
#include <cstdio>
#include <stdexcept>

namespace {
using namespace AgentApp;

void check(bool condition, const QString& reason) {
    if (!condition) throw std::runtime_error(reason.toStdString());
}
QByteArray read(const QString& path) {
    QFile f(path);
    check(f.open(QIODevice::ReadOnly), "Cannot open " + path);
    return f.readAll();
}
void save(const QString& path, const QJsonObject& result) {
    QSaveFile f(path);
    const auto bytes = QJsonDocument(result).toJson();
    check(f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size() && f.commit(), "Cannot save " + path);
}

// Exercises the real buttons and services. An idle second session is selected while the first runs.
class LiveProjectReadView final : public IAgentView {
    enum class Step { Open, Send, Analyzing, Stopping, Settle, ResumeRead, Done };
    Step step_ = Step::Open;
    QElapsedTimer timer_, settle_;
    QMainWindow* window_ = nullptr;
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    IToolRunModule* tools_ = nullptr;
    QString project_, editor_, runtime_, originalThread_;
    const QString run_ = qEnvironmentVariable("AGENT_TEST_READ_RUN");
    const QString workspace_ = qEnvironmentVariable("AGENT_TEST_READ_WORKSPACE");
    const bool resume_ = qEnvironmentVariable("AGENT_TEST_READ_PASS") == "resume";
    const bool analyze_ = qEnvironmentVariable("AGENT_TEST_READ_PASS") == "analyze";
    const bool legacy_ = !qEnvironmentVariableIsEmpty("AGENT_TEST_A_PROFILE");
    bool switched_ = false, interrupted_ = false;
    bool treeShowedRead_ = false;
    int beforeStop_ = 0, atInterrupt_ = 0;
    QJsonObject previous_;
    QString evidence_;

    template<class T> T* widget(const char* name) const {
        auto* w = window_->findChild<T*>(QString::fromLatin1(name));
        check(w, QString("Missing widget %1").arg(name));
        return w;
    }
    void select(const QString& id) {
        auto* tree = widget<QTreeWidget>("sessionTree");
        auto* root = tree->topLevelItem(0);
        check(root, "Missing project in tree");
        for (int i = 0; i < root->childCount(); ++i) {
            if (root->child(i)->data(0, Qt::UserRole).toString() == id) {
                tree->setCurrentItem(root->child(i));
                check(sessions_->ActiveSessionId(project_) == id, "Wrong active session");
                return;
            }
        }
        check(false, "Missing session row " + id);
    }
    QString create(const QString& name) {
        widget<QLineEdit>("sessionNameEdit")->setText(name);
        widget<QPushButton>("createSessionButton")->click();
        for (const auto& s : sessions_->Sessions(project_)) if (s.name == name) return s.id;
        throw std::runtime_error("Could not create session");
    }
    QString thread() const {
        for (const auto& s : sessions_->Sessions(project_)) if (s.id == editor_) return s.threadId;
        return {};
    }
    void send(const QString& prompt) {
        widget<QPlainTextEdit>("messageInput")->setPlainText(prompt);
        auto* button = widget<QPushButton>("sendButton");
        check(button->isEnabled(), "Send disabled");
        button->click();
        check(sessions_->Conversation(editor_).busy, "Turn did not start");
    }
    QJsonArray toolIds() const {
        QJsonArray result;
        QSet<QString> ids;
        for (const auto& r : tools_->Records(editor_)) {
            check(r.call.sessionId == editor_ && r.call.threadId == thread() && !r.call.turnId.isEmpty() &&
                !r.call.callId.isEmpty() && !ids.contains(r.call.callId), "Tool identity is missing, duplicated or cross-session");
            ids.insert(r.call.callId);
            result.append(r.call.callId);
        }
        return result;
    }
    void verifyIsolation() {
        check(tools_->Records(runtime_).isEmpty() && sessions_->Conversation(runtime_).messages.isEmpty(),
              "Editor activity leaked into Runtime");
        check(widget<QListWidget>("toolHistory")->count() == 0 &&
              widget<QTextBrowser>("messageHistory")->toPlainText().trimmed().isEmpty(),
              "Runtime shows Editor activity");
    }
    void verifyReport(const AgentConversation& state) {
        const auto data = read(QDir(workspace_).filePath("package.json"));
        const auto name = QJsonDocument::fromJson(data).object().value("name").toString();
        const auto lines = data.split('\n');
        int line = 1;
        while (line <= lines.size() && !lines[line-1].trimmed().startsWith("\"name\"")) ++line;
        check(!name.isEmpty() && line <= lines.size(), "Expected package.json to contain a name property on its own line");
        check(!state.messages.isEmpty() && state.messages.last().role == "assistant", "Missing final assistant response");
        evidence_ = state.messages.last().text;
        check(evidence_.contains(name) && evidence_.contains(QString("package.json:%1").arg(line)),
              "Missing correct manifest name or exact source location: " + evidence_);
        QSet<QString> completed;
        for (const auto& r : tools_->Records(editor_)) if (r.status == "completed") completed.insert(r.call.name);
        for (const auto& name : {"list_directory", "search_text", "read_file"})
            check(completed.contains(name), QString("No successful %1. Answer: ").arg(name) + evidence_);
        check(treeShowedRead_, "The Editor tree row did not display the active file read");
        check(widget<QListWidget>("toolHistory")->count() > 0 &&
              widget<QTextBrowser>("messageHistory")->toPlainText().contains(name), "Missing rendered answer or tool timeline");
        check(!originalThread_.isEmpty() ? originalThread_ == thread() : !thread().isEmpty(), "Lost original thread");
        window_->grab().save(run_ + "/analysis.png");
    }
    void finish() {
        QJsonObject report{{"project", project_}, {"editor", editor_}, {"runtime", runtime_},
                           {"thread", thread()}, {"toolIds", toolIds()}, {"answer", evidence_}};
        QJsonArray details;
        for (const auto& r : tools_->Records(editor_))
            details.append(QJsonObject{{"turn", r.call.turnId}, {"call", r.call.callId}, {"tool", r.call.name},
                                       {"arguments", r.call.arguments}, {"status", r.status}, {"summary", r.summary}});
        report["tools"] = details;
        save(run_ + "/" + qEnvironmentVariable("AGENT_TEST_READ_PASS") + ".json", report);
        if (resume_) window_->grab().save(run_ + "/restored.png");
        if (analyze_) window_->grab().save(run_ + "/project.png");
        std::printf("verified project read: %d tool records; %.2f seconds\n", int(details.size()), timer_.elapsed() / 1000.0);
        step_ = Step::Done;
        window_->close();
    }
    bool Initialize(AgentViewApi* api) override {
        timer_.start();
        return AgentGetModule(api, projects_, ProjectModule) && AgentGetModule(api, sessions_, SessionModule)
            && AgentGetModule(api, tools_, ToolRunModule);
    }
    bool Launch(AgentViewApi*) override { return true; }
    void LaunchFinished(AgentViewApi*) override {
        for (auto* w : QApplication::topLevelWidgets()) {
            if (auto* main = qobject_cast<QMainWindow*>(w)) {
                window_ = main;
                main->setAttribute(Qt::WA_DontShowOnScreen);
                auto* model = widget<QTreeWidget>("sessionTree")->model();
                QObject::connect(model, &QAbstractItemModel::dataChanged, window_, [this](const QModelIndex& top,
                    const QModelIndex& bottom) {
                    if (top.column() > 1 || bottom.column() < 1) return;
                    const auto status = top.siblingAtColumn(1).data().toString();
                    if (top.siblingAtColumn(0).data(Qt::UserRole).toString() == editor_ &&
                        status.contains(QStringLiteral("读取 package.json"))) treeShowedRead_ = true;
                });
                break;
            }
        }
    }
    void Release(AgentViewApi*) override {}
    void Update(AgentViewApi*) override {
        if (step_ == Step::Done) return;
        check(window_ && timer_.elapsed() < 425000,
            QString("Timed out or missing window at step %1; tool count %2").arg(int(step_)).arg(tools_->Records(editor_).size()));
        if (step_ == Step::Open) {
            if (!resume_ && !legacy_ && !analyze_) {
                widget<QLineEdit>("projectPathEdit")->setText(workspace_);
                widget<QPushButton>("openProjectButton")->click();
            }
            project_ = projects_->ActiveProjectId();
            bool correctWorkspace = false;
            for (const auto& p : projects_->Projects())
                if (p.id == project_) correctWorkspace = QFileInfo(p.path) == QFileInfo(workspace_);
            check(correctWorkspace, "Unexpected active workspace");
            if (analyze_) {
                editor_ = create(QStringLiteral("项目分析验收"));
            } else if (resume_) {
                previous_ = QJsonDocument::fromJson(read(run_ + "/fresh.json")).object();
                editor_ = previous_["editor"].toString();
                runtime_ = previous_["runtime"].toString();
                originalThread_ = previous_["thread"].toString();
                check(project_ == previous_["project"].toString() && sessions_->ActiveSessionId(project_) == editor_,
                      "Lost project or selected session after restart");
            } else {
                editor_ = legacy_ ? sessions_->ActiveSessionId(project_) : create("Editor");
                originalThread_ = thread();
                if (legacy_) check(!originalThread_.isEmpty(), "Missing Phase A thread");
                runtime_ = create("Runtime");
            }
            select(editor_);
            step_ = Step::Send;
            return;
        }
        const auto state = sessions_->Conversation(editor_);
        check(state.error.isEmpty(), state.error);
        if (step_ == Step::Send && !state.busy) {
            if (analyze_) {
                send(QStringLiteral("全量分析当前项目"));
                step_ = Step::Analyzing;
            } else if (resume_) {
                check(originalThread_ == thread() && previous_["toolIds"].toArray() == toolIds(),
                      "Thread or tool history changed after restart");
                bool found = false;
                for (const auto& m : state.messages) found |= m.role == "assistant" && m.text == previous_["answer"].toString();
                check(found && widget<QListWidget>("toolHistory")->count() > 0, "Missing restored history or rendered tool timeline");
                beforeStop_ = int(tools_->Records(editor_).size());
                send(QStringLiteral("请实际读取项目根目录 SECURITY.md 的第 1 行，将该行逐字复制到回复中，并注明 SECURITY.md:1。"));
                step_ = Step::ResumeRead;
            } else {
                if (legacy_) check(!state.messages.isEmpty(), "Missing original Phase A messages");
                send(QStringLiteral("全量分析当前项目。先用 list_directory 列根目录，再用 search_text 在 package.json 中定位 name 字段，"
                    "最后用 read_file 读取 package.json 的头几行核对。三步都实际执行。只用两句话总结，"
                    "须引用清单中 name 的实际值及行号，行号格式为 package.json:N。"));
                step_ = Step::Analyzing;
            }
        } else if (step_ == Step::Analyzing) {
            if (analyze_) {
                if (state.busy) return;
                check(!state.messages.isEmpty() && state.messages.last().role == "assistant", "Missing project analysis");
                evidence_ = state.messages.last().text;
                for (const auto& record : tools_->Records(editor_)) {
                    const QString path = record.call.arguments.value("path").toString();
                    if (record.status == "completed" && record.call.name == "read_file" && !path.isEmpty() &&
                        QFileInfo::exists(QDir(workspace_).filePath(path)) && evidence_.contains(path, Qt::CaseInsensitive)) {
                        finish();
                        return;
                    }
                }
                check(false, "Project analysis has no matching read and source citation: " + evidence_);
            }
            if (!switched_ && state.busy && !tools_->Records(editor_).isEmpty()) {
                select(runtime_);
                verifyIsolation();
                switched_ = true;
            }
            if (state.busy) return;
            check(switched_, "No visible tool activity during turn");
            verifyIsolation();
            select(editor_);
            verifyReport(state);
            beforeStop_ = int(tools_->Records(editor_).size());
            send(QStringLiteral("请连续执行 8 次文件读取，从 package.json 第一行开始每次只读一行。"
                                "收到前一次读取结果后再发下一次，最后逐项解释。"));
            step_ = Step::Stopping;
        } else if (step_ == Step::Stopping) {
            const int count = int(tools_->Records(editor_).size());
            if (!interrupted_ && state.canInterrupt && count > beforeStop_) {
                atInterrupt_ = count;
                auto* stop = widget<QPushButton>("interruptButton");
                check(stop->isEnabled(), "Stop unavailable during project analysis");
                stop->click();
                interrupted_ = true;
            }
            if (state.busy) return;
            check(interrupted_, "Turn finished before a real tool call could be interrupted");
            settle_.start();
            step_ = Step::Settle;
        } else if (step_ == Step::Settle && settle_.elapsed() >= 1500) {
            check(tools_->Records(editor_).size() == atInterrupt_, "New tool executions appeared after Stop");
            check(widget<QLabel>("sessionStatus")->text().contains(QStringLiteral("已停止")), "Stopped status was not shown");
            for (const auto& r : tools_->Records(editor_)) check(r.status != "running", "Tool still running after Stop");
            finish();
        } else if (step_ == Step::ResumeRead && !state.busy) {
            const auto records = tools_->Records(editor_);
            bool readFile = false;
            for (int i = beforeStop_; i < records.size(); ++i)
                readFile |= records[i].call.name == "read_file" && records[i].status == "completed";
            const auto firstLine = QString::fromUtf8(read(QDir(workspace_).filePath("SECURITY.md")).split('\n').first()).trimmed();
            check(!state.messages.isEmpty() && state.messages.last().role == "assistant" &&
                  state.messages.last().text.contains(firstLine) && readFile, "Did not read the expected file after restart");
            evidence_ = state.messages.last().text;
            select(runtime_);
            verifyIsolation();
            select(editor_);
            finish();
        }
    }
};
}
AgentViewInstance(LiveProjectReadView)
