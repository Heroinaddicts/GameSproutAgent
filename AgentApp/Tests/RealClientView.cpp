#include "ICodexAdapterModule.h"
#include "IModelSettings.h"
#include "IProjectModule.h"
#include "ISessionModule.h"

#include <QApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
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
    QJsonObject activity_;
    QJsonObject emptyBinding_;
    int pendingProbes_ = 0;
    bool listOk_ = false, readOk_ = false;
    bool deletedReadFailed_ = false, disconnected_ = false;
    int lists_ = 0;
    bool unexpectedList_ = false;
    QElapsedTimer clock_;
    bool workspace_ = false;
    QString editApprovalTurn_, deniedTurn_;
    QJsonArray beforeFollowup_;
    enum Stage { Setup, Created, Sent, Reopen, Restored, Followup, Renaming, Stopping,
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
        else if (phase_ != "send" && phase_ != "interrupt" && phase_ != "stop") return false;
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
            if (method == "thread/deleted") deleted_.append(params["threadId"].toString());
            if (method == "client/disconnected" && stage_ == Checking) disconnected_ = true;
        });
        clock_.start();
        return subscription_ != 0 && nativeSubscription_ != 0;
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

    void Update(AgentApp::AgentViewApi*) override {
        if (stage_ == Finished) return;
        const auto state = sessions_->Snapshot();
        if (clock_.elapsed() > 65000) {
            std::fprintf(stderr, "Real client stage %d: %s\n", int(stage_), qPrintable(state["error"].toString()));
            throw std::runtime_error("Missing native result");
        }
        if (disconnected_) throw std::runtime_error("Disconnected while verifying native deletion");
        if (!state["ready"].toBool()) return;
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
        const auto permission = workspace_ ? QStringLiteral("workspace-write") : QStringLiteral("danger-full-access");
        if (stage_ == Setup) {
            const int port = qEnvironmentVariableIntValue("AGENT_REAL_PORT");
            if (port <= 0 || port > 65535 || !projects_->Projects().isEmpty())
                throw std::runtime_error("Invalid loopback port or profile");
            const auto url = QStringLiteral("http://127.0.0.1:%1/v1").arg(port);
            QString error;
            const auto model = workspace_ ? QStringLiteral("gpt-5.5") : QStringLiteral("gpt-5.4");
            if (!settings_->SaveModelSettings({{{"local", "Loopback", url, model, {}, 0}}, "local"}, error)
                || !projects_->OpenProject(project, error))
                throw std::runtime_error(error.toStdString());
            stage_ = Created;
            sessions_->NewThread(projects_->ActiveProjectId(), "local", permission);
            return;
        }
        if (stage_ == Reopen) {
            const auto id = projects_->ActiveProjectId();
            QString error;
            if (id.isEmpty() || !projects_->RemoveProject(id, error) || !projects_->Projects().isEmpty()
                || !projects_->OpenProject(project, error) || id != projects_->ActiveProjectId())
                throw std::runtime_error("Re-adding the same directory lost its project identity");
            stage_ = Restored;
            return;
        }
        const auto rows = state["threads"].toArray();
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
            sessions_->Stop();
            return;
        }
        if (phase_ == "erase-empty") {
            if (pendingProbes_) return;
            if (!listOk_ || !readOk_) throw std::runtime_error("Named empty thread missing from native storage");
        }
        if (!state["canSend"].toBool()) return;
        if (state["projectId"] != projects_->ActiveProjectId() || state["profileId"] != "local"
            || state["threadId"].toString().isEmpty() || !state["error"].toString().isEmpty())
            throw std::runtime_error("Invalid native session binding");
        const auto row = rows.isEmpty() ? QJsonObject{} : rows.first().toObject();
        const auto id = state["threadId"].toString();
        if (rows.size() != 1 || row["id"] != id || !row["parentThreadId"].toString().isEmpty()
            || row["isSubAgent"].toBool() || !row["activities"].isArray() || !row["activities"].toArray().isEmpty()
            || !row["progress"].isString() || !row["operationPending"].isBool())
            throw std::runtime_error("Unexpected session row, hierarchy or stale activities");
        if (row["operationPending"].toBool()) return;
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
        if (stage_ == Created) {
            if (!state["messages"].toArray().isEmpty() || state["permission"] != permission)
                throw std::runtime_error("Unexpected initial thread state");
            if (row["title"] != QStringLiteral("新会话"))
                throw std::runtime_error("Unnamed thread must have a human-readable title");
            stage_ = Sent;
            sessions_->Send("Exercise the local fixture once.");
            return;
        }
        if (stage_ == Followup) {
            beforeFollowup_ = state["messages"].toArray();
            if (beforeFollowup_.isEmpty() || state["permission"] != "workspace-write")
                throw std::runtime_error("Missing interrupted history or incorrect restored permissions");
            stage_ = Sent;
            sessions_->Send("Return a fresh status without running any command.");
            return;
        }

        finish(state, row);
    }

    void finish(const QJsonObject& state, const QJsonObject& row) {
        const QJsonObject result{{"thread", state["threadId"]}, {"messages", state["messages"]},
                                 {"emptyBinding", emptyBinding_}, {"deletedReadFailed", deletedReadFailed_},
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
