#include "IModelSettings.h"
#include "IProjectModule.h"
#include "ISessionModule.h"

#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonDocument>
#include <QMainWindow>
#include <QThread>
#include <cstdio>
#include <stdexcept>

namespace {
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

AgentModelSettings profiles() {
    return {{{"chosen", "Chosen", "http://127.0.0.1:9/chosen", "fixture-model", {}, 0},
             {"other", "Other", "http://127.0.0.1:9/other", "fixture-model", {}, 0}}, "other"};
}

QJsonObject find(const QJsonArray& rows, const QString& id, const QString& turn = {}) {
    QJsonObject found;
    for (const auto& value : rows) {
        const auto entry = value.toObject();
        if (entry["id"] != id || (!turn.isEmpty() && entry["turnId"] != turn)) continue;
        require(found.isEmpty(), "duplicate native row");
        found = entry;
    }
    return found;
}

void verifyFirst(const QJsonArray& rows) {
    require(find(rows, "input", "t1")["text"] == "input-t1", "user identity lost");
    const auto answer = find(rows, "answer", "t1");
    require(answer["role"] == "assistant" && answer["text"] == "complete answer", "partial or duplicate answer");
    const auto tool = find(rows, "tool", "t1");
    require(tool["role"] == "tool" && tool["text"].toString().contains("native result")
            && !tool["text"].toString().contains("partial"), "native command result lost");
    const auto reasoning = find(rows, "reason", "t1");
    require(reasoning["role"] == "reasoning" && reasoning["text"] == "verified summary", "summary lost");
    require(find(rows, "spawn", "t1")["text"].toString().contains("/root/worker"), "spawn activity lost");
}

void verifyActivities(const QJsonArray& threads) {
    require(threads.size() == 3 && find(threads, "primary")["parentThreadId"].toString().isEmpty(),
            "expected one conversation with two nested agents");
    for (const auto& id : {QStringLiteral("worker"), QStringLiteral("grandchild")}) {
        const auto row = find(threads, id);
        require(row["parentThreadId"] == (id == "worker" ? "primary" : "worker")
                && row["isSubAgent"].toBool() && !row["canDelete"].toBool(true)
                && !row["canRename"].toBool(true), "agent ownership or permissions");
        const auto activities = row["activities"].toArray();
        require(activities.size() == 2 && row["progress"] == "working-" + id, "lost concurrent agent progress");
        for (const auto* key : {"first", "second"}) {
            const auto item = find(activities, key);
            require(item["kind"] == "commandExecution" && item["title"] == QStringLiteral("执行命令")
                    && item["detail"] == "check " + id + "-" + key, "wrong activity or mixed thread output");
        }
    }
}

class SessionView final : public AgentApp::IAgentView {
    IProjectModule* projects_ = nullptr;
    IModelSettings* settings_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    quint64 token_ = 0;
    bool wrongThread_ = false, abandoned_ = false, cold_ = false;
    bool leaked_ = false, sawRetry_ = false, sawError_ = false;
    bool checkedReadOnlyReconnect_ = false;
    bool sawUnverifiedTree_ = false, unsafeRemoval_ = false;
    QString firstProject_;
    QElapsedTimer timer_;
    QDir root_;
    enum Stage { Setup, Created, Approvals, ApprovalAway, ApprovalBack, Complete, Child, Parent, Away, Back, Running, Stopped,
                 Lost, SandboxRefused, ApprovalRefused, Restored, Earlier, Navigation, AgentSelected, Creating,
                 Returned, RenameFailed, Renamed, ActiveDescendant, DeleteFailed, Deleting, Deleted, Finished } stage_ = Setup;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        if (!AgentGetModule(api, projects_, ProjectModule) || !AgentGetModule(api, sessions_, SessionModule))
            return false;
        settings_ = dynamic_cast<IModelSettings*>(projects_);
        return settings_ != nullptr;
    }

