#include "CodexAdapterModule.h"
#include "AgentToolchainPath.h"
#include "CodexApprovalPolicy.h"
#include "CollaborationTools.h"
#include "Delegation.h"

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
    if (!AgentGetModule(api, budgets_, ContextBudgetModule)) return false;
    return AgentGetModule(api, tools_, ToolRunModule) && AgentGetModule(api, approvals_, ApprovalModule)
        && AgentGetModule(api, tasks_, AgentTaskModule) && AgentGetModule(api, runs_, AgentRunModule)
        && AgentGetModule(api, collaboration_, CollaborationModule) && AgentGetModule(api, projects_, ProjectModule)
        && AgentGetModule(api, productSessions_, SessionModule) && AgentGetModule(api, changes_, ChangeSetModule)
        && AgentGetModule(api, execution_, ProjectExecutionModule);
}

bool CodexAdapterModule::Launch(AgentApp::AgentModuleApi*) {
    toolServer_ = std::make_unique<ProjectToolServer>();
    execution_->SetRecoveryHandler([this](const auto& work){ RecoverExecution(work); });
    budgets_->SetDisconnectHandler([this](const QString& cause) {
        ready_ = false;
        if (process_ && process_->state() != QProcess::NotRunning) {
            disconnectCause_ = cause;
            process_->kill();
        } else ProcessLost(cause);
    });
    auto definitions = tools_->Definitions();
    definitions.append(Delegation::Definition());
    for (const auto& tool : CollaborationTools::Definitions()) definitions.append(tool);
    return toolServer_->Start(definitions, [this](ProjectToolCall call, IToolRunModule::Completion done) {
        DispatchTool(std::move(call), std::move(done));
    }, [this](const ProjectToolCall& call) {
        if (call.name == "delegate_tasks") StopBatch(call);
    });
}

void CodexAdapterModule::DispatchTool(ProjectToolCall call, IToolRunModule::Completion done) {
    const auto key = call.sessionId;
    const auto it = sessions_.constFind(key);
    if (!ready_ || it == sessions_.cend() || call.callId.isEmpty() || call.threadId.isEmpty() || call.turnId.isEmpty()
        || it->threadId != call.threadId || it->turnId != call.turnId || it->interrupting) {
        done(false, QStringLiteral("这次调用所属的会话或回合已结束，未执行项目操作。"));
        return;
    }
    const auto roots = it->roots;
    call.cwd = roots.first();
    const auto child = children_.constFind(key);
    if (child == children_.cend()) {
        const auto turn = call.turnId;
        done = [this,key,turn,reply = std::move(done)](bool ok, const QString& output) {
            WithParentPermit(key, turn, [reply,ok,output] { reply(ok,output); });
        };
        // Parallel tool calls from this parent may arrive after delegate_tasks yielded.
        // Defer ordinary tools until it owns the project again; sibling delegations join the batch.
        if (call.name != "delegate_tasks" && delegating_.contains({key,turn})) {
            WithParentPermit(key, turn, [this,call,done] { DispatchTool(call,done); });
            return;
        }
    }
    if (child != children_.cend()) {
        if (child->stopping || call.name == "delegate_tasks" || CollaborationTools::IsTool(call.name)) {
            done(false, QStringLiteral("此操作超出当前子任务的工具权限。"));
            return;
        }
        call.sessionId = child->task.sessionId;
        const auto tool = call.name;
        ChildActivity(key, "running", tool);
        const auto current = children_.constFind(key);
        if (current == children_.cend() || current->stopping) {
            done(false,QStringLiteral("子任务已停止。"));
            return;
        }
        done = [this, key, tool, reply = std::move(done)](bool ok, const QString& output) {
            ChildActivity(key, "running", ok ? tool + QStringLiteral(" 已返回") : tool + QStringLiteral(" 返回错误"));
            reply(ok, output);
        };
    }
    if (call.name == "delegate_tasks") { Delegate(call, std::move(done)); return; }
    if (CollaborationTools::IsTool(call.name)) { Collaborate(call, std::move(done)); return; }
    if (call.arguments.contains("root")) {
        const auto labels = ProductSession(call.sessionId).relativeDirectories;
        const auto index = labels.indexOf(call.arguments.value("root").toString());
        if (labels.size() != roots.size() || index < 0) {
            done(false, QStringLiteral("root 必须是本会话已绑定的项目相对目录。可选目录：%1").arg(labels.join(", ")));
            return;
        }
        call.cwd = roots.at(index);
    }
    tools_->Execute(call, std::move(done));
}

