#include "CodexAdapterModule.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QStandardPaths>
#include <QTimer>

#ifdef Q_OS_WIN
#include <windows.h>
#include <appmodel.h>
#endif

namespace {

QString codexExecutable() {
    const QString override = qEnvironmentVariable("AGENTAPP_CODEX_EXE");
    if (!override.isEmpty()) return override;
    const QString path = QStandardPaths::findExecutable("codex");
    if (!path.isEmpty()) return path;
#ifdef Q_OS_WIN
    // MSIX 桌面安装的命令行程序有独立目录，在资源管理器双击启动时通常不在 PATH。
    const wchar_t* family = L"OpenAI.Codex_2p2nqsd0c76g0";
    UINT32 count = 0, characters = 0;
    if (GetPackagesByPackageFamily(family, &count, nullptr, &characters, nullptr) == ERROR_INSUFFICIENT_BUFFER) {
        std::vector<PWSTR> names(count);
        std::vector<wchar_t> backing(characters);
        if (GetPackagesByPackageFamily(family, &count, names.data(), &characters, backing.data()) == ERROR_SUCCESS) {
            for (const auto* name : names) {
                UINT32 size = 0;
                if (GetPackagePathByFullName(name, &size, nullptr) != ERROR_INSUFFICIENT_BUFFER) continue;
                std::vector<wchar_t> location(size);
                if (GetPackagePathByFullName(name, &size, location.data()) != ERROR_SUCCESS) continue;
                const QString binary = QDir(QString::fromWCharArray(location.data())).filePath("app/resources/codex.exe");
                if (QFileInfo(binary).isFile()) return binary;
            }
        }
    }
#endif
    return {};
}

CodexChatMessage chatMessage(const QString& turn, const QJsonObject& item) {
    CodexChatMessage message;
    const QString id = item.value("id").toString();
    if (id.isEmpty()) return message;
    message.id = turn + "/" + id;
    const QString type = item.value("type").toString();
    if (type == "userMessage") {
        message.role = "user";
        for (const auto part : item.value("content").toArray()) {
            if (part.toObject().value("type") == "text")
                message.text += part.toObject().value("text").toString();
        }
    } else if (type == "agentMessage") {
        message.role = "assistant";
        message.text = item.value("text").toString();
    }
    return message;
}
}

bool CodexAdapterModule::Initialize(AgentApp::AgentModuleApi* api) {
    return AgentGetModule(api, tools_, ToolRunModule);
}

bool CodexAdapterModule::Launch(AgentApp::AgentModuleApi*) {
    toolServer_ = std::make_unique<ProjectToolServer>();
    return toolServer_->Start(tools_->Definitions(), [this](ProjectToolCall call, IToolRunModule::Completion done) {
        const auto it = sessions_.constFind(call.sessionId);
        if (it == sessions_.cend() || call.callId.isEmpty() || call.threadId.isEmpty() || call.turnId.isEmpty()
            || it->threadId != call.threadId || it->turnId != call.turnId || it->interrupting) {
            done(false, QStringLiteral("这次调用所属的会话或回合已结束，未执行项目操作。"));
            return;
        }
        call.cwd = it->cwd;
        tools_->Execute(call, std::move(done));
    });
}

void CodexAdapterModule::SetListener(Listener listener) {
    listener_ = std::move(listener);
}

void CodexAdapterModule::Notify(CodexChatEvent event) {
    if (listener_) listener_(event);
}

void CodexAdapterModule::Failure(const QString& sessionId, const QString& message, bool needsReopen) {
    const auto it = sessions_.constFind(sessionId);
    CodexChatEvent event{CodexChatEvent::Failure, sessionId};
    if (it != sessions_.cend()) {
        event.threadId = it->threadId;
        event.turnId = it->turnId;
    }
    event.text = message;
    event.needsReopen = needsReopen;
    Notify(std::move(event));
}

void CodexAdapterModule::ProcessLost(const QString& cause) {
    ready_ = false;
    pending_.clear();
    output_.clear();
    sessionByThread_.clear();
    toolServer_->InvalidateSessions();
    const auto oldSessions = std::exchange(sessions_, {});
    for (auto it = oldSessions.cbegin(); it != oldSessions.cend(); ++it) {
        tools_->Cancel(it.key(), {});
        CodexChatEvent event{CodexChatEvent::Failure, it.key(), it->threadId, it->turnId};
        event.text = cause;
        event.needsReopen = true;
        Notify(std::move(event));
    }
}

