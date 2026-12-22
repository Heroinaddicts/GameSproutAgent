#include "ICodexAdapterModule.h"
#include "IModelSettings.h"
#include "IProjectModule.h"
#include "ISessionModule.h"

#include <QApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QMainWindow>
#include <QStringList>
#include <cstdio>
#include <stdexcept>

namespace {
// FileChangeRequestApproval carries identity but no patch. Bind the single
// permitted test edit to the live native thread, turn and exact patch bytes.
QString editId(const QString& thread, const QString& turn) {
    const auto bytes = thread.toUtf8() + '\n' + turn.toUtf8()
        + "\n*** Begin Patch\n*** Add File: created.txt\n+created\n*** Update File: existing.txt\n@@\n-seed\n+updated\n*** End Patch";
    return "edit_" + QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex().left(32));
}

class RealClientView final : public AgentApp::IAgentView {
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    IModelSettings* settings_ = nullptr;
    ICodexAdapterModule* adapter_ = nullptr;
    quint64 subscription_ = 0, nativeSubscription_ = 0;
    QString deleting_;
    QStringList deleted_;
    QString phase_;
    QString failure_, previousProject_, importedThread_;
    QStringList permissions_;
    QJsonObject activity_;
    QJsonObject emptyBinding_;
    QJsonObject history_;
    QString branch_;
    int pendingProbes_ = 0;
    bool listOk_ = false, readOk_ = false;
    bool deletedReadFailed_ = false, disconnected_ = false;
    int lists_ = 0;
    bool unexpectedList_ = false;
    QElapsedTimer clock_;
    bool workspace_ = false;
    QString editApprovalTurn_, deniedTurn_, grantThread_;
    QJsonArray beforeFollowup_;
    QString steeringTurn_, queuedId_;
    QStringList startedTurns_, endedTurns_, submitted_, deferredReads_;
    bool awaitingSubmission_ = false;
    QJsonArray nativeInputs_;
    enum Stage { Setup, ProjectPending, ProjectOpened, RequestFull, Created, Sent, Reopen, Restricting,
                 Reassigned, RestoringWrite, Restored, CheckPlan, CheckDefault, HistoryPending, NoMatch, Searched, Forked,
                 Archived, ArchiveList, Unarchived, BranchLoaded, OriginalLoaded, BranchDeleted,
                 Followup, Renaming, Stopping, Enqueuing, Steering, Draining,
                 Erase, Deleting, Confirm, Checking, AddEmpty, Empty, NamedEmpty, InspectEmpty, Finished } stage_ = Setup;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        if (!AgentGetModule(api, projects_, ProjectModule) || !AgentGetModule(api, sessions_, SessionModule)
            || !AgentGetModule(api, adapter_, CodexAdapterModule))
            return false;
        settings_ = dynamic_cast<IModelSettings*>(projects_);
        return settings_ != nullptr;
    }

    bool Launch(AgentApp::AgentViewApi*) override {
        const QDir root(qEnvironmentVariable("AGENT_FIXTURE_ROOT"));
        if (!root.isAbsolute() || QFileInfo(projects_->DataDirectory()) != QFileInfo(root.filePath("profile"))
            || qEnvironmentVariableIsSet("AGENTAPP_CODEX_EXE") || QGuiApplication::platformName() != "offscreen")
            return false;
        phase_ = qEnvironmentVariable("AGENT_REAL_PASS");
        if (phase_ == "restore") stage_ = Restored;
        else if (phase_ == "reopen") stage_ = Reopen;
        else if (phase_ == "workspace") workspace_ = true;
        else if (phase_ == "followup") stage_ = Followup;
        else if (phase_ == "erase") stage_ = Erase;
        else if (phase_ == "confirm" || phase_ == "confirm-empty") stage_ = Confirm;
        else if (phase_ == "name-empty") stage_ = AddEmpty;
        else if (phase_ == "erase-empty") stage_ = InspectEmpty;
        else if (phase_ != "send" && phase_ != "interrupt" && phase_ != "stop" && phase_ != "steer") return false;
        // A short command can start and finish between two window updates.
        subscription_ = sessions_->Subscribe([this] {
            if (stage_ != Sent || !activity_.isEmpty()) return;
            const auto state = sessions_->Snapshot();
            if (!state["busy"].toBool()) return;
            const auto rows = state["threads"].toArray();
            if (rows.size() != 1) return;
            const auto row = rows.first().toObject();
            if (row["id"] != state["threadId"] || row["canDelete"] != false) return;
            const auto entries = row["activities"].toArray();
            for (const auto& value : entries) {
                const auto activity = value.toObject();
                const auto needle = phase_ == "stop" ? "stop-fixture" : "existing.txt";
                if (activity["detail"].toString().contains(needle)) {
                    activity_ = activity;
                    break;
                }
            }
        });
        // A thread with no user preview can be absent from a normal list
        // even before deletion. Require the matching native notification.
        nativeSubscription_ = adapter_->Subscribe([this](const QString& method, const QJsonObject& params, QJsonValue) {
            if (stage_ == Sent || stage_ == Stopping || (phase_ == "steer" && stage_ != Created)) {
                const auto turn = params["turn"].toObject();
                if (method == "turn/started") startedTurns_.append(turn["id"].toString());
                if (method == "turn/completed") {
                    const auto expected = phase_ == "stop" ? "interrupted" :
                                          phase_ == "interrupt" ? "failed" : "completed";
                    if (turn["status"] != expected) failure_ = "Unexpected native terminal status";
                    endedTurns_.append(turn["id"].toString());
                }
                const auto item = params["item"].toObject();
                if (method == "item/started" && item["type"] == "userMessage")
                    nativeInputs_.append(QJsonObject{{"thread", params["threadId"]}, {"turn", params["turnId"]},
                        {"client", item["clientId"]}, {"content", item["content"]}});
            }
            if (method == "thread/deleted") deleted_.append(params["threadId"].toString());
            if (method == "client/disconnected" && stage_ == Checking) disconnected_ = true;
            if (method == "thread/settings/updated" && (stage_ == CheckPlan || stage_ == CheckDefault ||
                (stage_ == Created && !grantThread_.isEmpty()))) {
                const auto settings = params["threadSettings"].toObject();
                const auto policy = settings["sandboxPolicy"].toObject();
                if (params["threadId"] != (stage_ == Created ? grantThread_ : qEnvironmentVariable("AGENT_REAL_THREAD"))
                    || settings["approvalPolicy"] != "never" || policy["type"] != "dangerFullAccess"
                    || (stage_ != Created &&
                        settings["collaborationMode"].toObject()["mode"] != (stage_ == CheckPlan ? "plan" : "default")))
                    failure_ = "Native settings did not retain confirmed access on the original thread";
                permissions_.append(policy["type"].toString());
            }
            if (method == "thread/settings/updated" && params["threadId"] == importedThread_
                && (stage_ == Restricting || stage_ == RestoringWrite)) {
                const auto settings = params["threadSettings"].toObject();
                const auto policy = settings["sandboxPolicy"].toObject();
                if (settings["approvalPolicy"] != "on-request" || policy["networkAccess"] != false
                    || policy["type"] != (stage_ == Restricting ? "readOnly" : "workspaceWrite"))
                    failure_ = "Unexpected effective native permissions";
                permissions_.append(policy["type"].toString());
            }
        });
        clock_.start();
        return subscription_ != 0 && nativeSubscription_ != 0;
    }

    void openProject(const QString& path) {
        stage_ = ProjectPending;
        projects_->OpenProject(path, {}, [this, path](QString error) {
            const auto list = projects_->Projects();
            if (!error.isEmpty() || list.size() != 1 || list.first().id.isEmpty()
                || list.first().id == previousProject_ || list.first().id != projects_->ActiveProjectId()
                || QFileInfo(list.first().path) != QFileInfo(path)) {
                failure_ = error.isEmpty() ? QStringLiteral("Missing new native project identity") : error;
                return;
            }
            stage_ = previousProject_.isEmpty() ? ProjectOpened : Reassigned;
        });
    }

    void reimportProject(const QString& path) {
        stage_ = ProjectPending;
        projects_->RemoveProject(previousProject_, [this, path](QString error) {
            if (!error.isEmpty() || !projects_->Projects().isEmpty() || !projects_->ActiveProjectId().isEmpty()) {
                failure_ = error.isEmpty() ? QStringLiteral("Native project was not removed") : error;
                return;
            }
            // The same native thread must survive the gap without a project.
            adapter_->Request("thread/read", {{"threadId", importedThread_}, {"includeTurns", false}},
                [this, path](QJsonObject reply, QString fault) {
                    const auto thread = reply.value("thread").toObject();
                    if (!fault.isEmpty() || thread["id"] != importedThread_ || !thread["projectId"].isNull())
                        failure_ = "Project deletion failed to unassign the original thread";
                    else openProject(path);
                });
        });
    }

    void confirmGone() {
        // An initially empty widget is not proof of deletion. Query the native
        // store (including archived threads) after a desktop refresh.
        stage_ = Checking;
        lists_ = 0;
        sessions_->Refresh();
        if (phase_ == "confirm-empty") {
            const auto expected = qEnvironmentVariable("AGENT_REAL_THREAD");
            if (expected.isEmpty()) throw std::runtime_error("Missing deleted thread ID");
            ++pendingProbes_;
            adapter_->Request("thread/read", {{"threadId", expected}, {"includeTurns", false}},
                [this](const QJsonObject& result, const QString& error) {
                    deletedReadFailed_ = adapter_->Ready() && !error.isEmpty() && result.isEmpty();
                    --pendingProbes_;
                });
        }
        for (bool archived : {false, true}) {
            adapter_->Request("thread/list", {{"modelProviders", QJsonArray{}},
                {"sourceKinds", QJsonArray{"appServer", "vscode", "subAgent", "subAgentThreadSpawn"}},
                {"archived", archived}}, [this](const QJsonObject& result, const QString& error) {
                    if (!error.isEmpty() || !result["data"].isArray() || !result["data"].toArray().isEmpty()
                        || !result["nextCursor"].toString().isEmpty()) unexpectedList_ = true;
                    ++lists_;
                });
        }
    }

    void inspectEmpty() {
        // Observe both native APIs independently. Neither result is used to
        // populate the SessionModule snapshot or to select a deletion target.
        const auto expected = qEnvironmentVariable("AGENT_REAL_THREAD");
        if (expected.isEmpty()) throw std::runtime_error("Missing named empty thread ID");
        stage_ = Erase;
        pendingProbes_ = 2;
        adapter_->Request("thread/list", {{"modelProviders", QJsonArray{}},
            {"sourceKinds", QJsonArray{"appServer", "vscode"}}},
            [this, expected](const QJsonObject& result, const QString& error) {
                listOk_ = error.isEmpty() && result["data"].isArray();
                bool listed = false;
                for (const auto& row : result["data"].toArray())
                    listed |= row.toObject()["id"] == expected;
                // A regular list can omit threads whose preview is empty.
                std::fprintf(stderr, "REAL_EMPTY listOk=%d listed=%d\n", int(listOk_), int(listed));
                --pendingProbes_;
            });
        adapter_->Request("thread/read", {{"threadId", expected}, {"includeTurns", false}},
            [this, expected](const QJsonObject& result, const QString& error) {
                const auto thread = result["thread"].toObject();
                const bool found = error.isEmpty() && thread["id"] == expected;
                const bool named = thread["name"] == QStringLiteral("离线改名验证");
                const bool blank = thread["preview"].isString() && thread["preview"].toString().isEmpty();
                readOk_ = found && named && blank;
                std::fprintf(stderr, "REAL_EMPTY readOk=%d named=%d previewEmpty=%d\n",
                    int(found), int(named), int(blank));
                --pendingProbes_;
            });
    }

    void historyAction(const QString& action, const QString& value, Stage next) {
        stage_ = HistoryPending;
        sessions_->HistoryAction(action, value, [this, action, next](QJsonObject result, QString error) {
            if (!error.isEmpty()) {
                failure_ = action + " failed: " + error;
                return;
            }
            history_[next == NoMatch ? QStringLiteral("noMatch") : action] = result;
            stage_ = next;
        });
    }

    // Exercise the actual history actions on a persisted, renamed thread.
    // Wait for native refreshes and descendant checks, never submit a turn.
    void historyStep(const QJsonObject& state, const QJsonArray& rows) {
        if (stage_ == HistoryPending || !state["canRemoveProject"].toBool()) return;
        const auto source = qEnvironmentVariable("AGENT_REAL_THREAD");
        if (state["threadId"] != (stage_ == BranchLoaded ? branch_ : source))
            throw std::runtime_error("History operation changed the selected thread");
        if (state["permission"] != (stage_ == BranchLoaded ? "read-only" : "danger-full-access"))
            throw std::runtime_error("History operation changed the original or fork's permission");
        if (stage_ == CheckPlan || stage_ == CheckDefault) {
            const bool plan = stage_ == CheckPlan;
            if (permissions_.size() < (plan ? 1 : 2)) return;
            if (state["planMode"] != plan) throw std::runtime_error("Missing native mode change");
            if (!plan) return historyAction("search", "absent-history-title", NoMatch);
            stage_ = CheckDefault;
            return sessions_->SetPlanMode(false);
        }
        if (stage_ == NoMatch)
            return historyAction("search", QStringLiteral("改名"), Searched);
        if (stage_ == Searched) return historyAction("fork", source, Forked);
        if (stage_ == Forked) {
            branch_ = history_.value("fork").toObject()["id"].toString();
            if (branch_.isEmpty() || branch_ == source)
                throw std::runtime_error("Fork did not return an independent thread");
        }
        QJsonObject branch;
        bool original = false;
        for (const auto& value : rows) {
            const auto row = value.toObject();
            if (row["id"] == source) original = true;
            if (row["id"] == branch_) branch = row;
        }
        if (!original) throw std::runtime_error("History operation lost the original thread");
        if (stage_ == Archived || stage_ == ArchiveList) {
            if (rows.size() != 1 || !branch.isEmpty())
                throw std::runtime_error("Archived thread remained visible");
            if (stage_ == Archived) return historyAction("archived", {}, ArchiveList);
            return historyAction("unarchive", branch_, Unarchived);
        }
        if (stage_ == BranchDeleted) {
            if (deleted_.isEmpty()) return;
            if (deleted_ != QStringList{branch_} || rows.size() != 1 || !branch.isEmpty())
                throw std::runtime_error("Deletion did not remove only the fork");
            history_["deleted"] = deleted_.first();
            return finish(state, rows.first().toObject());
        }
        if (rows.size() != 2 || !branch["canDelete"].toBool() || branch["isSubAgent"].toBool(true)
            || !branch["parentThreadId"].toString().isEmpty())
            throw std::runtime_error("Fork is not an independent idle root");
        if (stage_ == Forked) return historyAction("archive", branch_, Archived);
        if (stage_ == Unarchived) {
            if (history_.value("unarchive").toObject()["id"] != branch_)
                throw std::runtime_error("Recovered another archive");
            stage_ = BranchLoaded;
            return sessions_->SelectThread(branch_);
        }
        if (stage_ == BranchLoaded) {
            history_["branch"] = QJsonObject{{"thread", state["threadId"]}, {"project", state["projectId"]},
                {"permission", state["permission"]}, {"messages", state["messages"]}};
            stage_ = OriginalLoaded;
            return sessions_->SelectThread(source);
        }
        if (stage_ != OriginalLoaded) throw std::runtime_error("Unexpected history operation");
        stage_ = BranchDeleted;
        sessions_->DeleteThread(branch_);
    }

    void submit(const QString& text) {
        if (awaitingSubmission_) throw std::runtime_error("Overlapping client submission");
        awaitingSubmission_ = true;
        sessions_->Send(text, {}, [this](QJsonObject result, QString error) {
            const auto id = result["clientUserMessageId"].toString();
            if (!awaitingSubmission_ || id.isEmpty() || submitted_.contains(id) || !error.isEmpty())
                failure_ = "Missing or repeated native queue acknowledgment";
            awaitingSubmission_ = false;
            submitted_.append(id);
        });
    }

    void controlTurn(const QJsonObject& state) {
        const QDir root(qEnvironmentVariable("AGENT_FIXTURE_ROOT"));
        const auto active = state["activeTurnId"].toString();
        const auto queue = state["queued"].toArray();
        if (awaitingSubmission_) return;
        if (!state["error"].toString().isEmpty() || state["permission"] != "read-only")
            throw std::runtime_error("Control turn lost its read-only binding");
        if (stage_ == Sent) {
            if (!root.exists("active-request") || !state["canSend"].toBool() || submitted_.size() != 1) return;
            if (active.isEmpty() || startedTurns_ != QStringList{active} || !queue.isEmpty())
                throw std::runtime_error("Expected one active turn before enqueue");
            steeringTurn_ = active;
            stage_ = Enqueuing;
            submit("Queue one independent question.");
        } else if (stage_ == Enqueuing) {
            if (queue.isEmpty() || submitted_.size() != 2 || !state["canSteerNow"].toBool()) return;
            queuedId_ = queue.first().toObject()["id"].toString();
            if (active != steeringTurn_ || queue.size() != 1 || queuedId_.isEmpty()
                || queue.first().toObject()["text"] != "Queue one independent question.")
                throw std::runtime_error("Wrong native queue before immediate steering");
            stage_ = Steering;
            sessions_->SteerNow("Adjust the current answer once.", {}, [this, root](QJsonObject draft, QString error) {
                const auto view = sessions_->Snapshot();
                const auto queued = view["queued"].toArray();
                if (stage_ != Steering || !draft.isEmpty() || !error.isEmpty() || submitted_.size() != 2
                    || view["activeTurnId"] != steeringTurn_ || queued.size() != 1
                    || queued.first().toObject()["id"] != queuedId_)
                    failure_ = "Direct steer failed, moved a queued input or changed the receipt";
                stage_ = Draining;
                QFile release(root.filePath("steer-accepted"));
                if (!release.open(QIODevice::WriteOnly | QIODevice::NewOnly))
                    failure_ = "Cannot release the loopback response";
            });
        } else if (stage_ == Draining && endedTurns_.size() >= 2 && state["canSend"].toBool() && queue.isEmpty()) {
            if (startedTurns_ != endedTurns_ || endedTurns_.size() != 2 || endedTurns_.first() != steeringTurn_
                || endedTurns_.last() == steeringTurn_ || submitted_.size() != 2 || !state["steerRecovery"].toObject().isEmpty()
                || state["steerConfirming"].toBool() || state["canSteerNow"].toBool())
                throw std::runtime_error("Unexpected completion, stale recovery or duplicate submission");
            finish(state, {});
        }
    }

    void Update(AgentApp::AgentViewApi*) override {
        if (stage_ == Finished) return;
        const auto state = sessions_->Snapshot();
        if (!failure_.isEmpty()) throw std::runtime_error(failure_.toStdString());
        if (clock_.elapsed() > 65000) {
            std::fprintf(stderr, "Real client stage %d: %s\n", int(stage_), qPrintable(state["error"].toString()));
            throw std::runtime_error("Missing native result");
        }
        if (disconnected_) throw std::runtime_error("Disconnected while verifying native deletion");
        if (!state["ready"].toBool() || !projects_->ProjectsReady() || stage_ == ProjectPending) return;
        const auto project = QDir(qEnvironmentVariable("AGENT_FIXTURE_ROOT")).filePath("project");
        const auto pending = state["requests"].toArray();
        if (!pending.isEmpty()) {
            const auto request = pending.first().toObject();
            const auto params = request["params"].toObject();
            const auto turn = params["turnId"].toString(), item = params["itemId"].toString();
            const bool edit = item == editId(state["threadId"].toString(), turn);
            std::fprintf(stdout, "REAL_APPROVAL method=%s edit=%d guard=%d grant=%d\n",
                qPrintable(request["method"].toString()), int(edit), int(item == "guard_fixture"),
                int(!params["grantRoot"].toString().isEmpty()));
            if (!workspace_ || stage_ != Sent || pending.size() != 1 || state["permission"] != "workspace-write"
                || request["method"] != "item/fileChange/requestApproval" || params["threadId"] != state["threadId"]
                || turn.isEmpty() || !deniedTurn_.isEmpty() || (!edit && item != "guard_fixture")
                || (!editApprovalTurn_.isEmpty() && (edit || turn != editApprovalTurn_))
                || (edit && !params["grantRoot"].toString().isEmpty())) {
                std::fprintf(stderr, "Unexpected fixture approval method=%s item=%s bound=%d\n",
                    qPrintable(request["method"].toString()), qPrintable(item), int(params["threadId"] == state["threadId"]));
                throw std::runtime_error("Unexpected approval request");
            }
            // Some platform sandboxes require a single patch approval. Never
            // accept a session-wide grant, a shell or a protected-file change.
            if (edit) {
                QString error;
                AgentProject checked;
                const QFileInfo original(QDir(project).filePath("existing.txt"));
                const QFileInfo target(QDir(project).filePath("created.txt"));
                if (!projects_->CheckProjectRoot(state["projectId"].toString(), checked, error)
                    || QFileInfo(checked.path) != QFileInfo(project)
                    || !original.isFile() || original.isSymLink() || target.exists() || target.isSymLink())
                    throw std::runtime_error("Wrong fixture project or unexpected file state");
                editApprovalTurn_ = turn;
            }
            else deniedTurn_ = turn;
            sessions_->Respond(request["id"], {{"decision", edit ? "accept" : "decline"}});
            return;
        }
        const auto permission = phase_ == "steer" ? QStringLiteral("read-only") :
            workspace_ ? QStringLiteral("workspace-write") : QStringLiteral("danger-full-access");
        if (stage_ == Setup) {
            const int port = qEnvironmentVariableIntValue("AGENT_REAL_PORT");
            if (port <= 0 || port > 65535 || !projects_->Projects().isEmpty())
                throw std::runtime_error("Invalid loopback port or profile");
            const auto url = QStringLiteral("http://127.0.0.1:%1/v1").arg(port);
            QString error;
            const auto model = workspace_ ? QStringLiteral("gpt-5.5") : QStringLiteral("gpt-5.4");
            stage_ = ProjectPending;
            if (!settings_->SaveModelSettings({{{"local", "Loopback", url, model, {}, 0}}, "local"}, error,
                    [this, project, model, url](QString issue) {
                        if (!issue.isEmpty()) {
                            failure_ = issue;
                            return;
                        }
                        AgentModelProfile active;
                        if (settings_->ModelSettings().defaultId != "local" ||
                            !settings_->ResolveModelProfile({}, active, issue) || active.id != "local" ||
                            active.model != model || active.baseUrl != url) {
                            failure_ = "Model confirmation did not publish the selected loopback service";
                            return;
                        }
                        openProject(project);
                    }))
                throw std::runtime_error(error.toStdString());
            return;
        }
        AgentModelProfile model;
        QString modelError;
        if (!settings_->ResolveModelProfile("local", model, modelError)) {
            if (!settings_->ModelSettingsLoadError().isEmpty()) throw std::runtime_error(modelError.toStdString());
            return;
        }
        if (stage_ == ProjectOpened) {
            if (state["projectId"] != projects_->ActiveProjectId()) return;
            stage_ = phase_ == "interrupt" ? RequestFull : Created;
            sessions_->NewThread(projects_->ActiveProjectId(), "local",
                                 stage_ == RequestFull ? QStringLiteral("workspace-write") : permission);
            return;
        }
        const auto rows = state["threads"].toArray();
        if (phase_ == "steer" && stage_ != Created) return controlTurn(state);
        if (stage_ == AddEmpty || stage_ == InspectEmpty) {
            if (state["projectId"].toString().isEmpty()) return;
            if (stage_ == InspectEmpty) return inspectEmpty();
            if (!rows.isEmpty()) throw std::runtime_error("Deleted conversation reappeared at startup");
            stage_ = Empty;
            sessions_->NewThread(projects_->ActiveProjectId(), "local", "workspace-write");
            return;
        }
        if ((stage_ == Erase || stage_ == Deleting || stage_ == Renaming || stage_ == Empty || stage_ == NamedEmpty)
            && !state["error"].toString().isEmpty())
            throw std::runtime_error(state["error"].toString().toStdString());
        if (stage_ == Confirm || stage_ == Deleting) {
            if (stage_ == Deleting && (!rows.isEmpty() || deleted_.isEmpty())) return;
            if (state["projectId"].toString().isEmpty()) return;
            confirmGone();
            return;
        }
        if (stage_ == Checking) {
            if (lists_ != 2 || pendingProbes_) return;
            if (phase_ == "confirm-empty" && !deletedReadFailed_)
                throw std::runtime_error("Deleted empty thread still readable after restart");
            if (deleted_ != (deleting_.isEmpty() ? QStringList{} : QStringList{deleting_})
                || unexpectedList_ || !rows.isEmpty() || !state["threadId"].toString().isEmpty()
                || !state["messages"].toArray().isEmpty() || !state["error"].toString().isEmpty())
                throw std::runtime_error("Native deletion did not clear the thread and history");
            if (phase_ == "confirm") {
                phase_ = "empty";
                stage_ = Empty;
                sessions_->NewThread(projects_->ActiveProjectId(), "local", "workspace-write");
                return;
            }
            return finish(state, {});
        }
        if (stage_ == Sent && phase_ == "stop" && !activity_.isEmpty() && state["busy"].toBool()) {
            stage_ = Stopping;
            sessions_->Stop(state["threadId"].toString(), state["activeTurnId"].toString());
            return;
        }
        if (phase_ == "erase-empty") {
            if (pendingProbes_) return;
            if (!listOk_ || !readOk_) throw std::runtime_error("Named empty thread missing from native storage");
        }
        if (phase_ == "restore" && stage_ != Restored && !state["error"].toString().isEmpty())
            throw std::runtime_error(state["error"].toString().toStdString());
        if (state["busy"].toBool() || awaitingSubmission_ || !state["canSend"].toBool()) return;
        if (stage_ == Sent || stage_ == Stopping) {
            if (endedTurns_.isEmpty()) return;
            const auto input = nativeInputs_.at(0).toObject();
            if (endedTurns_.size() != 1 || startedTurns_ != endedTurns_ || submitted_.size() != 1
                || nativeInputs_.size() != 1 || input["turn"] != endedTurns_.first()
                || input["thread"] != state["threadId"] || input["client"] != submitted_.first())
                throw std::runtime_error("Submission did not match one user message on its original turn");
        }
        if (state["permissionConfirmed"] != true || state["permissionPending"] != false)
            throw std::runtime_error("Input became available before native permission confirmation");
        if (state["projectId"] != projects_->ActiveProjectId() || state["profileId"] != "local"
            || state["threadId"].toString().isEmpty() || !state["error"].toString().isEmpty())
            throw std::runtime_error("Invalid native session binding");
        if (phase_ == "restore" || stage_ == Followup) {
            for (const auto& entry : state["messages"].toArray()) {
                const auto row = entry.toObject();
                if (!row["outputDeferred"].toBool()) continue;
                if (row["outputLoading"].toBool()) return;
                const auto key = QString::number(stage_) + "/" + state["threadId"].toString();
                if (row["role"] != "tool" || row["id"] != "edit_fixture" || row["turnId"].toString().isEmpty()
                    || row["outputType"] != "commandExecution" || deferredReads_.contains(key))
                    throw std::runtime_error("Deferred command was misidentified or still empty after a native read");
                deferredReads_.append(key);
                return sessions_->ReadOutput(row["turnId"].toString(), row["id"].toString());
            }
        }
        if (phase_ == "restore" && stage_ != Restored) return historyStep(state, rows);
        const auto row = rows.isEmpty() ? QJsonObject{} : rows.first().toObject();
        const auto id = state["threadId"].toString();
        if (rows.size() != 1 || row["id"] != id || !row["parentThreadId"].toString().isEmpty()
            || row["isSubAgent"].toBool() || !row["activities"].isArray() || !row["activities"].toArray().isEmpty()
            || !row["progress"].isString() || !row["operationPending"].isBool())
            throw std::runtime_error("Unexpected session row, hierarchy or stale activities");
        if (row["operationPending"].toBool()) return;
        if (stage_ == Restored) {
            if (!state["canRemoveProject"].toBool()) return;
            if (id != qEnvironmentVariable("AGENT_REAL_THREAD") || state["permission"] != "danger-full-access"
                || state["planMode"] != false || row["title"] != QStringLiteral("离线改名验证"))
                throw std::runtime_error("Wrong persisted source for history actions");
            history_["original"] = QJsonObject{{"thread", id}, {"messages", state["messages"]}};
            // Only change collaboration mode. The resulting native settings
            // notification independently reports the existing access policy.
            stage_ = CheckPlan;
            return sessions_->SetPlanMode(true);
        }
        if (stage_ == Reopen) {
            if (!state["canRemoveProject"].toBool()) return;
            if (id != qEnvironmentVariable("AGENT_REAL_THREAD") || state["permission"] != "workspace-write")
                throw std::runtime_error("Wrong cold thread or workspace permission before removal");
            previousProject_ = projects_->ActiveProjectId();
            importedThread_ = id;
            stage_ = Restricting;
            sessions_->SetPermission("read-only");
            return;
        }
        if (stage_ == Restricting) {
            if (permissions_.isEmpty() || !state["canRemoveProject"].toBool()) return;
            if (id != importedThread_ || state["permission"] != "read-only")
                throw std::runtime_error("Missing hot read-only confirmation");
            return reimportProject(project);
        }
        if (stage_ == Reassigned) {
            if (id != importedThread_ || state["permission"] != "read-only" || state["messages"].toArray().isEmpty())
                throw std::runtime_error("Native re-import lost the original thread, history or read-only restriction");
            stage_ = RestoringWrite;
            sessions_->SetPermission("workspace-write");
            return;
        }
        if (stage_ == RestoringWrite) {
            if (permissions_.size() < 2) return;
            if (id != importedThread_ || state["permission"] != "workspace-write")
                throw std::runtime_error("Missing hot workspace-write confirmation");
        }
        if (stage_ == Erase || stage_ == NamedEmpty) {
            if (!row["canDelete"].toBool()) return; // Native descendant listing may still be pending.
            if (row["title"] != QStringLiteral("离线改名验证")
                || (stage_ == Erase && id != qEnvironmentVariable("AGENT_REAL_THREAD")))
                throw std::runtime_error("Unexpected name or deletion target");
            if (stage_ == NamedEmpty || phase_ == "erase-empty") {
                if (state["permission"] != "workspace-write" || !state["messages"].isArray()
                    || !state["messages"].toArray().isEmpty())
                    throw std::runtime_error("Wrong named empty thread permissions or history");
                emptyBinding_ = {{"threadId", id}, {"projectId", state["projectId"]}, {"profileId", state["profileId"]},
                                 {"permission", state["permission"]}, {"canSend", state["canSend"]}};
            }
            if (phase_ == "name-empty") return finish(state, row);
            stage_ = Deleting;
            deleting_ = id;
            sessions_->DeleteThread(id);
            return;
        }
        if (stage_ == Empty || (stage_ == Sent && phase_ == "send")) {
            if (!row["canRename"].toBool()
                || row["title"].toString().isEmpty() || row["title"] == id
                || (stage_ == Sent && row["title"] == QStringLiteral("新会话")))
                throw std::runtime_error("Missing name or native thread operations");
            stage_ = stage_ == Empty ? NamedEmpty : Renaming;
            sessions_->RenameThread(id, QStringLiteral("离线改名验证"));
            return;
        }
        if (stage_ == RequestFull) {
            if (state["permission"] != "workspace-write" || !state["messages"].toArray().isEmpty())
                throw std::runtime_error("Unexpected access before explicit confirmation");
            grantThread_ = id;
            stage_ = Created;
            return sessions_->SetPermission("danger-full-access");
        }
        if (stage_ == Created) {
            if (!grantThread_.isEmpty() && (id != grantThread_ || permissions_ != QStringList{"dangerFullAccess"}))
                throw std::runtime_error("Full access not confirmed on the original thread");
            if (!state["messages"].toArray().isEmpty() || state["permission"] != permission)
                throw std::runtime_error("Unexpected initial thread state");
            if (row["title"] != QStringLiteral("新会话"))
                throw std::runtime_error("Unnamed thread must have a human-readable title");
            stage_ = Sent;
            submit("Exercise the local fixture once.");
            return;
        }
        if (stage_ == Followup) {
            beforeFollowup_ = state["messages"].toArray();
            if (beforeFollowup_.isEmpty() || id != qEnvironmentVariable("AGENT_REAL_THREAD")
                || state["permission"] != "danger-full-access")
                throw std::runtime_error("Missing interrupted history or incorrect restored permissions");
            stage_ = Sent;
            submit("Return a fresh status without running any command.");
            return;
        }

        finish(state, row);
    }

    void finish(const QJsonObject& state, const QJsonObject& row) {
        const QJsonObject result{{"thread", state["threadId"]}, {"messages", state["messages"]},
                                 {"nativeInputs", nativeInputs_}, {"endedTurns", QJsonArray::fromStringList(endedTurns_)},
                                 {"submittedIds", QJsonArray::fromStringList(submitted_)},
                                 {"deferredReads", QJsonArray::fromStringList(deferredReads_)},
                                 {"project", state["projectId"]}, {"previousProject", previousProject_},
                                 {"permissions", QJsonArray::fromStringList(permissions_)},
                                 {"emptyBinding", emptyBinding_}, {"deletedReadFailed", deletedReadFailed_},
                                 {"history", history_},
                                 {"usage", state["usage"]}, {"permission", state["permission"]},
                                 {"title", row["title"]}, {"activity", activity_}, {"checkedLists", lists_},
                                 {"editApprovalTurn", editApprovalTurn_}, {"deniedTurn", deniedTurn_},
                                 {"beforeFollowup", beforeFollowup_}};
        const auto wire = QJsonDocument(result).toJson(QJsonDocument::Compact);
        std::fprintf(stdout, "REAL_CLIENT %s\n", wire.constData());
        std::fflush(stdout);
        stage_ = Finished;
        for (auto* widget : QApplication::topLevelWidgets()) {
            if (auto* window = qobject_cast<QMainWindow*>(widget)) {
                window->close();
                return;
            }
        }
        throw std::runtime_error("Missing SessionUI host");
    }

    void Release(AgentApp::AgentViewApi*) override {
        if (subscription_) sessions_->Unsubscribe(subscription_);
        if (nativeSubscription_) adapter_->Unsubscribe(nativeSubscription_);
    }
};
} // namespace

AgentViewInstance(RealClientView)