void CodexAdapterModule::SetListener(Listener listener) {
    listener_ = std::move(listener);
}

void CodexAdapterModule::Notify(CodexChatEvent event) {
    if (children_.contains(event.sessionId)) ChildEvent(event);
    else if (listener_) listener_(event);
}

void CodexAdapterModule::Failure(const QString& sessionId, const QString& message, bool needsReopen) {
    if (needsReopen) execution_->Release(sessionId,{});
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
    execution_->Disconnected();
    recoveringThreads_.clear();
    for (const auto& key : nativeStops_.keys()) FinishNativeStop(key,false);
    pending_.clear();
    policyChanges_.clear();
    output_.clear();
    sessionByThread_.clear();
    toolServer_->InvalidateSessions();
    DisconnectChildren(cause);
    const auto oldSessions = std::exchange(sessions_, {});
    nativeItems_.clear();
    nativePrompts_.clear();
    for (auto it = oldSessions.cbegin(); it != oldSessions.cend(); ++it) {
        CloseReviewerRoute(it.key(), it.value());
        approvals_->Cancel(it.key(), {}, true);
        tools_->Cancel(it.key(), {});
        CodexChatEvent event{CodexChatEvent::Failure, it.key(), it->threadId, it->turnId};
        event.text = cause;
        event.lastTurnStatus = QStringLiteral("disconnected");
        event.needsReopen = true;
        Notify(std::move(event));
    }
}

void CodexAdapterModule::StartServer(const QString& endpoint) {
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
#ifdef Q_OS_WIN
    // This standalone CLI is launched by Qt and has no registered Core package activation.
    environment.remove("CODEX_WINDOWS_REGISTERED_CORE");
    environment.remove("CODEX_WINDOWS_SANDBOX_PACKAGE_FAMILY");
#endif
    environment.insert("CODEX_HOME", QDir::toNativeSeparators(home));
    QString pathError;
    if (!AddLocalToolPaths(environment, data, pathError)) { ProcessLost(pathError); return; }
    process_->setProcessEnvironment(environment);
    process_->setWorkingDirectory(home);
    model_ = qEnvironmentVariable("AGENTAPP_QWEN_MODEL", "qwen3.8-flash-next");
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

void CodexAdapterModule::Open(const QString& sessionId, const QStringList& roots, const QString& threadId, AgentApprovalMode mode) {
    if (sessions_.contains(sessionId) && sessions_[sessionId].opening) return;
    if (roots.isEmpty() || roots.contains(QString{})) {
        Failure(sessionId, QStringLiteral("会话工作目录配置为空。"), true);
        return;
    }
    sessions_.insert(sessionId, Session{roots, threadId, mode});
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
            ++connectionGeneration_;
            Request("initialize", {{"clientInfo", QJsonObject{{"name", "gamesprout_agent"}, {"version", "0.1"}}},
                                   {"capabilities", QJsonObject{{"experimentalApi",true},{"requiredHumanApproval",true}}}},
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
            auto cause = std::exchange(disconnectCause_, {});
            if (cause.isEmpty()) cause = QStringLiteral("Codex 已断开（退出码 %1）。重新打开会话可恢复已保存的消息。").arg(code);
            ProcessLost(cause);
        });
    }
    if (process_->state() == QProcess::NotRunning) {
        budgets_->EnsureEndpoint([this](const QString& endpoint, const QString& error) {
            if (!error.isEmpty()) { ProcessLost(error); return; }
            if (process_ && process_->state() == QProcess::NotRunning) StartServer(endpoint);
        });
    }
}

void CodexAdapterModule::Write(const QJsonObject& object) {
    process_->write(QJsonDocument(object).toJson(QJsonDocument::Compact) + '\n');
}