    bool Launch(AgentApp::AgentViewApi*) override {
        root_ = QDir(qEnvironmentVariable("AGENT_FIXTURE_ROOT"));
        if (!root_.isAbsolute() || QFileInfo(projects_->DataDirectory()) != QFileInfo(root_.filePath("profile"))
            || QGuiApplication::platformName() != "offscreen") return false;
        cold_ = qEnvironmentVariable("AGENT_SESSION_PASS") == "restore";
        if (cold_) stage_ = SandboxRefused;
        if (qEnvironmentVariable("AGENT_SESSION_PASS") == "navigation") stage_ = Navigation;
        token_ = sessions_->Subscribe([this] {
            if (QThread::currentThread() != qApp->thread()) {
                wrongThread_ = true;
                return;
            }
            const auto state = sessions_->Snapshot();
            if (stage_ == Navigation) {
                const auto threads = state["threads"].toArray();
                if (!find(threads, "primary").isEmpty() && find(threads, "grandchild").isEmpty()) {
                    sawUnverifiedTree_ = true;
                    if (state["canRemoveProject"].toBool(true)) unsafeRemoval_ = true;
                }
            }
            // Check every projection, including transient errors replaced by
            // the terminal state before the next view update.
            if (QJsonDocument(state).toJson(QJsonDocument::Compact).contains("PRIVATE-FIXTURE-")) leaked_ = true;
            const auto pending = state["requests"].toArray();
            if (!find(pending, "abandoned").isEmpty()) abandoned_ = true;
            if (state["threadId"] == "worker" && state["busy"].toBool()) {
                const auto event = find(state["messages"].toArray(), "turn:child-live", "child-live");
                const auto text = event["text"].toString();
                if (event["role"] == "system" && text.contains("HTTP 503") && text.contains(QStringLiteral("重试")))
                    sawRetry_ = true;
                if (event["role"] == "error" && text.contains(QStringLiteral("未授权"))) sawError_ = true;
            }
        });
        timer_.start();
        return token_ != 0;
    }