void CodexAdapterModule::StartServer() {
    const QString exe = codexExecutable();
    if (exe.isEmpty()) {
        ProcessLost(QStringLiteral("找不到 Codex 可执行文件。请安装 Codex 或设置 AGENTAPP_CODEX_EXE。"));
        return;
    }
    const QString data = qEnvironmentVariable("AGENTAPP_DATA_DIR", QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation));
    const QString home = QDir(data).absoluteFilePath("codex");
    if (!QDir().mkpath(home)) {
        ProcessLost(QStringLiteral("无法建立 Codex 会话目录：") + home);
        return;
    }
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert("CODEX_HOME", QDir::toNativeSeparators(home));
    process_->setProcessEnvironment(environment);
    process_->setWorkingDirectory(home);
    model_ = qEnvironmentVariable("AGENTAPP_QWEN_MODEL", "qwen3.8-flash-next");
    const QString endpoint = qEnvironmentVariable("AGENTAPP_QWEN_BASE_URL", "http://127.0.0.1:8081/v1");
    // 用 TOML 字符串传递 provider 的用户配置，QProcess 逐参数启动。
    const auto tomlString = [](const QString& value) {
        QByteArray array = QJsonDocument(QJsonArray{value}).toJson(QJsonDocument::Compact);
        return QString::fromUtf8(array.sliced(1, array.size() - 2));
    };
    process_->start(exe, {
        "-c", "model_provider=\"gamesprout\"",
        "-c", "model=" + tomlString(model_),
        "-c", "model_providers.gamesprout={name=\"Local Qwen\",wire_api=\"responses\",supports_websockets=false,base_url=" + tomlString(endpoint) + "}",
        "app-server", "--listen", "stdio://"
    });
}

void CodexAdapterModule::Open(const QString& sessionId, const QString& cwd, const QString& threadId) {
    if (sessions_.contains(sessionId) && sessions_[sessionId].opening) return;
    sessions_.insert(sessionId, Session{cwd, threadId});
    if (ready_) {
        OpenThread(sessionId);
        return;
    }
    if (!process_) {
        process_ = std::make_unique<QProcess>();
        QObject::connect(process_.get(), &QProcess::readyReadStandardOutput, process_.get(), [this] { ReadOutput(); });
        QObject::connect(process_.get(), &QProcess::readyReadStandardError, process_.get(), [this] {
            // Consume stderr independently: it is diagnostic output, never part of the protocol stream.
            auto bytes = process_->readAllStandardError();
            if (!bytes.isEmpty()) qDebug().noquote() << QString::fromUtf8(bytes).trimmed();
        });
        QObject::connect(process_.get(), &QProcess::started, process_.get(), [this] {
            const auto pid = process_->processId();
            QTimer::singleShot(30000, process_.get(), [this, pid] {
                if (!ready_ && process_->state() == QProcess::Running && process_->processId() == pid) {
                    process_->kill();
                    ProcessLost(QStringLiteral("Codex 初始化超时，请检查 AGENTAPP_CODEX_EXE。"));
                }
            });
            Request("initialize", {{"clientInfo", QJsonObject{{"name", "gamesprout_agent"}, {"version", "0.1"}}}},
                [this](const QJsonObject&, const QString& error) {
                    if (!error.isEmpty()) {
                        process_->kill();
                        ProcessLost(error);
                        return;
                    }
                    Write({{"method", "initialized"}});
                    ready_ = true;
                    const auto waiting = sessions_.keys();
                    for (const auto& id : waiting) if (sessions_.value(id).opening) OpenThread(id);
                });
        });
        QObject::connect(process_.get(), &QProcess::errorOccurred, process_.get(), [this](QProcess::ProcessError e) {
            if (e == QProcess::FailedToStart) ProcessLost(QStringLiteral("无法启动 Codex：") + process_->errorString());
        });
        QObject::connect(process_.get(), &QProcess::finished, process_.get(), [this](int code, QProcess::ExitStatus) {
            ProcessLost(QStringLiteral("Codex 已断开（退出码 %1）。重新打开会话可恢复已保存的消息。").arg(code));
        });
    }
    if (process_->state() == QProcess::NotRunning) StartServer();
}

void CodexAdapterModule::Write(const QJsonObject& object) {
    process_->write(QJsonDocument(object).toJson(QJsonDocument::Compact) + '\n');
}