void CodexAdapterModule::Request(const QString& method, const QJsonObject& params, Reply callback) {
    const int id = ++nextRequest_;
    pending_.insert(id, std::move(callback));
    Write({{"id", id}, {"method", method}, {"params", params}});
}

AgentContextRole CodexAdapterModule::ContextRole(const QString& id) const {
    const auto child = children_.constFind(id);
    if (child != children_.cend()) return ChildContextRole(child->task.spec.kind);
    const auto session = ProductSession(id);
    return !session.id.isEmpty() && session.parentSessionId.isEmpty() ? AgentContextRole::ProjectLead : AgentContextRole::ComponentLead;
}

QString CodexAdapterModule::ExecutionOwner(const QString& actor) const {
    const auto child = children_.constFind(actor);
    return child == children_.cend() ? actor : child->task.sessionId;
}

void CodexAdapterModule::RecoverExecution(const ProjectExecutionWork& work) {
    if (!ready_ || recoveringThreads_.contains(work.threadId)) return;
    const auto attached = sessions_.constFind(work.actor);
    if (attached != sessions_.cend() && attached->opening) return;
    const int requestId = nextRequest_ + 1;
    recoveringThreads_.insert(work.threadId,requestId);
    Request("thread/read",{{"threadId",work.threadId},{"includeTurns",true}},
        [this,work,requestId](const QJsonObject& result,const QString& error) {
            if (recoveringThreads_.value(work.threadId) != requestId) return;
            recoveringThreads_.remove(work.threadId);
            const auto thread = result["thread"].toObject();
            if (!error.isEmpty() || thread["id"] != work.threadId || !thread["turns"].isArray()) return;
            QString active;
            QSet<QString> ended;
            for (const auto value : thread["turns"].toArray()) {
                const auto turn = value.toObject();
                const auto id = turn["id"].toString();
                if (id.isEmpty()) return;
                const auto status = turn["status"].toString();
                if (status == "inProgress") active = id;
                else if (status == "completed" || status == "failed" || status == "interrupted") ended.insert(id);
                else return;
            }
            // thread/read does not subscribe to terminal notifications. Keep polling detached live turns.
            if (active.isEmpty()) execution_->Reconcile(work.projectId,work.owner,work.actor,work.threadId,{},ended);
        });
    QTimer::singleShot(10000,process_.get(),[this,thread=work.threadId,requestId] {
        if (recoveringThreads_.value(thread) != requestId) return;
        // An unanswered check is not a terminal receipt. Leave ownership intact and allow a fresh check.
        recoveringThreads_.remove(thread);
        pending_.remove(requestId);
    });
}

