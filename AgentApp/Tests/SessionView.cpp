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
    QString firstProject_, otherProject_, projectError_;
    bool openingProject_ = false;
    bool historyPending_ = false;
    QJsonObject historyResult_;
    QString historyError_;
    qint64 beforePlanInput_ = 0;
    QJsonArray queuedSkills_;
    int pendingSteers_ = 0;
    QString invalidSteer_;
    QElapsedTimer timer_;
    QDir root_;
    enum Stage { Setup, OpenOther, OpenMain, Created, Approvals, ApprovalAway, ApprovalBack, Complete, Child, Parent,
                 Away, HotRefused, Back, Plan, SendPlan, Running, Queued, Multiple, Steered, AlreadyGone,
                 SteerRejected, Unconfirmed, AttachmentRefused, AttachmentRemoved, Removed, Stopped, LeavePlan, FullAccess, ReadOnly,
                 Lost, SandboxRefused, ApprovalRefused, Restored, Earlier, Navigation, AgentSelected, Creating,
                 Returned, RenameFailed, Renamed, ActiveDescendant, DeleteFailed, Deleting, Deleted,
                 ActiveRefused, HistoryReady, ForeignRefused, Searched, Compacted, Archived, ArchiveList,
                 ForeignRestoreRefused, Unarchived, Forked, BranchSelected, UnverifiedQueue, ColdWithdrawn, FirstDraft, SecondDraft,
                 DraftBack, Elevated, ActiveFull, HeldQueue, InterruptedFull, SwitchAway, RaceActive, RaceQueued, TurnChanged, RestrictionFailed,
                 Withdraw, Withdrawn, Finished } stage_ = Setup;

    void steer(const QString& id, bool accepted, QJsonObject restore = {}) {
        ++pendingSteers_;
        sessions_->SteerQueued(id, [this, id, accepted, restore](QJsonObject result, QString error) {
            if (--pendingSteers_ < 0 || error.isEmpty() != accepted || result != restore)
                invalidSteer_ = "unexpected steer callback for " + id;
        });
    }

    void history(const QString& action, const QString& value, Stage next) {
        stage_ = next;
        historyPending_ = true;
        sessions_->HistoryAction(action, value, [this, next](QJsonObject result, QString error) {
            require(historyPending_ && stage_ == next, "duplicate or stale history callback");
            historyResult_ = result;
            historyError_ = error;
            historyPending_ = false;
        });
    }

    void openProject(const QString& directory, Stage next) {
        const auto path = root_.filePath(directory);
        stage_ = next;
        openingProject_ = true;
        projects_->OpenProject(path, {}, [this, path](QString error) {
            openingProject_ = false;
            projectError_ = error;
            if (!error.isEmpty()) return;
            for (const auto& project : projects_->Projects())
                if (project.id == projects_->ActiveProjectId() && QFileInfo(project.path) == QFileInfo(path)) return;
            projectError_ = QStringLiteral("Missing native project in completion callback");
        });
    }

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
        if (qEnvironmentVariable("AGENT_SESSION_PASS") == "history") stage_ = HistoryReady;
        if (qEnvironmentVariable("AGENT_SESSION_PASS") == "switching") stage_ = UnverifiedQueue;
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
        require(find(threads, "outside").isEmpty(), "foreign history in the project tree");
        require(find(threads, "unbound").isEmpty(), "unassigned root acquired a project binding");
        if (timer_.elapsed() > 30000) {
            std::fprintf(stderr, "Session stage %d failed, ready=%d writable=%d rows=%lld error=%s\n",
                         int(stage_), int(ready), int(writable), static_cast<long long>(rows.size()),
                         qPrintable(state["error"].toString()));
            throw std::runtime_error("Session RPC did not converge");
        }
        if (!ready && QFileInfo::exists(root_.filePath("server-failure.txt")))
            throw std::runtime_error("Session fixture rejected RPC");
        if (!ready && stage_ != Lost) return;
        require(projectError_.isEmpty(), qPrintable(projectError_));
        require(invalidSteer_.isEmpty(), qPrintable(invalidSteer_));
        if (openingProject_ || historyPending_ || pendingSteers_) return;
        if (stage_ != ForeignRefused && stage_ != ActiveRefused && stage_ != ForeignRestoreRefused)
            require(historyError_.isEmpty(), qPrintable(historyError_));
        QString error;
        const auto primary = find(threads, "primary");
        const auto markers = state["skills"].toArray();
        const auto queue = state["queued"].toArray();
        const auto receipt = state["inputReceipt"].toInteger(-1);
        const auto marker = markers.isEmpty() ? QString{} : markers.first().toObject().value("name").toString();
        switch (stage_) {
        case Setup:
            if (!projects_->ProjectsReady()) return;
            require(projects_->ProjectError().isEmpty() && projects_->Projects().isEmpty(), "initial native projects");
            require(settings_->SaveModelSettings(profiles(), error), qPrintable(error));
            openProject("unrelated", OpenOther);
            break;
        case OpenOther:
            if (!projects_->ProjectsReady()) return;
            otherProject_ = projects_->ActiveProjectId();
            openProject("project", OpenMain);
            break;
        case OpenMain: {
            AgentModelProfile profile;
            if (!projects_->ProjectsReady() || !settings_->ResolveModelProfile("chosen", profile, error)) return;
            firstProject_ = projects_->ActiveProjectId();
            require(!firstProject_.isEmpty() && !otherProject_.isEmpty() && firstProject_ != otherProject_
                    && state["projectId"] == firstProject_, "native project identity not ready");
            sessions_->NewThread(firstProject_, "chosen", "read-only");
            // Bypass the disabled UI: both project notifications precede the start reply.
            require(projects_->SelectProject(otherProject_, error), qPrintable(error));
            sessions_->Refresh();
            require(projects_->ActiveProjectId() != firstProject_ && sessions_->Snapshot()["creatingThread"].toBool()
                    && !sessions_->Snapshot()["canRemoveProject"].toBool(true), "project change lost pending creation");
            require(projects_->SelectProject(firstProject_, error), qPrintable(error));
            stage_ = Created;
            break;
        }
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
            require(projects_->SelectProject(otherProject_, error), qPrintable(error));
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
            require(projects_->SelectProject(otherProject_, error), qPrintable(error));
            stage_ = Away;
            break;
        case Away:
            if (state["skills"].toArray().isEmpty()) return;
            require(state["projectId"] != firstProject_ && state["threadId"].toString().isEmpty()
                    && threads.isEmpty() && rows.isEmpty() && !writable, "old project selection leaked");
            require(projects_->SelectProject(firstProject_, error), qPrintable(error));
            require(!sessions_->Snapshot()["canRemoveProject"].toBool(true), "unlisted project removable on return");
            stage_ = HotRefused;
            break;
        case HotRefused:
            if (state["projectId"] != firstProject_ || rows.isEmpty()) return;
            require(!writable && state["permission"] == "read-only" && !state["error"].toString().isEmpty(),
                    "a failed hot permission recheck enabled input");
            verifyFirst(rows);
            sessions_->Send("unverified");
            require(!sessions_->Snapshot()["canSend"].toBool(), "unconfirmed sandbox accepted input");
            sessions_->SelectThread("primary");
            stage_ = Back;
            break;
        case Back: {
            if (!writable) return;
            require(state["projectId"] == firstProject_ && state["threadId"] == "primary"
                    && state["permission"] == "read-only", "read-only lost after switching projects");
            verifyFirst(rows);
            sessions_->SetProfile("other");
            require(sessions_->Snapshot().value("profileId") == "chosen" &&
                    !sessions_->Snapshot().value("error").toString().isEmpty(), "changed provider on live thread");
            auto changed = settings_->ModelSettings();
            changed.profiles[1].model = "unrelated-model";
            require(settings_->SaveModelSettings(changed, error), qPrintable(error));
            require(sessions_->Snapshot()["canSend"].toBool() && !state["canSteer"].toBool(true),
                    "unrelated settings disabled an idle thread or enabled steering");
            sessions_->SetPermission("workspace-write");
            stage_ = Plan;
            break;
        }
        case Plan:
            if (!writable || state["permission"] != "workspace-write") return;
            sessions_->SetPlanMode(true);
            stage_ = SendPlan;
            break;
        case SendPlan:
            if (!writable || !state["planMode"].toBool()) return;
            require(receipt >= 0, "missing client input counter");
            beforePlanInput_ = receipt;
            sessions_->Send("input-t2");
            stage_ = Running;
            break;
        case Running:
            if (!state["busy"].toBool() || !state["canQueue"].toBool()) return;
            require(receipt == beforePlanInput_ + 1, "turn/start not acknowledged once");
            require(!writable && state["planMode"].toBool() && queue.isEmpty(), "active plan lost state");
            history("archive", "primary", ActiveRefused);
            break;
        case ActiveRefused:
            require(!historyError_.isEmpty() && state["canQueue"].toBool(), "active turn allowed archiving");
            historyError_.clear();
            sessions_->Enqueue("invalid", QJsonArray{QJsonObject{{"name", "fixture"}, {"path", "not-listed"}}});
            require(!sessions_->Snapshot()["error"].toString().isEmpty(), "queue accepted an unlisted skill");
            sessions_->Enqueue("later");
            stage_ = Queued;
            break;
        case Queued: {
            if (queue.isEmpty() || !state["canQueue"].toBool()) return;
            require(receipt == beforePlanInput_ + 2 && state["canRemoveQueued"].toBool(),
                    "queue receipt or removal permission missing");
            require(queue.size() == 1 && queue.first().toObject()["id"] == "native-queued"
                    && queue.first().toObject()["text"] == "later" && queue.first().toObject()["canSteer"].toBool()
                    && state["busy"].toBool() && state["canSteer"].toBool(),
                    "queue is not the authoritative native listing");
            require(markers.size() == 1 && marker == "fixture", "missing queue skill");
            queuedSkills_ = QJsonArray{QJsonObject{{"name", marker}, {"path", markers.first().toObject()["path"]}}};
            sessions_->Enqueue("adjust-t2", queuedSkills_);
            stage_ = Multiple;
            break;
        }
        case Multiple: {
            if (!state["canQueue"].toBool() || queue.size() < 2) return;
            const auto selected = queue[1].toObject();
            require(receipt == beforePlanInput_ + 3 && queue.size() == 6 && selected["id"] == "chosen"
                    && selected["text"] == "adjust-t2" && selected["skills"].toArray() == queuedSkills_
                    && selected["canSteer"].toBool() && !find(queue, "attachment")["canSteer"].toBool(true),
                    "skill queue, unsupported input or client receipt changed");
            steer("chosen", true);
            steer("chosen", false); // Double click cannot transfer the same entry twice.
            stage_ = Steered;
            break;
        }
        case Steered:
            if (find(rows, "steered", "t2").isEmpty() || !state["canQueue"].toBool()) return;
            require(receipt == beforePlanInput_ + 3 && queue.size() == 5 && find(queue, "chosen").isEmpty()
                    && queue.first().toObject()["id"] == "native-queued", "steer consumed a draft or the wrong row");
            require(find(rows, "steered", "t2")["text"] == "adjust-t2\n$fixture" && state["busy"].toBool(),
                    "text and skill did not reach the original native turn");
            steer("gone", false);
            stage_ = AlreadyGone;
            break;
        case AlreadyGone:
            if (!state["canQueue"].toBool() || !find(queue, "gone").isEmpty()) return;
            require(queue.size() == 4 && receipt == beforePlanInput_ + 3, "failed delete changed input");
            steer("reject", false, {{"text", "recover me"}, {"skills", queuedSkills_}});
            stage_ = SteerRejected;
            break;
        case SteerRejected:
            if (!state["canQueue"].toBool() || !find(queue, "reject").isEmpty()) return;
            require(queue.size() == 3 && receipt == beforePlanInput_ + 3, "rejected steer was resubmitted");
            steer("uncertain", false, {{"text", "check before sending"}, {"skills", QJsonArray{}}});
            stage_ = Unconfirmed;
            break;
        case Unconfirmed:
            if (!state["canQueue"].toBool() || !find(queue, "uncertain").isEmpty()) return;
            require(queue.size() == 2 && receipt == beforePlanInput_ + 3, "wrong turn acknowledged an input");
            steer("attachment", false);
            stage_ = AttachmentRefused;
            break;
        case AttachmentRefused:
            require(state["canRemoveQueued"].toBool() && !find(queue, "attachment").isEmpty(),
                    "unrepresentable input was deleted or cannot be withdrawn");
            sessions_->RemoveQueued("attachment");
            stage_ = AttachmentRemoved;
            break;
        case AttachmentRemoved:
            if (!state["canRemoveQueued"].toBool() || queue.size() != 1) return;
            require(queue.first().toObject()["id"] == "native-queued", "withdrawal lost the original queue head");
            sessions_->RemoveQueued(queue.first().toObject()["id"].toString());
            stage_ = Removed;
            break;
        case Removed:
            if (!queue.isEmpty() || !state["canQueue"].toBool()) return;
            require(receipt == beforePlanInput_ + 3, "withdrawal counted as input");
            require(state["busy"].toBool(), "queue deletion interrupted active turn");
            sessions_->Stop();
            stage_ = Stopped;
            break;
        case Stopped: {
            if (!writable) return;
            require(rows.last().toObject()["role"] == "system" && rows.last().toObject()["turnId"] == "t2"
                    && rows.last().toObject()["text"] == QStringLiteral("原生回合已中断"),
                    "interrupt did not follow native terminal state");
            // A click initiated while busy can arrive after the turn ended.
            sessions_->Enqueue("late queue click", queuedSkills_);
            const auto after = sessions_->Snapshot();
            require(!after["error"].toString().isEmpty() && after["inputReceipt"].toInteger(-1) == receipt
                    && after["canSend"].toBool(),
                    "late enqueue was converted into a new turn");
            sessions_->SetPlanMode(false);
            stage_ = LeavePlan;
            break;
        }
        case LeavePlan:
            if (!writable || state["planMode"].toBool(true)) return;
            sessions_->SetPermission("danger-full-access");
            stage_ = FullAccess;
            break;
        case FullAccess:
            if (!writable || state["permission"] != "danger-full-access") return;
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
            if (rows.isEmpty() || state["error"].toString().isEmpty()) return;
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
            if (rows.size() < 10) return;
            require(rows.size() == 10 && !state["hasMore"].toBool() && !state["busy"].toBool(), "pagination");
            verifyFirst(rows);
            require(rows[5].toObject()["text"] == "input-t2" && rows[6].toObject()["text"] == "adjust-t2\n$fixture"
                    && rows[6].toObject()["turnId"] == "t2" && rows[7].toObject()["role"] == "system"
                    && rows[8].toObject()["text"] == "input-t3" && rows[9].toObject()["role"] == "error"
                    && rows[9].toObject()["text"].toString().contains("HTTP 401"),
                    "turn order or repeated item IDs across turns");
            if (!cold_) {
                sessions_->SetPermission("read-only");
                stage_ = ReadOnly;
                return;
            } else if (!checkedReadOnlyReconnect_) {
                checkedReadOnlyReconnect_ = true;
                stage_ = Restored;
                sessions_->Reconnect();
                return;
            } else {
                auto changed = settings_->ModelSettings();
                changed.profiles[0].apiKey = "fixture-new-key";
                require(settings_->SaveModelSettings(changed, error), qPrintable(error));
                sessions_->Send("old credential");
                const auto stale = sessions_->Snapshot();
                require(!stale["canSend"].toBool() && !stale["error"].toString().isEmpty(), "stale provider");
            }
            finish();
            break;
        case ReadOnly:
            if (!writable || state["permission"] != "read-only") return;
            require(!state["canSteer"].toBool(true) && queue.isEmpty(), "stale action on idle restored thread");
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
        case HistoryReady:
            if (!writable || !state["canRemoveProject"].toBool()) return;
            require(state["threadId"] == "source" && threads.size() == 2 && !find(threads, "spare").isEmpty(),
                    "missing original conversations");
            history("archive", "outside", ForeignRefused);
            break;
        case ForeignRefused:
            require(!historyError_.isEmpty() && state["threadId"] == "source", "foreign archive accepted");
            history("search", "Needle", Searched);
            break;
        case Searched: {
            const auto results = historyResult_["data"].toArray();
            require(results.size() == 1 && find(results, "source")["title"] == "Needle notes",
                    "search lost native identity or title");
            history("compact", "source", Compacted);
            break;
        }
        case Compacted:
            if (!writable || !state["canRemoveProject"].toBool() || find(rows, "summary", "compact").isEmpty()) return;
            require(!find(rows, "opening", "original").isEmpty(), "compaction removed original history");
            history("archive", "spare", Archived);
            break;
        case Archived:
            if (!state["canRemoveProject"].toBool()) return;
            require(find(threads, "spare").isEmpty() && !find(threads, "source").isEmpty(), "archive lost wrong root");
            history("archived", {}, ArchiveList);
            break;
        case ArchiveList: {
            const auto results = historyResult_["data"].toArray();
            require(results.size() == 1 && find(results, "spare")["title"] == "Reference", "wrong archive listing");
            history("unarchive", "outside", ForeignRestoreRefused);
            break;
        }
        case ForeignRestoreRefused:
            require(!historyError_.isEmpty() && state["threadId"] == "source", "foreign restore accepted");
            history("unarchive", "spare", Unarchived);
            break;
        case Unarchived:
            if (!state["canRemoveProject"].toBool() || find(threads, "spare").isEmpty()) return;
            history("fork", "source", Forked);
            break;
        case Forked: {
            const auto branch = find(threads, "branch");
            if (!state["canRemoveProject"].toBool() || branch.isEmpty()) return;
            require(historyResult_["id"] == "branch" && !branch["isSubAgent"].toBool(true)
                    && branch["parentThreadId"].toString().isEmpty()
                    && !find(threads, "source").isEmpty() && !find(threads, "spare").isEmpty()
                    && threads.size() == 3 && state["permission"] != "danger-full-access",
                    "fork replaced a source, became an agent or gained full access");
            sessions_->SelectThread("branch");
            stage_ = BranchSelected;
            break;
        }
        case BranchSelected:
            if (!writable) return;
            require(state["threadId"] == "branch" && state["permission"] == "read-only"
                    && !find(rows, "opening", "original").isEmpty(), "fork lost permission or history");
            finish();
            break;
        case UnverifiedQueue:
            require(!writable, "unknown loaded queue was resumed");
            if (state["error"].toString().isEmpty() || queue.isEmpty() || !state["canRemoveQueued"].toBool()) return;
            require(state["threadId"] == "waiting" && queue.size() == 1 && !find(queue, "leftover").isEmpty()
                    && receipt == 0, "unverified queue lost or counted as new input");
            sessions_->RemoveQueued("leftover");
            stage_ = ColdWithdrawn;
            break;
        case ColdWithdrawn:
            if (!queue.isEmpty()) return;
            require(!writable && receipt == 0, "cold withdrawal granted input");
            firstProject_ = state["projectId"].toString();
            sessions_->NewThread(firstProject_, "chosen", "read-only");
            stage_ = FirstDraft;
            break;
        case FirstDraft:
            if (!writable) return;
            require(state["threadId"] == "draft-a" && rows.isEmpty() && receipt == 0, "first draft missing");
            sessions_->NewThread(firstProject_, "chosen", "workspace-write");
            stage_ = SecondDraft;
            break;
        case SecondDraft:
            if (!writable) return;
            require(state["threadId"] == "draft-b" && !find(threads, "draft-a").isEmpty()
                    && state["permission"] == "workspace-write", "second creation discarded first draft");
            sessions_->SelectThread("draft-a");
            stage_ = DraftBack;
            break;
        case DraftBack:
            if (!writable) return;
            require(state["threadId"] == "draft-a" && state["profileId"] == "chosen" && receipt == 0
                    && state["permission"] == "read-only" && rows.isEmpty(), "live draft lost its native binding");
            sessions_->SetPermission("danger-full-access");
            stage_ = Elevated;
            break;
        case Elevated:
            if (!writable || state["permission"] != "danger-full-access") return;
            sessions_->Send("input-active");
            stage_ = ActiveFull;
            break;
        case ActiveFull:
            if (!state["canQueue"].toBool()) return;
            require(receipt == 1 && state["busy"].toBool(), "active turn receipt missing");
            sessions_->Enqueue("after interrupt");
            stage_ = HeldQueue;
            break;
        case HeldQueue:
            if (!state["canQueue"].toBool() || queue.isEmpty()) return;
            require(receipt == 2 && !find(queue, "held").isEmpty(), "queue submission not confirmed");
            sessions_->Stop();
            stage_ = InterruptedFull;
            break;
        case InterruptedFull:
            if (state["busy"].toBool()) return;
            require(!find(queue, "held").isEmpty(), "interruption lost native queued input");
            sessions_->SelectThread("draft-b");
            stage_ = SwitchAway;
            break;
        case SwitchAway:
            if (!writable) return;
            require(state["threadId"] == "draft-b" && queue.isEmpty() && receipt == 0,
                    "queue or client receipt crossed threads");
            sessions_->Send("input-race");
            stage_ = RaceActive;
            break;
        case RaceActive:
            if (!state["canQueue"].toBool()) return;
            require(receipt == 1, "race turn receipt missing");
            sessions_->Enqueue("for race only");
            stage_ = RaceQueued;
            break;
        case RaceQueued:
            if (!state["canSteer"].toBool() || find(queue, "moving").isEmpty()) return;
            require(receipt == 2, "race queue receipt missing");
            steer("moving", false, {{"text", "for race only"}, {"skills", QJsonArray{}}});
            stage_ = TurnChanged;
            break;
        case TurnChanged:
            if (!queue.isEmpty() || find(rows, "input", "successor").isEmpty()) return;
            require(receipt == 2 && state["busy"].toBool() && !find(rows, "input", "race").isEmpty(),
                    "late transfer changed the successor or the draft receipt");
            sessions_->SelectThread("draft-a");
            stage_ = RestrictionFailed;
            break;
        case RestrictionFailed: {
            require(!writable && !state["canQueue"].toBool(), "failed restriction enabled input");
            if (state["error"].toString().isEmpty() || !state["canRemoveQueued"].toBool()) return;
            require(state["threadId"] == "draft-a" && state["permission"] != "danger-full-access"
                    && !find(queue, "held").isEmpty() && receipt == 2, "lost blocked native submission");
            auto rotated = settings_->ModelSettings();
            rotated.profiles[0].apiKey = "fixture-revoked";
            require(settings_->SaveModelSettings(rotated, error), qPrintable(error));
            stage_ = Withdraw;
            break;
        }
        case Withdraw:
            require(!writable && state["canRemoveQueued"].toBool(), "changed credential blocked withdrawal");
            sessions_->RemoveQueued("held");
            stage_ = Withdrawn;
            break;
        case Withdrawn:
            if (!queue.isEmpty()) return;
            require(!writable && receipt == 2, "withdrawal sent input or restored authorization");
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
