#include "IProjectModule.h"
#include "ISessionModule.h"
#include <QAction>
#include <QToolButton>

#include <QApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMainWindow>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSaveFile>
#include <QTextBrowser>
#include <QTreeWidget>
#include <cstdio>
#include <stdexcept>

namespace {
using namespace AgentApp;

void require(bool condition, const QString& message) {
    if (!condition) throw std::runtime_error(message.toUtf8().constData());
}

// Drives the deployed Qt views in two separate processes. No test callback is built into AgentApp.
class LiveQwenView final : public IAgentView {
    enum class Step { Open, CreateRuntime, FindBindings, WaitSender, WaitAnswers, Done };
    Step step_ = Step::Open;
    QElapsedTimer elapsed_;
    QMainWindow* window_ = nullptr;
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    AgentSession threads_[2];
    const QString names_[2] = { "Editor", "Runtime" };
    const QString codes_[2] = { "PINE-" + qEnvironmentVariable("AGENT_TEST_NONCE"),
                                "TIDE-" + qEnvironmentVariable("AGENT_TEST_NONCE") };
    const bool resumed_ = qEnvironmentVariable("AGENT_TEST_PASS") == "resume";
    int sender_ = 0;
    bool switchedDuringTurn_ = false;

    template<class T> T* widget(const char* name) const {
        auto* value = window_->findChild<T*>(QString::fromLatin1(name));
        require(value, QStringLiteral("Missing widget %1").arg(name));
        return value;
    }
    void select(int index) {
        auto* tree = widget<QTreeWidget>("sessionTree");
        const auto matches = tree->findItems(names_[index], Qt::MatchStartsWith | Qt::MatchRecursive);
        require(matches.size() == 1, "Missing/duplicate tree row " + names_[index]);
        tree->setCurrentItem(matches.first());
        require(sessions_->ActiveSessionId(projects_->ActiveProjectId()) == threads_[index].id,
                "Wrong selection after clicking " + names_[index]);
    }
    void create(const QString& name) {
        widget<QLineEdit>("sessionNameEdit")->setText(name);
        widget<QPushButton>("createSessionButton")->click();
    }
    void verifyMessages(int index, int count) {
        const auto conversation = sessions_->Conversation(threads_[index].id);
        int users = 0;
        int answers = 0;
        for (const auto& message : conversation.messages) {
            require(!message.text.contains(codes_[1-index]), "Foreign message in " + names_[index]);
            if (message.role == "user") ++users;
            if (message.role == "assistant" && message.text.contains(codes_[index])) ++answers;
        }
        require(users == count && answers == count,
                QString("%1 expected %2 rounds; users=%3 matching assistant replies=%4")
                    .arg(names_[index]).arg(count).arg(users).arg(answers));
        const auto visible = widget<QTextBrowser>("messageHistory")->toPlainText();
        require(visible.contains(codes_[index]) && !visible.contains(codes_[1-index]),
                "Wrong visible transcript for " + names_[index]);
        require(widget<QLabel>("sessionStatus")->text().contains(QStringLiteral("无项目文件读取记录")),
                "Plain text reply did not show an explicit no-file-read status in " + names_[index]);
    }
    QJsonObject identity() const {
        QJsonObject result{{"project", projects_->ActiveProjectId()}};
        for (int i = 0; i < 2; ++i) {
            result[names_[i]] = QJsonObject{{"local", threads_[i].id}, {"thread", threads_[i].threadId}};
        }
        require(!threads_[0].threadId.isEmpty() && !threads_[1].threadId.isEmpty() &&
                threads_[0].threadId != threads_[1].threadId, "Missing or shared Codex thread ID");
        return result;
    }
    void checkBindings() {
        const auto rows = sessions_->Sessions(projects_->ActiveProjectId());
        require(rows.size() == 2, "Expected two persistent sessions");
        for (const auto& row : rows) {
            if (row.name == names_[0]) threads_[0] = row;
            if (row.name == names_[1]) threads_[1] = row;
        }
        require(!threads_[0].id.isEmpty() && !threads_[1].id.isEmpty(), "Bindings missing");
    }
    void checkIdentity() {
        const auto actual = identity();
        const auto path = qEnvironmentVariable("AGENT_TEST_IDENTITY");
        if (resumed_) {
            QFile in(path);
            require(in.open(QIODevice::ReadOnly) && QJsonDocument::fromJson(in.readAll()).object() == actual,
                    "Thread identities changed on restart");
        } else {
            QSaveFile out(path);
            const auto bytes = QJsonDocument(actual).toJson();
            require(out.open(QIODevice::WriteOnly) && out.write(bytes) == bytes.size() && out.commit(),
                    "Cannot save original identities");
        }
        std::printf("live: %s\n", QJsonDocument(actual).toJson(QJsonDocument::Compact).constData());
    }
    bool Initialize(AgentViewApi* api) override {
        AgentGetModule(api, projects_, ProjectModule);
        AgentGetModule(api, sessions_, SessionModule);
        elapsed_.start();
        return projects_ && sessions_;
    }
    bool Launch(AgentViewApi*) override { return true; }
    void LaunchFinished(AgentViewApi*) override {
        for (auto* top : QApplication::topLevelWidgets()) {
            if (auto* main = qobject_cast<QMainWindow*>(top)) {
                window_ = main;
                main->setAttribute(Qt::WA_DontShowOnScreen);
                break;
            }
        }
    }
    void Release(AgentViewApi*) override {}
    void Update(AgentViewApi*) override {
        if (step_ == Step::Done) return;
        require(elapsed_.elapsed() < 440000, QString("Timed out at step %1, sender %2, UI %3")
            .arg(static_cast<int>(step_)).arg(sender_).arg(window_ ? widget<QLabel>("sessionStatus")->text() : QString()));
        if (step_ == Step::Open) {
            require(window_ && window_->centralWidget(), "SessionUI not mounted in host");
            if (resumed_) {
                step_ = Step::FindBindings;
            } else {
                widget<QLineEdit>("projectPathEdit")->setText(qEnvironmentVariable("AGENT_TEST_WORKSPACE"));
                widget<QPushButton>("openProjectButton")->click();
                require(!projects_->ActiveProjectId().isEmpty(), "Project did not open");
                create(names_[0]);
                step_ = Step::CreateRuntime;
            }
        } else if (step_ == Step::CreateRuntime) {
            create(names_[1]);
            step_ = Step::FindBindings;
        } else if (step_ == Step::FindBindings) {
            checkBindings();
            if (resumed_) {
                require(sessions_->ActiveSessionId(projects_->ActiveProjectId()) == threads_[1].id,
                        "Last selected session lost after restart");
            }
            select(0);
            step_ = Step::WaitSender;
        } else if (step_ == Step::WaitSender) {
            auto* input = widget<QPlainTextEdit>("messageInput");
            const auto state = sessions_->Conversation(threads_[sender_].id);
            require(state.error.isEmpty(), state.error);
            if (state.busy) return;
            const auto id = threads_[sender_].id;
            const auto first = sender_ == 0 ? AgentApprovalMode::FullAccess : AgentApprovalMode::AutoReview;
            if (resumed_) {
                verifyMessages(sender_, 1);
                require(threads_[sender_].approvalMode == first, "Wrong approval setting after restart");
                widget<QAction>("approvalModeAsk")->trigger();
            } else {
                require(threads_[sender_].approvalMode == AgentApprovalMode::Ask, "New session opted into expanded access");
                widget<QAction>(sender_ == 0 ? "approvalModeFullAccess" : "approvalModeAutoReview")->trigger();
            }
            const QString prompt = resumed_
                ? QStringLiteral("What was the code word in my previous message in this conversation? Reply with only that code.")
                : QStringLiteral("Remember this code word for this conversation: %1. Reply with only the code word.").arg(codes_[sender_]);
            input->setPlainText(prompt);
            auto* send = widget<QPushButton>("sendButton");
            if (!send->isEnabled()) return;
            send->click();
            require(sessions_->Conversation(threads_[sender_].id).busy, "Send did not start a turn");
            QString modeError;
            const auto other = resumed_ ? first : AgentApprovalMode::Ask;
            require(!widget<QToolButton>("approvalModeButton")->isEnabled() &&
                    !sessions_->SetApprovalMode(id,other,modeError) && !modeError.isEmpty(), "Mode changed during an active turn");
            std::printf("live: sent %s, switching while in flight\n", qPrintable(names_[sender_]));
            select(1-sender_);
            if (sender_ == 0) ++sender_;
            else step_ = Step::WaitAnswers;
        } else if (step_ == Step::WaitAnswers) {
            if (!switchedDuringTurn_ && (sessions_->Conversation(threads_[0].id).canInterrupt ||
                                         sessions_->Conversation(threads_[1].id).canInterrupt)) {
                select(1);
                require(!widget<QTextBrowser>("messageHistory")->toPlainText().contains(codes_[0]),
                        "Editor output leaked into Runtime during a live turn");
                select(0);
                switchedDuringTurn_ = true;
            }
            const auto visible = widget<QTextBrowser>("messageHistory")->toPlainText();
            require(!visible.contains(codes_[1]), "Runtime output leaked into visible Editor page");
            for (const auto& thread : threads_) {
                const auto state = sessions_->Conversation(thread.id);
                require(state.error.isEmpty(), state.error);
                if (state.busy) return;
            }
            checkBindings();
            require(switchedDuringTurn_, "No switch observed during an active Codex turn");
            checkIdentity();
            for (int i = 0; i < 2; ++i) {
                select(i);
                verifyMessages(i, resumed_ ? 2 : 1);
                if (resumed_) {
                    const auto path = QFileInfo(qEnvironmentVariable("AGENT_TEST_IDENTITY"))
                                          .absolutePath() + "/" + names_[i] + ".png";
                    if (!window_->grab().save(path)) std::fprintf(stderr, "Snapshot unavailable: %s\n", qPrintable(path));
                }
            }
            std::puts("live: both backend transcripts and rendered pages verified");
            step_ = Step::Done;
            window_->close();
        }
    }
};
} // namespace
AgentViewInstance(LiveQwenView)