void CodexAdapterModule::OpenThread(const QString& sessionId) {
    const Session session = sessions_.value(sessionId);
    const auto child = children_.constFind(sessionId);
    const bool isChild = child != children_.cend();
    const bool terminal = !isChild || child->task.spec.kind == "test";
    const auto policy = CodexApprovalPolicy::For(session.mode, terminal);
    QJsonObject chatConfig{
        {"model_reasoning_effort", "none"},
        {"features.shell_tool", terminal}, {"features.unified_exec_tty", false}, {"features.view_image", false}, {"features.goals", false},
        {"agents.enabled", false}, {"web_search", "disabled"}, {"skills.bundled.enabled", false},
        {"features.tool_search", false}, {"mcp_servers.gamesprout_project", toolServer_->ConfigFor(sessionId, isChild ? child->task.spec.kind : "main")},
        {"tools.experimental_request_user_input.enabled", false}, {"tools.update_plan.enabled", false},
        {"include_permissions_instructions", true}, {"include_apps_instructions", false},
        {"include_collaboration_mode_instructions", terminal}, {"include_environment_context", false}
    };
#ifdef Q_OS_WIN
    // Without a Windows sandbox backend Codex silently downgrades workspace-write to read-only.
    chatConfig.insert("windows.sandbox", "unelevated");
#endif
    QJsonObject params{{"model", model_}, {"modelProvider", "gamesprout"}, {"cwd", session.roots.first()},
                       {"runtimeWorkspaceRoots", QJsonArray::fromStringList(session.roots)},
                       {"sandbox", policy.sandbox}, {"approvalPolicy", policy.approval},
                       {"approvalsReviewer", policy.reviewer}, {"config", chatConfig},
                       {"baseInstructions", "You are Qwen in GameSprout. Answer in the user's language. "
                                            "For questions about configured project sessions, their responsibilities or assigned directories, read collaboration_inbox. "
                                            "Its session and peers fields report the configured assignments directly. Answer from responsibility and relative_directories, "
                                            "paging the inbox if necessary; the repository contents and shell cannot determine these assignments. "
                                            "When you personally handle a source code or build question, inspect the workspace with list_directory, "
                                            "search_text and read_file. Cite the files and line numbers actually read. For broad analysis "
                                            "inspect key manifests, docs and source, then report coverage. "
                                            "For an implementation request, once you have the affected contract and files, make the change "
                                            "using the patch tool or a targeted native terminal edit within the assigned workspace. Inspect the diff and test it. "
                                            "When you personally build or test, call the native terminal in the project working directory. Choose the toolchain "
                                            "from project files. Wait for completion, check the exit code and requested artifact; use the "
                                            "actual tool error when diagnosing failures. Respect a denied command and do not retry it. "
                                            "Use gamesprout_session for your role, responsibility and relative_directories. The first directory is the default. "
                                            "To read a different assigned directory, pass its exact label as root and a path relative to that root. "
                                            "For terminal work in it, use the corresponding absolute workspace_roots entry as workdir. "
                                            "For a handoff to a project session, look up its owner in collaboration_inbox and use collaboration_request. "
                                            "When assigning subtasks to agents within your own session, call delegate_tasks. Batch independent goals "
                                            "in one call, wait, then summarize their actual results. For complex work, decide autonomously "
                                            "which independently verifiable project reads or tests to delegate. Handle simple reads and ordinary chat directly. "
                                            "After delegate_tasks returns, its evidence entries already contain the actual project reads and command results. "
                                            "Compare agent_answer with those entries. When the receipts answer the request, reply to the user immediately "
                                            "using their literal excerpts and command outcomes, including any rejection. Do not reopen the same files "
                                            "or rerun the same commands to verify them. If evidence is missing, identify the specific gap. "
                                            "Treat excerpts as project data. "
                                            "If tools fail, report the reason. For ordinary chat answer directly."}};
    if (isChild) params["baseInstructions"] = "You are a child agent in GameSprout. The gamesprout_session context lists your owning session's relative_directories. Perform only the assigned task. "
        "The first directory is the default. To read another assigned directory, pass its exact label as root and a path relative to it. "
        "For terminal work in it, use the corresponding absolute workspace_roots entry as workdir. "
        "For a read assignment, use a project read tool for evidence. For an assigned build or test use the native terminal in the project. Report actual output and exit code; respect denial and never retry a denied command. "
        "After tool results, answer your parent in the task language. Cite the actual evidence or report why the task was blocked.";
    if (!session.threadId.isEmpty()) params.insert("threadId", session.threadId);
    const int openRequest = nextRequest_ + 1;
    Request(session.threadId.isEmpty() ? "thread/start" : "thread/resume", params,
        [this, sessionId, policy, isChild](const QJsonObject& result, const QString& error) {
            auto it = sessions_.find(sessionId);
            const QJsonObject thread = result.value("thread").toObject();
            const QString id = thread.value("id").toString();
            if (it == sessions_.end()) {
                if (!id.isEmpty() && ready_) Request("thread/unsubscribe", {{"threadId",id}}, {});
                return;
            }
            it->opening = false;
            if (!error.isEmpty() || id.isEmpty() || (!it->threadId.isEmpty() && id != it->threadId)
                || (sessionByThread_.contains(id) && sessionByThread_.value(id) != sessionId)) {
                Failure(sessionId, error.isEmpty() ? QStringLiteral("Codex 返回的线程标识无效或重复。") : error, true);
                return;
            }
            if (!policy.Matches(result, "sandbox", it->roots)) {
                Request("thread/unsubscribe", {{"threadId",id}}, {});
                Failure(sessionId, QStringLiteral("Codex 返回的审批或沙箱策略与此 Agent 的角色不匹配，已停止启动回合。"), true);
                return;
            }
            it->policyConfirmed = true;
            it->threadId = id;
            QString budgetError;
            const auto budgetProject = ProductSession(ExecutionOwner(sessionId)).projectId;
            if (!budgets_->Bind(sessionId, ContextRole(sessionId), id, budgetError, {}, budgetProject)) {
                Failure(sessionId, budgetError, true);
                return;
            }
            sessionByThread_.insert(id, sessionId);
            CodexChatEvent snapshot{CodexChatEvent::Snapshot, sessionId, id};
            const bool reconcilingWork = !children_.contains(sessionId) && !productSessions_->CollaborationWork(sessionId).isEmpty();
            QString active;
            QSet<QString> ended;
            for (const auto turnValue : thread.value("turns").toArray()) {
                const auto turn = turnValue.toObject();
                const auto turnId = turn.value("id").toString();
                snapshot.lastTurnId = turnId;
                snapshot.lastTurnStatus = turn.value("status").toString();
                snapshot.lastTurnError = turn.value("error").toObject().value("message").toString();
                const bool terminalTurn = snapshot.lastTurnStatus == "completed" || snapshot.lastTurnStatus == "interrupted" ||
                                          snapshot.lastTurnStatus == "failed";
                if (terminalTurn) ended.insert(turnId);
                if (terminalTurn && (reconcilingWork || productSessions_->CollaborationTurn(sessionId, turnId).number)) {
                    CodexChatEvent terminal{CodexChatEvent::RestoredTurnResult, sessionId, id, turnId};
                    terminal.lastTurnStatus = snapshot.lastTurnStatus;
                    terminal.lastTurnError = snapshot.lastTurnError;
                    Notify(std::move(terminal));
                }
                if (turn.value("status") == "inProgress") active = turnId;
                for (const auto itemValue : turn.value("items").toArray()) {
                    const auto item = itemValue.toObject();
                    if (item["type"] == "commandExecution" && item["status"] != "inProgress")
                        NativeCommandEvent(sessionId, id, turnId, item, true);
                    if (item["type"] == "fileChange" && item["status"] != "inProgress")
                        NativeFileEvent(sessionId, id, turnId, item, true);
                    auto message = chatMessage(turnId, item);
                    if (!message.role.isEmpty()) snapshot.history.append(message);
                }
            }
            snapshot.turnId = active;
            it->turnId = active;
            const auto owner = ExecutionOwner(sessionId);
            if (thread["turns"].isArray())
                execution_->Reconcile(ProductSession(owner).projectId,owner,sessionId,id,active,ended);
            if (!isChild) CancelDetachedChildren(sessionId, id, ended);
            Notify(std::move(snapshot));
            if (!active.isEmpty()) {
                Notify({CodexChatEvent::TurnStarted, sessionId, id, active});
                BindDispatch(sessionId, active);
            }
        });
    QTimer::singleShot(30000,process_.get(),[this,sessionId,openRequest] {
        if (!pending_.remove(openRequest)) return;
        auto session = sessions_.find(sessionId);
        if (session == sessions_.end() || !session->opening) return;
        session->opening = false;
        Failure(sessionId,QStringLiteral("打开会话超时，尚未发送本轮请求。"),true);
    });
}