void CodexAdapterModule::Request(const QString& method, const QJsonObject& params, Reply callback) {
    const int id = ++nextRequest_;
    pending_.insert(id, std::move(callback));
    Write({{"id", id}, {"method", method}, {"params", params}});
}

void CodexAdapterModule::OpenThread(const QString& sessionId) {
    const Session session = sessions_.value(sessionId);
    // MCP 目录由本次连接提供。恢复阶段 A 的既有 thread 也能取得同一组只读工具。
    const QJsonObject chatConfig{
        {"model_reasoning_effort", "none"},
        {"features.shell_tool", false}, {"features.view_image", false}, {"features.goals", false},
        {"agents.enabled", false}, {"web_search", "disabled"}, {"skills.bundled.enabled", false},
        {"features.tool_search", false}, {"mcp_servers.gamesprout_project", toolServer_->ConfigFor(sessionId)},
        {"tools.experimental_request_user_input.enabled", false}, {"tools.update_plan.enabled", false},
        {"include_permissions_instructions", false}, {"include_apps_instructions", false},
        {"include_collaboration_mode_instructions", false}, {"include_environment_context", false}
    };
    QJsonObject params{{"model", model_}, {"modelProvider", "gamesprout"}, {"cwd", session.cwd},
                       {"sandbox", "read-only"}, {"approvalPolicy", "never"}, {"config", chatConfig},
                       {"baseInstructions", "You are Qwen in GameSprout. Answer in the user's language. "
                                            "For project questions, use list_directory, search_text and read_file to inspect "
                                            "the workspace before answering. Cite the files and line numbers actually read. "
                                            "For broad analysis inspect key manifests, docs and source, then report coverage. "
                                            "If tools fail, report the reason. For ordinary chat answer directly."}};
    if (!session.threadId.isEmpty()) params.insert("threadId", session.threadId);
    Request(session.threadId.isEmpty() ? "thread/start" : "thread/resume", params,
        [this, sessionId](const QJsonObject& result, const QString& error) {
            auto it = sessions_.find(sessionId);
            if (it == sessions_.end()) return;
            it->opening = false;
            const QJsonObject thread = result.value("thread").toObject();
            const QString id = thread.value("id").toString();
            if (!error.isEmpty() || id.isEmpty() || (!it->threadId.isEmpty() && id != it->threadId)
                || (sessionByThread_.contains(id) && sessionByThread_.value(id) != sessionId)) {
                Failure(sessionId, error.isEmpty() ? QStringLiteral("Codex 返回的线程标识无效或重复。") : error, true);
                return;
            }
            it->threadId = id;
            sessionByThread_.insert(id, sessionId);
            CodexChatEvent snapshot{CodexChatEvent::Snapshot, sessionId, id};
            QString active;
            for (const auto turnValue : thread.value("turns").toArray()) {
                const auto turn = turnValue.toObject();
                const auto turnId = turn.value("id").toString();
                snapshot.lastTurnId = turnId;
                snapshot.lastTurnStatus = turn.value("status").toString();
                if (turn.value("status") == "inProgress") active = turnId;
                for (const auto itemValue : turn.value("items").toArray()) {
                    auto message = chatMessage(turnId, itemValue.toObject());
                    if (!message.role.isEmpty()) snapshot.history.append(message);
                }
            }
            snapshot.turnId = active;
            it->turnId = active;
            Notify(std::move(snapshot));
            if (!active.isEmpty()) Notify({CodexChatEvent::TurnStarted, sessionId, id, active});
        });
}

void CodexAdapterModule::Send(const QString& sessionId, const QString& text) {
    auto it = sessions_.find(sessionId);
    if (it == sessions_.end() || it->opening || !ready_ || sessionByThread_.value(it->threadId) != sessionId) {
        Failure(sessionId, QStringLiteral("请先恢复会话连接。"), true);
        return;
    }
    if (!it->turnId.isEmpty() || it->startingTurn) {
        Failure(sessionId, QStringLiteral("当前会话正在生成。"));
        return;
    }
    it->startingTurn = true;
    const QJsonObject input{{"type", "text"}, {"text", text}};
    Request("turn/start", {{"threadId", it->threadId}, {"input", QJsonArray{input}}},
        [this, sessionId](const QJsonObject&, const QString& error) {
            if (!error.isEmpty()) {
                sessions_[sessionId].startingTurn = false;
                Failure(sessionId, error);
            }
            // turn/started carries the authoritative turn id and is delivered for every accepted turn.
        });
}