    void Update(AgentApp::AgentViewApi*) override {
        if (stage_ == Finished) return;
        require(!wrongThread_, "session event off Qt main thread");
        require(!leaked_, "provider error content leaked into a session snapshot");
        require(!unsafeRemoval_, "project removal allowed before descendant verification");
        const auto state = sessions_->Snapshot();
        const auto rows = state["messages"].toArray(), threads = state["threads"].toArray();
        const auto pending = state["requests"].toArray();
        const bool ready = state["ready"].toBool(), writable = state["canSend"].toBool();
        require(find(threads, "unrelated").isEmpty(), "cross-project thread");
        if (timer_.elapsed() > 30000) {
            std::fprintf(stderr, "Session stage %d failed, ready=%d writable=%d rows=%lld error=%s\n",
                         int(stage_), int(ready), int(writable), static_cast<long long>(rows.size()),
                         qPrintable(state["error"].toString()));
            throw std::runtime_error("Session RPC did not converge");
        }
        if (!ready && QFileInfo::exists(root_.filePath("server-failure.txt")))
            throw std::runtime_error("Session fixture rejected RPC");
        if (!ready && stage_ != Lost) return;
        QString error;
        const auto primary = find(threads, "primary");
        const auto markers = state["skills"].toArray();
        const auto marker = markers.isEmpty() ? QString{} : markers.first().toObject().value("name").toString();
        switch (stage_) {
        case Setup:
            require(projects_->OpenProject(root_.filePath("project"), error), qPrintable(error));
            require(settings_->SaveModelSettings(profiles(), error), qPrintable(error));
            firstProject_ = projects_->ActiveProjectId();
            sessions_->NewThread(firstProject_, "chosen", "read-only");
            // Bypass the disabled UI: both project notifications precede the start reply.
            require(projects_->OpenProject(root_.filePath("unrelated"), error), qPrintable(error));
            require(projects_->ActiveProjectId() != firstProject_ && sessions_->Snapshot()["creatingThread"].toBool()
                    && !sessions_->Snapshot()["canRemoveProject"].toBool(true), "project change lost pending creation");
            require(projects_->SelectProject(firstProject_, error), qPrintable(error));
            stage_ = Created;
            break;
        case Created: {
            const auto skills = state["skills"].toArray();
            if (!writable || skills.isEmpty()) return;
            require(skills.size() == 1 && state["projectId"] == firstProject_ && !state["creatingThread"].toBool(true)
                    && state["threadId"] == "primary" && state["profileId"] == "chosen"
                    && state["permission"] == "read-only" && rows.isEmpty(), "wrong fresh profile or skill list");
            require(primary["title"] == QStringLiteral("新会话"), "raw native ID used as new conversation title");
            const auto skill = skills.first().toObject();
            sessions_->Send("invalid", QJsonArray{QJsonObject{{"name", "fixture"}, {"path", "not-listed"}}});
            require(!sessions_->Snapshot().value("error").toString().isEmpty(), "invalid skill allowed");
            sessions_->Send("input-t1", QJsonArray{QJsonObject{{"name", skill["name"]}, {"path", skill["path"]}}});
            require(!sessions_->Snapshot().value("canSend").toBool()
                    && !sessions_->Snapshot()["canRemoveProject"].toBool(true), "posting allowed sending or removal");
            stage_ = Approvals;
            break;
        }
        case Approvals:
            if (pending.size() != 2) return;
            require(state["busy"].toBool() && !writable && pending[0].toObject()["id"].isDouble()
                    && pending[1].toObject()["id"] == "7", "request identity lost");
            require(find(rows, "tool")["text"].toString().contains("partial")
                    && find(rows, "answer")["text"] == "complete ", "stream progress missing");
            require(!primary["canDelete"].toBool(true)
                    && primary["title"] == "input-t1"
                    && find(primary["activities"].toArray(), "tool")["detail"] == "fixture operation",
                    "active conversation exposed deletion or hid its command");
            sessions_->DeleteThread("primary");
            require(!sessions_->Snapshot()["error"].toString().isEmpty(), "active conversation deletion accepted");
            require(!state["canRemoveProject"].toBool(true), "project with approvals can be removed");
            require(projects_->OpenProject(root_.filePath("unrelated"), error), qPrintable(error));
            stage_ = ApprovalAway;
            break;
        case ApprovalAway:
            if (markers.isEmpty()) return;
            require(state["projectId"] != firstProject_ && threads.isEmpty() && rows.isEmpty() && !writable,
                    "pending conversation leaked into another project");
            require(projects_->SelectProject(firstProject_, error), qPrintable(error));
            require(!sessions_->Snapshot()["canRemoveProject"].toBool(true), "pending project removable on return");
            stage_ = ApprovalBack;
            break;
        case ApprovalBack:
            if (find(rows, "tool", "t1").isEmpty()) return;
            require(state["projectId"] == firstProject_ && state["threadId"] == "primary"
                    && state["busy"].toBool() && !writable && !state["canRemoveProject"].toBool(true)
                    && pending.size() == 2 && pending[0].toObject()["id"].toInt() == 7
                    && pending[1].toObject()["id"] == "7", "pending approvals lost across project switch");
            sessions_->Respond(7, {{"decision", "accept"}});
            sessions_->Respond(7, {{"decision", "decline"}});
            sessions_->Respond("7", {{"decision", "decline"}});
            stage_ = Complete;
            break;
        case Complete: {
            if (!writable || find(threads, "worker").isEmpty()) return;
            require(pending.isEmpty() && rows.size() == 5, "duplicate messages or unresolved approvals");
            verifyFirst(rows);
            require(state["usage"].toObject()["total"].toObject()["totalTokens"].toInt() == 912, "wrong usage");
            const auto child = find(threads, "worker");
            require(child["parentThreadId"] == "primary" && child["isSubAgent"].toBool()
                    && !child["canAcceptDirectInput"].toBool() && !find(threads, "primary")["isSubAgent"].toBool(true),
                    "agent tree");
            sessions_->SelectThread("worker");
            stage_ = Child;
            break;
        }
        case Child: {
            if (state["threadId"] != "worker" || find(rows, "answer", "child-turn").isEmpty()) return;
            require(rows.size() == 3 && rows.first().toObject()["text"] == "child-only" && !writable,
                    "child history or access");
            const auto end = find(rows, "turn:child-live", "child-live");
            const auto tool = find(rows, "failed-tool", "child-live")["text"].toString();
            require(sawRetry_ && sawError_ && !state["busy"].toBool() && end["role"] == "error"
                    && end["text"].toString().contains(QStringLiteral("回合失败"))
                    && end["text"].toString().contains(QStringLiteral("未授权")), "native error states lost");
            require(tool.contains("keep-this-input") && tool.contains(QStringLiteral("工具调用失败")),
                    "failed tool input or status lost");
            sessions_->Send("forbidden");
            require(!sessions_->Snapshot().value("error").toString().isEmpty(), "direct child input accepted");
            sessions_->SelectThread("primary");
            stage_ = Parent;
            break;
        }
        case Parent:
            if (!writable) return;
            verifyFirst(rows);
            require(rows.size() == 5 && state["permission"] == "read-only", "wrong parent restore");
            require(projects_->OpenProject(root_.filePath("unrelated"), error), qPrintable(error));
            stage_ = Away;
            break;
        case Away:
            if (state["skills"].toArray().isEmpty()) return;
            require(state["projectId"] != firstProject_ && state["threadId"].toString().isEmpty()
                    && threads.isEmpty() && rows.isEmpty() && !writable, "old project selection leaked");
            require(projects_->SelectProject(firstProject_, error), qPrintable(error));
            require(!sessions_->Snapshot()["canRemoveProject"].toBool(true), "unlisted project removable on return");
            stage_ = Back;
            break;
        case Back:
            if (!writable) return;
            require(state["projectId"] == firstProject_ && state["threadId"] == "primary"
                    && state["permission"] == "read-only", "read-only lost after switching projects");
            verifyFirst(rows);
            sessions_->SetProfile("other");
            require(sessions_->Snapshot().value("profileId") == "chosen" &&
                    !sessions_->Snapshot().value("error").toString().isEmpty(), "changed provider on live thread");
            sessions_->SetPermission("workspace-write");
            sessions_->Send("input-t2");
            stage_ = Running;
            break;
        case Running:
            if (!state["busy"].toBool()) return;
            sessions_->Stop();
            stage_ = Stopped;
            break;
        case Stopped:
            if (!writable) return;
            require(rows.last().toObject()["role"] == "system" && rows.last().toObject()["turnId"] == "t2"
                    && rows.last().toObject()["text"] == QStringLiteral("原生回合已中断"),
                    "interrupt did not follow native terminal state");
            sessions_->SetPermission("danger-full-access");
            sessions_->Send("input-t3");
            stage_ = Lost;
            break;
        case Lost:
            if (ready) return;
            require(abandoned_ && !writable && pending.isEmpty() && !state["error"].toString().isEmpty(),
                    "disconnect left stale approval or allowed send");
            sessions_->Respond("abandoned", {{"decision", "accept"}});
            sessions_->Reconnect();
            stage_ = Restored;
            break;
        case SandboxRefused:
        case ApprovalRefused:
            require(!writable, "mismatched effective permission allowed sending");
            if (rows.isEmpty()) return;
            require(state["threadId"] == "primary" && state["permission"] == "read-only"
                    && !state["error"].toString().isEmpty() && rows.size() == 2
                    && rows.last().toObject()["turnId"] == "t3", "mismatch did not preserve read-only history");
            sessions_->Send("must not reach the kernel");
            require(!sessions_->Snapshot().value("canSend").toBool(), "send bypassed policy mismatch");
            stage_ = stage_ == SandboxRefused ? ApprovalRefused : Restored;
            sessions_->SelectThread("primary");
            break;
        case Restored:
            if (!writable || find(threads, "worker").isEmpty()) return;
            require(state["threadId"] == "primary" && state["profileId"] == "chosen"
                    && state["permission"] == (cold_ ? "read-only" : "workspace-write")
                    && pending.isEmpty(), "wrong selection on restore");
            require(find(threads, "worker")["isSubAgent"].toBool()
                    && find(threads, "worker")["parentThreadId"] == "primary", "saved spawn lineage");
            require(rows.size() == 2 && rows.last().toObject()["text"].toString().contains("HTTP 401")
                    && rows.last().toObject()["role"] == "error" && state["hasMore"].toBool(), "latest native page");
            sessions_->More();
            stage_ = Earlier;
            break;
        case Earlier:
            if (rows.size() < 9) return;
            require(rows.size() == 9 && !state["hasMore"].toBool() && !state["busy"].toBool(), "pagination");
            verifyFirst(rows);
            require(rows[5].toObject()["text"] == "input-t2" && rows[6].toObject()["role"] == "system"
                    && rows[7].toObject()["text"] == "input-t3" && rows[8].toObject()["role"] == "error"
                    && rows[8].toObject()["text"].toString().contains("HTTP 401"),
                    "turn order or repeated item IDs across turns");
            if (!cold_) {
                sessions_->SetPermission("read-only");
                const auto selected = sessions_->Snapshot();
                require(selected["permission"] == "read-only" && selected["canSend"].toBool(),
                        "read-only selection failed before restart");
            } else if (!checkedReadOnlyReconnect_) {
                checkedReadOnlyReconnect_ = true;
                stage_ = Restored;
                sessions_->Reconnect();
                return;
            } else {
                auto changed = profiles();
                changed.profiles[0].apiKey = "fixture-new-key";
                require(settings_->SaveModelSettings(changed, error), qPrintable(error));
                sessions_->Send("old credential");
                const auto stale = sessions_->Snapshot();
                require(!stale["canSend"].toBool() && !stale["error"].toString().isEmpty(), "stale provider");
            }
            finish();
            break;
        case Navigation:
            if (!writable || find(threads, "grandchild")["progress"].toString().isEmpty()) return;
            require(sawUnverifiedTree_ && !state["canRemoveProject"].toBool(true),
                    "missing branch verification or active descendant protection");
            verifyFirst(rows);
            verifyActivities(threads);
            require(primary["title"] == "input-t1" && !primary["canDelete"].toBool(true),
                    "missing preview or active descendants not protected");
            sessions_->DeleteThread("worker");
            require(!sessions_->Snapshot()["error"].toString().isEmpty(), "agent deletion accepted");
            sessions_->SelectThread("worker");
            stage_ = AgentSelected;
            break;
        case AgentSelected:
            if (find(rows, "answer", "child-turn").isEmpty()) return;
            verifyActivities(threads);
            require(state["threadId"] == "worker" && !writable, "agent failed to restore");
            sessions_->NewThread(projects_->ActiveProjectId(), "other", "workspace-write");
            // Same Qt callback: no thread/start reply can have arrived yet.
            require(sessions_->Snapshot()["creatingThread"].toBool()
                    && !sessions_->Snapshot()["canRemoveProject"].toBool(true), "creation not protected");
            sessions_->SelectThread("primary");
            require(sessions_->Snapshot()["threadId"].toString().isEmpty()
                    && !sessions_->Snapshot()["error"].toString().isEmpty(), "selection interrupted thread creation");
            stage_ = Creating;
            break;
        case Creating:
            if (!writable) return;
            require(!state["creatingThread"].toBool(true) && state["threadId"] == "new-thread" && state["profileId"] == "other"
                    && state["permission"] == "workspace-write" && rows.isEmpty()
                    && !find(threads, "new-thread").isEmpty(), "new thread lost its binding");
            sessions_->SelectThread("primary");
            stage_ = Returned;
            break;
        case Returned:
            if (!writable) return;
            require(state["threadId"] == "primary" && state["profileId"] == "chosen"
                    && state["permission"] == "read-only", "switch after creation lost the original selection");
            require(state["canRemoveProject"].toBool() && primary["canRename"].toBool() && primary["canDelete"].toBool()
                    && find(threads, "worker")["activities"].toArray().isEmpty()
                    && find(threads, "grandchild")["activities"].toArray().isEmpty(), "completed work still active");
            sessions_->RenameThread("primary", "Rejected");
            require(find(sessions_->Snapshot()["threads"].toArray(), "primary")["operationPending"].toBool()
                    && !sessions_->Snapshot()["canRemoveProject"].toBool(true),
                    "missing pending rename");
            stage_ = RenameFailed;
            break;
        case RenameFailed:
            if (primary["operationPending"].toBool()) return;
            require(primary["title"] == "input-t1" && !state["error"].toString().isEmpty(), "failed rename committed");
            sessions_->RenameThread("primary", "Renamed");
            stage_ = Renamed;
            break;
        case Renamed:
            if (primary["operationPending"].toBool() || primary["title"] != "Renamed") return;
            verifyFirst(rows);
            sessions_->DeleteThread("primary");
            stage_ = ActiveDescendant;
            break;
        case ActiveDescendant:
        case DeleteFailed:
            if (primary["operationPending"].toBool()) return;
            require(primary["title"] == (stage_ == ActiveDescendant ? "Renamed" : "External update")
                    && state["threadId"] == "primary" && !state["error"].toString().isEmpty(),
                    "failed deletion lost selection or title");
            verifyFirst(rows);
            sessions_->DeleteThread("primary");
            stage_ = stage_ == ActiveDescendant ? DeleteFailed : Deleting;
            break;
        case Deleting:
            if (marker != "waiting") return;
            require(primary["operationPending"].toBool() && !primary["canDelete"].toBool(true)
                    && !state["canRemoveProject"].toBool(true),
                    "missing pending delete");
            sessions_->Refresh();
            stage_ = Deleted;
            break;
        case Deleted:
            if (marker != "settled") return;
            require(threads.isEmpty() && rows.isEmpty() && state["threadId"].toString().isEmpty() && !writable,
                    "late list revived deleted thread or stale selection");
            finish();
            break;
        case Finished:
            break;
        }
    }

    void finish() {
        stage_ = Finished;
        std::puts("Native session verified");
        std::fflush(stdout);
        for (auto* widget : QApplication::topLevelWidgets())
            if (auto* main = qobject_cast<QMainWindow*>(widget)) {
                main->close();
                return;
            }
        throw std::runtime_error("No offscreen window");
    }

    void Release(AgentApp::AgentViewApi*) override {
        if (token_) sessions_->Unsubscribe(token_);
    }
};
} // namespace
AgentViewInstance(SessionView)