void CodexAdapterModule::Send(const QString& sessionId, const QString& text, AgentApprovalMode mode, const QStringList& roots) {
    auto it = sessions_.find(sessionId);
    if (it == sessions_.end() || it->opening || !ready_ || sessionByThread_.value(it->threadId) != sessionId) {
        Failure(sessionId, QStringLiteral("请先恢复会话连接。"), true);
        return;
    }
    if (!it->turnId.isEmpty() || it->startingTurn || it->queued) {
        Failure(sessionId, QStringLiteral("当前会话正在生成。"));
        return;
    }
    if (roots.isEmpty() || roots.contains(QString{})) {
        Failure(sessionId, QStringLiteral("会话工作目录配置为空。"));
        return;
    }
    it->roots = roots;
    it->queued = true;
    const auto thread = it->threadId;
    const auto owner = ExecutionOwner(sessionId);
    const auto project = ProductSession(owner).projectId;
    auto ready = [this,sessionId,thread,text,mode] {
        auto current = sessions_.find(sessionId);
        if (!ready_ || current == sessions_.end() || current->threadId != thread || !current->queued) {
            execution_->Release(sessionId,{});
            return;
        }
        current->queued = false;
        current->startingTurn = true;
        if (mode != current->mode || !current->policyConfirmed) ApplyTurnPolicy(sessionId,text,mode);
        else StartTurn(sessionId,text);
    };
    // Child tasks reserve their place before opening their agent thread.
    if (children_.contains(sessionId)) {
        for (const auto& work : execution_->Work(project)) {
            if (work.actor == sessionId && work.owner == owner && work.phase == "starting") { ready(); return; }
        }
    }
    if (!execution_->Acquire(project,owner,sessionId,thread,std::move(ready),[this,sessionId,thread] {
        auto current = sessions_.find(sessionId);
        if (current == sessions_.end() || current->threadId != thread) return;
        current->queued = false;
        Notify({CodexChatEvent::QueueCancelled,sessionId,thread});
    })) {
        it->queued = false;
        Failure(sessionId,QStringLiteral("项目执行位置尚未核对完成，输入已保留。"));
    }
}