void CodexAdapterModule::Interrupt(const QString& sessionId) {
    auto it = sessions_.find(sessionId);
    if (it == sessions_.end() || it->turnId.isEmpty()) return;
    const auto turn = it->turnId;
    it->interrupting = true;
    Request("turn/interrupt", {{"threadId", it->threadId}, {"turnId", turn}},
        [this, sessionId, turn](const QJsonObject&, const QString& error) {
            auto session = sessions_.find(sessionId);
            if (!error.isEmpty() && session != sessions_.end() && session->turnId == turn) {
                session->interrupting = false;
                Notify({CodexChatEvent::InterruptFailed, sessionId, session->threadId, turn, {}, error});
            }
        });
    tools_->Cancel(sessionId, turn);
}

void CodexAdapterModule::ReadOutput() {
    output_ += process_->readAllStandardOutput();
    qsizetype start = 0;
    for (;;) {
        const auto end = output_.indexOf('\n', start);
        if (end < 0) break;
        const auto message = QJsonDocument::fromJson(output_.sliced(start, end - start));
        start = end + 1;
        if (message.isObject()) Receive(message.object());
    }
    output_.remove(0, start);
}

void CodexAdapterModule::Receive(const QJsonObject& message) {
    const QString method = message.value("method").toString();
    if (message.contains("id")) {
        if (!method.isEmpty()) {
            // Read-only project calls use MCP. Other client requests need an explicit handler.
            Write({{"id", message.value("id")}, {"error", QJsonObject{{"code", -32601}, {"message", "Unsupported client request"}}}});
            return;
        }
        auto callback = pending_.take(message.value("id").toInt(-1));
        if (callback) callback(message.value("result").toObject(), message.value("error").toObject().value("message").toString());
        return;
    }
    const auto params = message.value("params").toObject();
    const QString threadId = params.value("threadId").toString();
    const QString sessionId = sessionByThread_.value(threadId);
    auto it = sessions_.find(sessionId);
    if (sessionId.isEmpty() || it == sessions_.end()) return;
    const auto turn = params.value("turn").toObject();
    const QString turnId = params.value("turnId").toString(turn.value("id").toString());
    if (method == "turn/started") {
        it->startingTurn = false;
        it->interrupting = false;
        it->turnId = turnId;
        Notify({CodexChatEvent::TurnStarted, sessionId, threadId, turnId});
    } else if (method == "turn/completed") {
        if (!it->turnId.isEmpty() && it->turnId != turnId) return;
        it->startingTurn = false;
        it->interrupting = false;
        it->turnId.clear();
        it->streaming.clear();
        tools_->Cancel(sessionId, turnId);
        const QString error = turn.value("error").toObject().value("message").toString();
        if (!error.isEmpty() || turn.value("status") == "failed") {
            Notify({CodexChatEvent::Failure, sessionId, threadId, turnId, {}, error.isEmpty() ? QStringLiteral("Codex 回合失败。") : error});
        } else {
            Notify({CodexChatEvent::TurnFinished, sessionId, threadId, turnId, {}, turn.value("status").toString()});
        }
    } else if (method == "item/agentMessage/delta") {
        const QString id = turnId + "/" + params.value("itemId").toString();
        auto& text = it->streaming[id];
        text += params.value("delta").toString();
        Notify({CodexChatEvent::AssistantMessage, sessionId, threadId, turnId, id, text});
    } else if (method == "item/started" || method == "item/completed") {
        const auto item = chatMessage(turnId, params.value("item").toObject());
        if (item.role == "user") {
            Notify({CodexChatEvent::UserMessage, sessionId, threadId, turnId, item.id, item.text});
        } else if (item.role == "assistant" && !item.text.isEmpty()) {
            it->streaming[item.id] = item.text;
            Notify({CodexChatEvent::AssistantMessage, sessionId, threadId, turnId, item.id, item.text});
        }
    }
}

void CodexAdapterModule::Release(AgentApp::AgentModuleApi*) noexcept {
    listener_ = {};
    pending_.clear();
    if (process_) {
        QObject::disconnect(process_.get(), nullptr, nullptr, nullptr);
        if (process_->state() != QProcess::NotRunning) {
            process_->closeWriteChannel();
            if (!process_->waitForFinished(1500)) {
                process_->kill();
                process_->waitForFinished(1000);
            }
        }
        process_.reset();
    }
    toolServer_.reset();
    tools_ = nullptr;
    sessions_.clear();
    sessionByThread_.clear();
    ready_ = false;
    output_.clear();
}