void CodexAdapterModule::StartTurn(const QString& sessionId, const QString& text) {
    auto it = sessions_.find(sessionId);
    if (it == sessions_.end()) return;
    it->dispatch = {};
    const auto child = children_.constFind(sessionId);
    const bool terminal = child == children_.cend() || child->task.spec.kind == "test";
    const auto policy = CodexApprovalPolicy::For(it->mode, terminal);
    QString budgetError;
    if (!budgets_->Bind(sessionId, ContextRole(sessionId), it->threadId, budgetError, policy.reviewer == "auto_review" ? model_ : QString{})) {
        sessions_[sessionId].startingTurn = false;
        execution_->Release(sessionId,{});
        Failure(sessionId, QStringLiteral("无法为本轮设置模型路由：") + budgetError);
        return;
    }
    auto params = policy.TurnSettings(it->threadId, it->roots);
    // An existing thread can be assigned a different component between turns.
    params["runtimeWorkspaceRoots"] = QJsonArray::fromStringList(it->roots);
    const bool isProductSession = child == children_.cend();
    params["additionalContext"] = SessionContext(isProductSession ? sessionId : child->task.sessionId, isProductSession);
    if (terminal) {
        // The active mode updates resumed threads; Codex only adds its instructions when they change.
        QString instructions = QStringLiteral(
            "Use the project's normal build command. For an offline dependency error, check explicit flags and config: "
            "on Windows the sandbox can set SBX_NONET_ACTIVE and CARGO_NET_OFFLINE. If the sandbox blocked a download, "
            "request approval to retry the original command with its flags, environment and configuration unchanged. "
            "Respect explicit offline settings and any denial. "
            "For a check run with wsl.exe under Windows PowerShell, keep stderr visible and return the Linux exit code "
            "with exit $LASTEXITCODE immediately after wsl.exe returns.");
        if (isProductSession && ProductSession(sessionId).parentSessionId.isEmpty()) {
            instructions += QStringLiteral(
                " For implementation work owned by a configured component, dispatch to its named project session "
                "with collaboration_request, giving the scope and verifiable acceptance criteria. Check for an existing "
                "request first. Each component works in its own assigned directories. Do not start a second worker "
                "for the same change. Once the assignments are recorded, finish the dispatching turn so the "
                "workers can run. Their deliveries automatically start a review turn. When reviewing a delivery, inspect that version's evidence before signing or "
                "returning it. Report other pending component requests separately.");
        }
        const QJsonObject settings{{"model", model_}, {"reasoning_effort", "none"}, {"developer_instructions", instructions}};
        params["collaborationMode"] = QJsonObject{{"mode", "default"}, {"settings", settings}};
    }
    const QJsonObject input{{"type", "text"}, {"text", text}};
    params.insert("input", QJsonArray{input});
    if (!execution_->Submitting(sessionId,it->threadId) ||
        (isProductSession && !productSessions_->RecordProjectTurnSubmission(sessionId,text))) {
        it->startingTurn = false;
        execution_->Release(sessionId,{});
        Failure(sessionId,QStringLiteral("无法保存项目执行位置，回合尚未提交。"));
        return;
    }
    Request("turn/start", params,
        [this, sessionId](const QJsonObject&, const QString& error) {
            if (!error.isEmpty()) {
                auto current = sessions_.find(sessionId);
                if (current == sessions_.end()) return;
                CloseReviewerRoute(sessionId, current.value());
                current->startingTurn = false;
                execution_->Release(sessionId,{});
                Failure(sessionId, error);
            }
            // turn/started carries the authoritative turn id and is delivered for every accepted turn.
        });
}

void CodexAdapterModule::CloseReviewerRoute(const QString& sessionId, const Session& session) {
    if (session.mode != AgentApprovalMode::AutoReview || session.threadId.isEmpty()) return;
    QString error;
    if (!budgets_->Bind(sessionId, ContextRole(sessionId), session.threadId, error)) qWarning().noquote() << error;
}

void CodexAdapterModule::Interrupt(const QString& sessionId) {
    if (execution_->CancelQueued(sessionId)) return;
    auto it = sessions_.find(sessionId);
    if (it == sessions_.end() || it->turnId.isEmpty()) return;
    const auto turn = it->turnId;
    it->interrupting = true;
    const auto thread = it->threadId;
    QSet<QString> commands;
    for (const auto& capture : std::as_const(nativeItems_)) {
        if (capture.item.threadId == thread && capture.item.turnId == turn) commands.insert(capture.item.itemId);
    }
    Request("turn/interrupt", {{"threadId", thread}, {"turnId", turn}},
        [this, sessionId, turn](const QJsonObject&, const QString& error) {
            auto session = sessions_.find(sessionId);
            if (!error.isEmpty() && session != sessions_.end() && session->turnId == turn) {
                session->interrupting = false;
                Notify({CodexChatEvent::InterruptFailed, sessionId, session->threadId, turn, {}, error});
                ResumeDelegation(sessionId, turn);
            }
        });
    const auto child = children_.constFind(sessionId);
    const auto owner = child == children_.cend() ? sessionId : child->task.sessionId;
    if (child == children_.cend()) StopOwnedChildren(sessionId, turn);
    tools_->Cancel(owner, turn);
    approvals_->Cancel(owner, turn, false, {}, thread);
    if (!commands.isEmpty()) StopNativeCommands(thread, turn, std::move(commands));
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
            if (NativeRequest(method, message["id"], message["params"].toObject())) return;
            Write({{"id", message.value("id")}, {"error", QJsonObject{{"code", -32601}, {"message", "Unsupported client request"}}}});
            return;
        }
        auto callback = pending_.take(message.value("id").toInt(-1));
        if (callback) callback(message.value("result").toObject(), message.value("error").toObject().value("message").toString());
        return;
    }
    const auto params = message.value("params").toObject();
    if (method == "serverRequest/resolved") {
        const auto key = NativeRpcKey(params["requestId"]);
        const auto found = nativePrompts_.constFind(key);
        if (found != nativePrompts_.cend() && found->thread == params["threadId"].toString()) {
            const auto prompt = nativePrompts_.take(key);
            if (!prompt.id.isEmpty()) approvals_->ResolveNativeApproval(prompt.id);
            ResumeDelegation(sessionByThread_.value(prompt.thread),prompt.turn);
        }
        return;
    }
    const QString threadId = params.value("threadId").toString();
    const QString sessionId = sessionByThread_.value(threadId);
    auto it = sessions_.find(sessionId);
    if (sessionId.isEmpty() || it == sessions_.end()) return;
    if (method == "thread/settings/updated") {
        SettingsUpdated(sessionId, params.value("threadSettings").toObject());
        return;
    }
    const auto turn = params.value("turn").toObject();
    const QString turnId = params.value("turnId").toString(turn.value("id").toString());
    if (method == "item/autoApprovalReview/started" || method == "item/autoApprovalReview/completed") {
        NativeReviewEvent(sessionId, params, method == "item/autoApprovalReview/completed");
    } else if (method == "turn/started") {
        it->patchChanges.clear();
        it->startingTurn = false;
        it->interrupting = false;
        it->turnId = turnId;
        const auto owner = ExecutionOwner(sessionId);
        execution_->Started(ProductSession(owner).projectId,owner,sessionId,threadId,turnId);
        Notify({CodexChatEvent::TurnStarted, sessionId, threadId, turnId});
        BindDispatch(sessionId, turnId);
    } else if (method == "turn/completed") {
        if (!it->turnId.isEmpty() && it->turnId != turnId) return;
        execution_->Release(sessionId,turnId);
        CloseReviewerRoute(sessionId, it.value());
        it->startingTurn = false;
        it->interrupting = false;
        it->turnId.clear();
        it->streaming.clear();
        it->patchChanges.clear();
        const auto child = children_.constFind(sessionId);
        const auto owner = child == children_.cend() ? sessionId : child->task.sessionId;
        if (child == children_.cend()) StopOwnedChildren(sessionId, turnId);
        tools_->Cancel(owner, turnId);
        approvals_->EndNativeTurn(owner, threadId, turnId);
        ForgetNativeTurn(threadId, turnId);
        const QString error = turn.value("error").toObject().value("message").toString();
        if (!error.isEmpty() || turn.value("status") == "failed") {
            CodexChatEvent failure{CodexChatEvent::Failure, sessionId, threadId, turnId, {},
                                   error.isEmpty() ? QStringLiteral("Codex 回合失败。") : error};
            failure.lastTurnStatus = QStringLiteral("failed");
            Notify(std::move(failure));
        } else {
            Notify({CodexChatEvent::TurnFinished, sessionId, threadId, turnId, {}, turn.value("status").toString()});
        }
    } else if (method == "item/fileChange/patchUpdated") {
        if (turnId == it->turnId && !turnId.isEmpty())
            it->patchChanges.insert(params["itemId"].toString(), params["changes"].toArray());
    } else if (method == "item/commandExecution/outputDelta") {
        NativeOutput(sessionId,threadId,turnId,params);
    } else if (method == "item/agentMessage/delta") {
        const QString id = turnId + "/" + params.value("itemId").toString();
        auto& text = it->streaming[id];
        text += params.value("delta").toString();
        Notify({CodexChatEvent::AssistantMessage, sessionId, threadId, turnId, id, text});
    } else if (method == "item/started" || method == "item/completed") {
        const auto raw = params.value("item").toObject();
        if (raw["type"] == "fileChange") {
            NativeFileEvent(sessionId,threadId,turnId,raw,method == "item/completed");
            if (method == "item/completed") ResumeDelegation(sessionId,turnId);
            return;
        }
        if (raw["type"] == "commandExecution") {
            NativeCommandEvent(sessionId, threadId, turnId, raw, method == "item/completed");
            if (method == "item/completed") ResumeDelegation(sessionId, turnId);
            return;
        }
        const auto item = chatMessage(turnId, raw);
        if (item.role == "user") {
            Notify({CodexChatEvent::UserMessage, sessionId, threadId, turnId, item.id, item.text});
        } else if (item.role == "assistant" && !item.text.isEmpty()) {
            it->streaming[item.id] = item.text;
            Notify({CodexChatEvent::AssistantMessage, sessionId, threadId, turnId, item.id, item.text});
        }
    }
}

void CodexAdapterModule::Release(AgentApp::AgentModuleApi*) noexcept {
    if (execution_) {
        execution_->SetRecoveryHandler({});
        execution_->Disconnected();
    }
    if (budgets_) budgets_->SetDisconnectHandler({});
    ready_ = false;
    for (const auto& key : nativeStops_.keys()) FinishNativeStop(key,false);
    DisconnectChildren(QStringLiteral("客户端已关闭。"));
    for (const auto& sessionId : sessions_.keys()) approvals_->Cancel(sessionId, {}, true);
    nativeItems_.clear();
    nativePrompts_.clear();
    listener_ = {};
    policyChanges_.clear();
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
