#include "IModelSettings.h"
#include "IProjectModule.h"
#include "ISessionModule.h"

#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonDocument>
#include <QHash>
#include <QSet>
#include <QUuid>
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
    require(find(rows, "input", "t1")["text"] == "input-t1\n$fixture", "user identity or skill lost");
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
    bool sawRestoring_ = false, exposedDefault_ = false;
    bool sawConfirming_ = false;
    bool leakedProject_ = false;
    QString accessPhase_;
    bool sawUnverifiedTree_ = false, unsafeRemoval_ = false;
    QString firstProject_, otherProject_, projectError_;
    bool openingProject_ = false;
    bool historyPending_ = false;
    bool activated_ = false;
    QSet<QString> goalStatuses_;
    QJsonObject hookReview_;
    bool partialPage_ = false;
    QJsonObject historyResult_;
    QString historyError_;
    qint64 beforePlanInput_ = 0;
    QJsonArray queuedSkills_;
    int pendingSteers_ = 0;
    QHash<QString, QSet<QString>> confirmed_;
    QString invalidSteer_;
    QString directRecoveryId_, entryFingerprint_;
    QElapsedTimer timer_;
    QDir root_;
    enum Stage { Setup, OpenOther, OpenMain, Created, Approvals, ApprovalAway, ApprovalBack, Complete, Child, Parent,
                 Away, HotRefused, Back, Plan, SendPlan, Running, Queued, Multiple, Edited, Moved, RestoredEdit, Steered, AlreadyGone,
                 SteerRejected, Unconfirmed, AttachmentRefused, AttachmentRemoved, Removed, Stopped, HeldAfterStop, Continued, LeavePlan, FullAccess, ReadOnly,
                 Lost, SandboxRefused, ApprovalRefused, Restored, Earlier, Navigation, AgentSelected, Creating,
                 Returned, RenameFailed, Renamed, ActiveDescendant, DeleteFailed, Deleting, Deleted,
                 ActiveRefused, HistoryReady, ForeignRefused, Searched, Compacted, ActiveGoalRefused,
                 UnknownGoalRefused, Archived, ArchiveList,
                 ForeignRestoreRefused, Unarchived, Forked, BranchSelected, UnverifiedQueue, ColdWithdrawn, FirstDraft, SecondDraft,
                 DraftBack, Elevated, ActiveFull, HeldQueue, InterruptedFull, SwitchAway, RaceActive, RaceQueued, TurnChanged, RestrictionFailed,
                 Withdraw, Withdrawn, AccessReady, AccessAlias, AccessTurn, AccessWindow, AccessRejected,
                 AccessLost, StopActive, StopHeld, StopEnded, StartedCold, TransferReady, TransferChanged, FileReplaced, MetadataChanged, TransferAccepted, TransferEnded, TransferLost,
                 DirectEarly, DirectRejected, DirectLate, DirectReconnected, IsolationFailed, Isolated, CustomConfirmed, ReopenedRestricted, ChildrenHeld, TerminalHeld, Unsubscribing, Resubscribed,
                 ChangeWhileDetached, ReopenNewModel, VerifyNewModel, RestoreModel,
                 PageInitial, PageFailure, PageRetry, PageLeaving, PageSwitched,
                 BusyDeparture, ReleasedIdle, QueuedConfirmed, GoalCold, GoalOpened, GoalRead, HooksChecked,
                 HookStale, HookTrusted, BoardRejected, BoardChecked, GoalStopping, GoalStopped, GoalCleared,
                 GoalRestarted, GoalPartial, GoalRechecked, GoalStaleStop, GoalSwitchStop, GoalAway, GoalBack,
                 GoalLost, GoalReturned, Finished } stage_ = Setup;

    void reviewRecovery(const QJsonObject& state, const QString& text, const QJsonArray& skills,
                        const QString& origin = "withdrawn") {
        const auto recovery = state["steerRecovery"].toObject();
        const auto id = recovery["id"].toString();
        require(!id.isEmpty() && !recovery["reason"].toString().isEmpty() && recovery["state"] == origin
                && recovery["text"] == text && recovery["skills"].toArray() == skills && !state["canSteer"].toBool()
                && !state["canSteerNow"].toBool(),
                "missing original text, skills or unresolved steer protection");
        require(!sessions_->DismissSteerRecovery("stale") && sessions_->DismissSteerRecovery(id)
                && sessions_->Snapshot()["steerRecovery"].toObject().isEmpty()
                && !sessions_->DismissSteerRecovery(id), "wrong recovery dismissed or consumed twice");
    }

    void sendInput(const QString& text, const QJsonArray& skills = {}, bool unknown = false) {
        const auto owner = sessions_->Snapshot()["threadId"].toString();
        ++pendingSteers_;
        sessions_->Send(text, skills, [this, owner, text, skills, unknown](QJsonObject result, QString error) {
            const auto message = result.take("clientUserMessageId").toString();
            if (unknown) directRecoveryId_ = result.take("recoveryId").toString();
            if (--pendingSteers_ < 0 || owner.isEmpty() || QThread::currentThread() != qApp->thread()
                || (unknown ? error.isEmpty() || directRecoveryId_.isEmpty() || !message.isEmpty()
                             || result != QJsonObject{{"text", text}, {"skills", skills}}
                           : !error.isEmpty() || QUuid(message).isNull() || confirmed_[owner].contains(message)
                             || !result.isEmpty())) {
                invalidSteer_ = "unexpected automatic queue reply for " + owner;
            } else if (!unknown) confirmed_[owner].insert(message);
        });
    }

    void steer(const QString& id, bool accepted, QJsonObject restore = {}) {
        ++pendingSteers_;
        const auto snapshot = sessions_->Snapshot();
        sessions_->SteerQueued(snapshot["threadId"].toString(), snapshot["activeTurnId"].toString(), id,
            find(snapshot["queued"].toArray(), id)["entryFingerprint"].toString(), [this, id, accepted, restore](QJsonObject result, QString error) {
            if (--pendingSteers_ < 0 || error.isEmpty() != accepted || result != restore)
                invalidSteer_ = "unexpected steer callback for " + id;
        });
    }

    void direct(const QString& text, const QJsonArray& skills, bool accepted, bool uncertain = false) {
        ++pendingSteers_;
        sessions_->SteerNow(text, skills, [this, text, skills, accepted, uncertain](QJsonObject result, QString error) {
            if (uncertain) directRecoveryId_ = result.take("recoveryId").toString();
            const auto expected = accepted ? QJsonObject{} : QJsonObject{{"text", text}, {"skills", skills}};
            if (--pendingSteers_ < 0 || error.isEmpty() != accepted || result != expected
                || (uncertain && directRecoveryId_.isEmpty())
                || error.contains("PRIVATE-FIXTURE-") || QThread::currentThread() != qApp->thread())
                invalidSteer_ = "unexpected immediate steer callback";
        });
    }

    void native(const QString& action, QJsonObject params, Stage next) {
        stage_ = next;
        historyPending_ = true;
        if (action == "thread/queue/update" || action == "thread/queue/reorder")
            params["queueFingerprint"] = sessions_->Snapshot()["queueFingerprint"];
        sessions_->NativeAction(action, params, [this, next](QJsonObject result, QString error) {
            require(historyPending_ && stage_ == next && QThread::currentThread() == qApp->thread(),
                    "duplicate, off-thread or stale operation callback");
            historyResult_ = result;
            historyError_ = error;
            historyPending_ = false;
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

    bool saving_ = false;
    void saveModels(const AgentModelSettings& models, std::function<void()> next) {
        QString reason;
        saving_ = true;
        const bool accepted = settings_->SaveModelSettings(models, reason,
            [this, next = std::move(next)](QString error) {
                require(saving_ && QThread::currentThread() == qApp->thread(), "invalid settings callback");
                saving_ = false;
                projectError_ = error;
                if (error.isEmpty()) next();
            });
        require(accepted, qPrintable(reason));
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
        const auto phase = qEnvironmentVariable("AGENT_SESSION_PASS");
        if (phase.startsWith("access-")) {
            accessPhase_ = phase;
            stage_ = AccessReady;
        }
        if (phase.startsWith("transfer-")) {
            accessPhase_ = phase;
            stage_ = TransferReady;
        }
        if (phase == "page-safety") stage_ = PageInitial;
        if (phase == "goals") stage_ = GoalCold;
        token_ = sessions_->Subscribe([this] {
            if (QThread::currentThread() != qApp->thread()) {
                wrongThread_ = true;
                return;
            }
            const auto state = sessions_->Snapshot();
            if (state["goal"].isObject()) goalStatuses_.insert(state["goal"].toObject()["status"].toString());
            if (stage_>=PageFailure && stage_<=PageSwitched && state["threadId"]=="primary") {
                const auto count = state["messages"].toArray().size();
                if ((count!=0 && count!=1 && count!=7) ||
                    (stage_==PageFailure && (count!=1 || state["steerRecovery"].toObject()["state"]!="submission")))
                    partialPage_ = true;
            }
            if (accessPhase_ == "access-custom-disconnect" && state["ready"].toBool() && state["threadId"] == "primary")
                stage_ = AccessLost;
            if ((stage_ == Steered || stage_ == DirectLate) && state["steerConfirming"].toBool()
                && !state["canSteer"].toBool() && !state["canSteerNow"].toBool()
                && state["steerRecovery"].toObject().isEmpty()) sawConfirming_ = true;
            if (!otherProject_.isEmpty() && state["projectId"] == otherProject_
                && (!state["threadId"].toString().isEmpty() || !state["threads"].toArray().isEmpty()
                    || !state["messages"].toArray().isEmpty() || state["canSend"].toBool()))
                leakedProject_ = true;
            if (accessPhase_ == "access-cold" && state["threadId"].toString().isEmpty()
                && !find(state["threads"].toArray(), "primary").isEmpty()) {
                sawRestoring_ = true;
                if (!state["permissionPending"].toBool()) exposedDefault_ = true;
            }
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
        require(!leakedProject_, "conversation exposed in an unrelated project notification");
        require(!unsafeRemoval_, "project removal allowed before descendant verification");
        const auto state = sessions_->Snapshot();
        const auto rows = state["messages"].toArray(), threads = state["threads"].toArray();
        const auto pending = state["requests"].toArray();
        const bool ready = state["ready"].toBool(), writable = state["canSend"].toBool() && !state["busy"].toBool();
        const bool activeQueue = state["busy"].toBool() && state["canSend"].toBool();
        require(state["permissionConfirmed"].isBool() && state["permissionPending"].isBool()
                && state["permissionChanging"].isBool()
                && (!state["permissionChanging"].toBool() || state["permissionPending"].toBool())
                && !(state["permissionPending"].toBool() && state["permissionConfirmed"].toBool())
                && (!state["canSend"].toBool() || state["permissionConfirmed"].toBool()), "unconfirmed native permission allowed input");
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
        if (!ready && stage_ != Lost && stage_ != TransferLost && stage_ != AccessLost && stage_ != GoalLost) return;
        require(projectError_.isEmpty(), qPrintable(projectError_));
        require(invalidSteer_.isEmpty(), qPrintable(invalidSteer_));
        if (saving_ || openingProject_ || historyPending_ || (pendingSteers_ && stage_ != InterruptedFull)) return;
        if (stage_ != ForeignRefused && stage_ != ActiveRefused && stage_ != ForeignRestoreRefused
            && stage_ != FileReplaced && stage_ != MetadataChanged && stage_ != IsolationFailed
            && stage_ != HookStale && stage_ != BoardRejected && stage_ != ActiveGoalRefused)
            require(historyError_.isEmpty(), qPrintable(historyError_));
        QString error;
        const auto primary = find(threads, "primary");
        const auto markers = state["skills"].toArray();
        const auto queue = state["queued"].toArray();
        const auto receipt = confirmed_.value(state["threadId"].toString()).size();
        const auto marker = markers.isEmpty() ? QString{} : markers.first().toObject().value("name").toString();
        switch (stage_) {
        case GoalCold:
        case GoalReturned: {
            if (!state["canResumeThread"].toBool()) return;
            const auto goal = state["goal"].toObject();
            require(!writable && !state["permissionConfirmed"].toBool() && !state["canSetGoal"].toBool()
                    && !state["canReadBoard"].toBool() && state["canPauseGoal"].toBool()
                    && state["goalKnown"].toBool() && goal["status"] == "active"
                    && goal["tokensUsed"] == 23 && goal["timeUsedSeconds"] == 4 && goal["tokenBudget"] == 160
                    && find(rows, "context", "past")["role"] == "system", "cold history woke the goal or lost native state");
            if (stage_ == GoalReturned) {
                require(goal["objective"] == "accepted-before-disconnect" && receipt == 0, "lost native goal after reconnect");
                return finish();
            }
            require(goal["objective"] == "saved", "wrong cold goal");
            return native("thread/resume", {{"threadId", "primary"}}, GoalOpened);
        }
        case GoalOpened:
            if (!writable || !state["canSetGoal"].toBool() || !primary["canSetRead"].toBool()) return;
            require(state["canReadBoard"].toBool() && !state["canResumeThread"].toBool(), "explicit resume failed");
            native("thread/goal/get", {{"threadId", "primary"}}, GoalRead);
            return sessions_->NativeAction("thread/readState/update", {{"threadId", "primary"},
                {"operation", QJsonObject{{"type", "read"}}}, {"expectedRevision", primary["readRevision"]}},
                [](QJsonObject, QString error) { require(error.isEmpty(), "concurrent read-state update failed"); });
        case GoalRead:
            if (primary["readRevision"] != "seen") return;
            require(!state["goalPending"].toBool() && historyResult_["goal"].toObject()["status"] == "blocked"
                    && state["goal"].toObject()["status"] == "blocked"
                    && goalStatuses_.contains("usageLimited") && goalStatuses_.contains("budgetLimited")
                    && goalStatuses_.contains("complete"), "late get replaced a newer goal event");
            return native("hooks/list", {{"threadId", "primary"}}, HooksChecked);
        case HooksChecked: {
            const auto hooks = historyResult_["data"].toArray();
            const auto runs = state["hookRuns"].toArray();
            if (runs.size() < 2 || runs.at(1).toObject()["status"] == "running") return;
            require(hooks.size() == 1 && historyResult_["scope"] == "thread" && historyResult_["warningCount"] == 1
                    && !QJsonDocument(historyResult_).toJson().contains("PRIVATE-FIXTURE-")
                    && runs.size() == 2 && runs.first().toObject()["status"] == "blocked"
                    && runs.last().toObject()["status"] == "completed" && runs.last().toObject()["durationMs"] == 112,
                    "native hook redaction or repeated handler identity");
            const auto hook = hooks.first().toObject();
            require(hook["canTrust"].toBool(), "explicit hook review missing");
            hookReview_ = {{"threadId", "primary"}, {"confirmed", true}, {"currentHash", hook["currentHash"]}, {"key", hook["key"]}};
            auto wrong = hookReview_;
            wrong["currentHash"] = "sha256:" + QString(64, 'e');
            return native("hooks/trust", wrong, HookStale);
        }
        case HookStale:
            require(!historyError_.isEmpty(), "changed native hook trusted");
            historyError_.clear();
            return native("hooks/trust", hookReview_, HookTrusted);
        case HookTrusted:
            require(historyResult_["data"].toArray().size() == 1
                    && historyResult_["data"].toArray().first().toObject()["trustStatus"] == "trusted",
                    "hook trust not read back");
            return native("thread/messageBoard/read", {{"threadId", "primary"}, {"operation", "post"},
                        {"arguments", QJsonObject{}}}, BoardRejected);
        case BoardRejected:
            require(!historyError_.isEmpty(), "message board mutation accepted");
            historyError_.clear();
            return native("thread/messageBoard/read", {{"threadId", "primary"}, {"operation", "get_channels"},
                        {"arguments", QJsonObject{}}}, BoardChecked);
        case BoardChecked:
            require(historyResult_["result"].toObject()["n_returned"] == 1, "native board read lost");
            stage_ = GoalStopping;
            sessions_->NativeAction("thread/goal/set", {{"threadId", "primary"}, {"status", "active"}},
                [this](QJsonObject, QString error) { require(error.isEmpty() && !activated_, "goal activation receipt");
                    activated_ = true; });
            break;
        case GoalStopping:
            if (state["activeTurnId"] != "goal-turn") return;
            require(!activated_ && state["goalPending"].toBool(), "turn did not arrive before goal receipt");
            sessions_->Stop("primary", "goal-turn");
            sessions_->Stop("primary", "goal-turn");
            return native("thread/messageBoard/read", {{"threadId", "primary"}, {"operation", "get_channels"},
                        {"arguments", QJsonObject{}}}, GoalStopped);
        case GoalStopped:
            if (!writable || state["goalPending"].toBool()) return;
            require(activated_ && state["goal"].toObject()["status"] == "paused" && receipt == 0,
                    "stop raced goal activation or sent input");
            return native("thread/goal/set", {{"threadId", "primary"}, {"status", "active"}}, GoalRestarted);
        case GoalRestarted:
            if (state["activeTurnId"] != "pause-error") return;
            stage_ = GoalPartial;
            return sessions_->Stop("primary", "pause-error");
        case GoalPartial:
            if (state["busy"].toBool() || state["goalPending"].toBool()) return;
            require(!state["goalError"].toString().isEmpty() && !state["goalKnown"].toBool(),
                    "interruption masked an unconfirmed pause");
            return native("thread/goal/get", {{"threadId", "primary"}}, GoalRechecked);
        case GoalRechecked:
            require(state["goal"].toObject()["status"] == "active" && !state["busy"].toBool(),
                    "active goal fabricated a running turn");
            return native("thread/messageBoard/read", {{"threadId", "primary"}, {"operation", "get_channels"},
                        {"arguments", QJsonObject{}}}, GoalStaleStop);
        case GoalStaleStop:
            if (state["activeTurnId"] != "stale-stop") return;
            native("thread/goal/get", {{"threadId", "primary"}}, GoalSwitchStop);
            return sessions_->Stop("primary", "stale-stop");
        case GoalSwitchStop:
            if (state["activeTurnId"] != "switch-stop") return;
            require(state["goal"].toObject()["objective"] == "revised" && !state["goalPending"].toBool()
                    && !find(threads, "worker").isEmpty(), "late stop targeted a replacement turn");
            stage_ = GoalAway;
            sessions_->NativeAction("thread/goal/get", {{"threadId", "primary"}}, [](QJsonObject, QString error) {
                require(!error.isEmpty(), "missing goal read confirmation");
            });
            sessions_->Stop("primary", "switch-stop");
            sessions_->Stop("primary", "switch-stop");
            return sessions_->SelectThread("worker");
        case GoalAway:
            if (state["threadId"] != "worker" || primary["title"] != "stop-finished") return;
            require(!state["goalKnown"].toBool() && !state["busy"].toBool() && !state["canSend"].toBool(),
                    "pending stop leaked into another agent");
            stage_ = GoalBack;
            return sessions_->SelectThread("primary");
        case GoalBack:
            if (!writable || !state["canStartQueued"].toBool()) return;
            require(state["goal"].toObject()["status"] == "paused" && queue.size() == 1
                    && queue.first().toObject()["id"] == "kept" && state["canRemoveQueued"].toBool(),
                    "reselect lost the original pause or the pending queue");
            return native("thread/goal/clear", {{"threadId", "primary"}}, GoalCleared);
        case GoalCleared:
            require(state["goalKnown"].toBool() && state["goal"].isNull(), "goal clear not reflected");
            stage_ = GoalLost;
            sessions_->NativeAction("thread/goal/set", {{"threadId", "primary"}, {"objective", "accepted-before-disconnect"},
                {"status", "active"}, {"tokenBudget", 160}}, [](QJsonObject, QString error) {
                    require(!error.isEmpty(), "missing mutation reply was reported successful");
                });
            break;
        case GoalLost:
            if (ready) return;
            require(!state["goalKnown"].toBool() && !state["canSend"].toBool(), "stale goal survived disconnect");
            stage_ = GoalReturned;
            return sessions_->Reconnect();
        case PageInitial:
            if (rows.size()!=1 || !state["hasMore"].toBool()) return;
            require(rows.first().toObject()["id"]=="recent" && state["steerRecovery"].toObject()["state"]=="submission",
                    "missing unresolved submission before history load");
            stage_=PageFailure;
            return sessions_->More();
        case PageFailure:
            if (state["error"].toString().isEmpty()) return;
            require(!partialPage_ && rows.size()==1 && state["hasMore"].toBool() &&
                    state["steerRecovery"].toObject()["state"]=="submission", "failed page confirmed input");
            stage_=PageRetry;
            return sessions_->More();
        case PageRetry:
            if (rows.size()!=7) return;
            require(!partialPage_ && state["steerRecovery"].toObject().isEmpty() && state["hasMore"].toBool(),
                    "partial publication or delayed receipt lost");
            for (int i=0;i<6;++i) {
                const auto row=rows.at(i).toObject();
                require(row["turnId"]=="page"+QString::number(i/2) && row["id"]=="row"+QString::number(i),
                        "interleaved item or cursor order");
            }
            require(rows.last().toObject()["id"]=="recent", "older page replaced recent data");
            stage_=PageLeaving;
            return sessions_->More();
        case PageLeaving:
            if (primary["title"]!="switch-now") return;
            stage_=PageSwitched;
            return sessions_->SelectThread("secondary");
        case PageSwitched:
            if (!writable || state["threadId"]!="secondary" || rows.isEmpty()) return;
            require(!partialPage_ && rows.size()==1 && rows.first().toObject()["id"]=="secondary",
                    "late history reply leaked after selection change");
            return finish();
        case TransferReady: {
            if (markers.isEmpty() || state["threadId"] != "primary") return;
            queuedSkills_ = QJsonArray{QJsonObject{{"name", marker}, {"path", markers.first().toObject()["path"]}}};
            require(receipt == 0, "recovery fabricated a send receipt");
            if (accessPhase_ == "transfer-submit") {
                if (!writable) return;
                stage_ = TransferLost;
                sendInput("  keep exact text\n", queuedSkills_, true);
                require(!sessions_->Snapshot()["canSend"].toBool(), "duplicate ordinary submission enabled");
                break;
            }
            if (accessPhase_ == "transfer-scope" || accessPhase_ == "transfer-isolate") {
                if (!state["queueReady"].toBool() || !state["permissionConfirmed"].toBool()
                    || find(rows, "delivered", "guide").isEmpty()) return;
                require(queue.isEmpty() && !state["error"].toString().isEmpty() && !state["canSend"].toBool()
                        && !primary["canArchive"].toBool() && !primary["canDelete"].toBool()
                        && !state["canRemoveProject"].toBool() && state["steerRecovery"].toObject().isEmpty(),
                        "unmatched recovery was hidden, exposed or did not protect the root");
                require(state["recoveryIssue"].toObject()["kind"] == "scope", "unidentified scope mismatch");
                if (accessPhase_ == "transfer-isolate") {
                    const auto issue = state["recoveryIssue"].toObject();
                    if (!issue["canIsolate"].toBool()) return;
                    native("isolateRecovery", {{"threadId", "primary"}, {"token", issue["token"]},
                        {"historyChecked", true}, {"queueChecked", true}}, Isolated);
                    break;
                }
                sessions_->Send("do not replace");
                return finish();
            }
            if (accessPhase_ == "transfer-submit-queued") {
                require(!writable, "automatic resume of an unconfirmed cold queue");
                if (!state["canResumeThread"].toBool()) return;
                require(queue.size() == 1 && queue.first().toObject()["id"] == "submitted"
                        && queue.first().toObject()["skills"].toArray() == queuedSkills_
                        && state["steerRecovery"].toObject().isEmpty(), "queued submission was replayed or lost");
                return native("thread/resume", {{"threadId", "primary"}}, QueuedConfirmed);
            }
            if (accessPhase_ == "transfer-direct") {
                if (!state["canSteerNow"].toBool()) return;
                require(state["activeTurnId"] == "guide" && !state["queueReady"].toBool()
                        && !state["canSteer"].toBool() && queue.isEmpty(), "direct steer required a queue snapshot");
                direct("  ", queuedSkills_, false);
                direct("stale", {QJsonObject{{"name", "unavailable"}, {"path", "unlisted"}}}, false);
                stage_ = DirectEarly;
                direct("  immediate\n", queuedSkills_, true);
                require(!sessions_->Snapshot()["canSteerNow"].toBool(), "duplicate direct steer enabled");
                direct("duplicate", {}, false);
                break;
            }
            if (accessPhase_ == "transfer-review" || accessPhase_ == "transfer-receipt"
                || accessPhase_ == "transfer-direct-receipt" || accessPhase_ == "transfer-submit-receipt") {
                if (!state["queueReady"].toBool() || !state["permissionConfirmed"].toBool()
                    || find(rows, "edited", "guide").isEmpty()) return;
                if (accessPhase_ == "transfer-review") {
                    require(!find(rows, "edited", "guide").isEmpty(), "missing conflicting delivery");
                    reviewRecovery(state, "  keep exact text\n", queuedSkills_);
                } else {
                    require(!find(rows, "delivered", "guide").isEmpty()
                            && state["steerRecovery"].toObject().isEmpty(), "native receipt was not recognized");
                }
                steer("picked", false);
                direct("idle", queuedSkills_, false);
                require(invalidSteer_.isEmpty() && !pendingSteers_, "idle thread accepted a steer");
                return finish();
            }
            if (!activeQueue || queue.size() != 2) return;
            require(state["canSteer"].toBool() && state["steerRecovery"].toObject().isEmpty()
                    && find(queue, "picked")["skills"].toArray() == queuedSkills_, "native queue not reconciled");
            if (accessPhase_ == "transfer-changed") {
                stage_ = TransferChanged;
                steer("picked", false);
            } else if (accessPhase_ == "transfer-accepted" || accessPhase_ == "transfer-ended") {
                stage_ = TransferAccepted;
                steer("picked", true);
            } else {
                stage_ = TransferLost;
                steer("picked", false, {{"text", "  keep exact text\n"}, {"skills", queuedSkills_}});
            }
            break;
        }
        case DirectEarly:
            if (!activeQueue) return;
            require(state["canSteerNow"].toBool() && !state["steerConfirming"].toBool()
                    && !find(rows, "direct-0", "guide").isEmpty() && queue.isEmpty() && receipt == 0
                    && state["steerRecovery"].toObject().isEmpty(), "early userMessage lost its direct receipt");
            stage_ = DirectRejected;
            direct("decline", {}, false);
            break;
        case DirectRejected:
            require(state["steerRecovery"].toObject()["reason"].toString().contains(QStringLiteral("当前回合不接受追加输入")),
                    "direct steer lost the safe rejection category");
            direct("do not replace", {}, false);
            reviewRecovery(state, "decline", {}, "direct");
            stage_ = DirectLate;
            direct("reply first", {}, true);
            break;
        case DirectLate:
            if (find(rows, "direct-2", "guide").isEmpty()) return;
            require(sawConfirming_ && state["canSteerNow"].toBool() && !state["steerConfirming"].toBool()
                    && state["steerRecovery"].toObject().isEmpty() && queue.isEmpty() && receipt == 0,
                    "direct steer confused acceptance with delivery or a draft receipt");
            stage_ = TransferLost;
            direct("  keep exact text\n", queuedSkills_, false, true);
            break;
        case DirectReconnected:
            if (!writable) return;
            require(state["threadId"] == "primary" && !find(rows, "delivered", "guide").isEmpty()
                    && state["steerRecovery"].toObject().isEmpty() && receipt == 0 && queue.isEmpty()
                    && !sessions_->DismissSteerRecovery(directRecoveryId_), "reconnected direct steer was not resolved");
            finish();
            break;
        case TransferChanged:
        case FileReplaced:
        case MetadataChanged: {
            require(find(queue, "picked")["text"] == "revised" && queue.size() == 2
                    && state["steerRecovery"].toObject().isEmpty(), "changed queue item was withdrawn");
            const auto head = queue.first().toObject();
            const auto fingerprint = head["entryFingerprint"].toString();
            require(head["id"] == "different" && head["text"] == "same" && !head["canEdit"].toBool()
                    && fingerprint.size() == 64 && fingerprint != entryFingerprint_,
                    "unrepresentable queue payload changed without a distinct identity");
            if (stage_ != TransferChanged)
                require(!historyError_.isEmpty(), "stale reorder reached the kernel");
            if (stage_ == MetadataChanged) return finish();
            entryFingerprint_ = fingerprint;
            native("thread/queue/reorder", {{"threadId", "primary"}, {"queuedSubmissionIds",
                   QJsonArray{"picked", "different"}}}, stage_ == FileReplaced ? MetadataChanged : FileReplaced);
            break;
        }
        case TransferAccepted:
            require(state["steerConfirming"].toBool() && !state["canSteer"].toBool()
                    && state["steerRecovery"].toObject().isEmpty() && receipt == 0,
                    "in-memory acceptance exposed a duplicate steer or draft");
            if (accessPhase_ == "transfer-ended") {
                stage_ = TransferEnded;
                sessions_->Stop(state["threadId"].toString(), state["activeTurnId"].toString());
                break;
            }
            stage_ = TransferLost;
            sessions_->Refresh(); // Peer disconnects before recording any userMessage.
            break;
        case TransferEnded:
            if (state["busy"].toBool()) return;
            require(!state["steerConfirming"].toBool(), "terminal turn left steering pending");
            reviewRecovery(state, "  keep exact text\n", queuedSkills_);
            finish();
            break;
        case TransferLost: {
            if (ready) return;
            const auto recovery = state["steerRecovery"].toObject();
            const auto expected = accessPhase_ == "transfer-submit" ? "submission"
                                : accessPhase_ == "transfer-direct" ? "direct"
                                : accessPhase_ == "transfer-delete" ? "unknown" : "withdrawn";
            require(recovery["state"] == expected
                    && recovery["text"] == "  keep exact text\n" && recovery["skills"].toArray() == queuedSkills_
                    && !state["canSteer"].toBool() && !state["canSteerNow"].toBool()
                    && receipt == 0 && !writable, "disconnect discarded original steer input");
            if (accessPhase_ == "transfer-submit")
                require(recovery["id"] == directRecoveryId_, "ordinary draft recovery lost its identity");
            if (accessPhase_ == "transfer-direct") {
                require(!directRecoveryId_.isEmpty() && recovery["id"] == directRecoveryId_,
                        "uncertain callback did not identify its persisted draft");
                stage_ = DirectReconnected;
                sessions_->Reconnect();
                break;
            }
            finish();
            break;
        }
        case IsolationFailed: {
            const auto issue = state["recoveryIssue"].toObject();
            require(!historyError_.isEmpty() && !writable && issue["canIsolate"].toBool(),
                    "isolation without queue review succeeded");
            historyError_.clear();
            if (accessPhase_ == "access-unreadable") return finish();
            native("isolateRecovery", {{"threadId", "primary"}, {"token", issue["token"]},
                {"historyChecked", true}, {"queueChecked", true}}, Isolated);
            break;
        }
        case Isolated:
            require(writable && state["recoveryIssue"].toObject().isEmpty()
                && state["steerRecovery"].toObject().isEmpty() && receipt == 0, "isolation did not unlock or sent a message");
            return finish();
        case ChangeWhileDetached: {
            if (!writable || state["threadId"] != "secondary") return;
            const auto title = find(threads, "secondary")["title"].toString();
            if (accessPhase_ == "access-release-restrict") {
                if (title != "restrict") return;
                sessions_->SelectThread("primary");
                require(!sessions_->Snapshot()["canSend"].toBool(), "input enabled before detached authority check");
                stage_ = Resubscribed;
                break;
            }
            if (title != "change-model") return;
            auto models = settings_->ModelSettings();
            models.profiles[0].model = "replacement";
            saveModels(models, [this] { stage_ = ReopenNewModel; });
            break;
        }
        case ReopenNewModel:
            if (!writable) return;
            sessions_->SelectThread("primary");
            require(!sessions_->Snapshot()["canSend"].toBool(), "detached input enabled before resubscription");
            stage_ = VerifyNewModel;
            break;
        case VerifyNewModel: {
            if (!writable) return;
            require(state["threadId"] == "primary" && state["permission"] == "read-only"
                    && state["permissionConfirmed"].toBool() && receipt == 0, "detached model switch reused authority");
            auto models = settings_->ModelSettings();
            models.profiles[0].model = "fixture-model";
            saveModels(models, [this] { stage_ = RestoreModel; });
            break;
        }
        case RestoreModel:
            if (!writable) return;
            require(state["threadId"] == "primary" && state["permission"] == "read-only", "model restore changed authority");
            return finish();
        case BusyDeparture:
            if (!activeQueue || state["activeTurnId"]!="busy" || rows.isEmpty()) return;
            require(state["steerRecovery"].toObject().isEmpty(),"busy departure still owns input");
            stage_=ReleasedIdle;
            return sessions_->SelectThread("secondary");
        case ReleasedIdle:
            if (!writable || find(threads,"secondary")["title"]!="released-idle") return;
            require(state["threadId"]=="secondary" && primary["status"]!="active","unsafe idle release");
            return finish();
        case ChildrenHeld:
            if (!writable || primary["title"] != "child-held") return;
            sessions_->SelectThread("primary");
            stage_ = TerminalHeld;
            break;
        case TerminalHeld:
            if (!writable || find(threads, "secondary")["title"] != "terminal-held") return;
            sessions_->SelectThread("secondary");
            stage_ = Unsubscribing;
            break;
        case Unsubscribing:
            if (!writable || primary["title"] != "unsubscribing") return;
            sessions_->SelectThread("primary");
            require(!sessions_->Snapshot()["canSend"].toBool(), "reused subscription while pending release");
            stage_ = Resubscribed;
            break;
        case Resubscribed:
            if (!writable) return;
            require(state["threadId"] == "primary" && state["permission"] == "read-only"
                    && state["permissionConfirmed"].toBool() && receipt == 0,
                    "unsubscribe race lost selection or changed permissions");
            return finish();
        case CustomConfirmed:
            if (!writable) return;
            require(state["permission"] == "profile:sample" && state["effectiveSandbox"].toObject()["type"] == "readOnly"
                    && state["effectiveSandbox"].toObject()["networkAccess"] == QJsonValue(true),
                    "custom permission identifier or effective network policy lost");
            return finish();
        case ReopenedRestricted:
            if (!writable || !state["canChangeSettings"].toBool()) return;
            require(state["permission"] == "read-only" && state["effectiveSandbox"].toObject()["type"] == "readOnly"
                    && state["effectiveSandbox"].toObject()["networkAccess"] == QJsonValue(false)
                    && state["threadId"] == "primary" && receipt == 0, "unverified read-only re-entry after revocation");
            return finish();
        case AccessReady:
            if (accessPhase_ == "access-custom-deleted" || accessPhase_ == "access-custom-disabled"
                || accessPhase_ == "access-custom-error") {
                require(!state["canSend"].toBool() && !state["canChangeSettings"].toBool(),
                        "unconfirmed catalog enabled actions");
                if (state["error"].toString().isEmpty() || state["permissionPending"].toBool()
                    || state["threadId"] != "primary" || !state["queueReady"].toBool()) return;
                require(!state["permissionConfirmed"].toBool(), "unconfirmed named permission treated as effective");
                if (accessPhase_ == "access-custom-error") return finish();
                stage_ = ReopenedRestricted;
                sessions_->SelectThread("primary"); // Explicit re-entry, not a retry by the session.
                break;
            }
            if (accessPhase_ == "access-custom-changed") {
                require(!state["canSend"].toBool(), "silently accepted changed scope of a named profile");
                if (state["error"].toString().isEmpty() || state["permissionPending"].toBool()) return;
                require(!state["permissionConfirmed"].toBool(), "mismatched custom grant");
                return finish();
            }
            if (accessPhase_ == "access-custom-cold") {
                stage_ = CustomConfirmed;
                break;
            }
            if (accessPhase_ == "access-damaged" || accessPhase_ == "access-unreadable") {
                if (!state["permissionConfirmed"].toBool() || !state["queueReady"].toBool()) return;
                require(!state["canSend"].toBool() && !state["error"].toString().isEmpty()
                        && state["steerRecovery"].toObject().isEmpty(), "broken input record allowed submission");
                const auto issue = state["recoveryIssue"].toObject();
                if (!issue["canIsolate"].toBool()) return;
                require(issue["kind"] == "damaged" && !issue["token"].toString().isEmpty(), "missing damage receipt");
                sessions_->Send("must not overwrite");
                native("isolateRecovery", {{"threadId", "primary"}, {"token", issue["token"]},
                    {"historyChecked", true}, {"queueChecked", false}}, IsolationFailed);
                break;
            }
            if (accessPhase_ == "access-stop-unverified") {
                if (!state["canRemoveQueued"].toBool()) return;
                require(!state["canStartQueued"].toBool() && !writable && queue.size() == 1,
                        "unverified interrupted history allowed dispatch");
                return finish();
            }
            if (!writable) return;
            if (accessPhase_ == "access-release-busy") {
                if (!state["canRemoveProject"].toBool()) return;
                require(state["threadId"]=="primary","busy release target");
                stage_=BusyDeparture;
                return sessions_->Send("busy");
            }
            if (accessPhase_ == "access-release" || accessPhase_ == "access-release-model"
                || accessPhase_ == "access-release-restrict") {
                if (!state["canRemoveProject"].toBool()) return;
                require(state["threadId"] == "primary", "wrong initial subscription");
                sessions_->SelectThread("secondary");
                stage_ = accessPhase_ == "access-release" ? ChildrenHeld : ChangeWhileDetached;
                break;
            }
            if (accessPhase_ == "access-custom") {
                require(state["permission"] == "read-only", "unexpected authority before explicit custom profile");
                sessions_->SetPermission("profile:sample");
                stage_ = CustomConfirmed;
                break;
            }
            if (accessPhase_ == "access-stop") {
                require(!find(threads, "elsewhere").isEmpty() && !state["canRemoveProject"].toBool()
                        && state["error"].toString().isEmpty(), "damage in another thread was ignored or leaked");
                sendInput("input-halt");
                stage_ = StopActive;
                break;
            }
            if (accessPhase_ == "access-stop-resume") {
                require(state["permission"] == "danger-full-access" && state["canStartQueued"].toBool()
                        && queue.size() == 1 && queue.first().toObject()["id"] == "held-native" && receipt == 0,
                        "stopped queue was lost, dispatched or changed authority on cold open");
                sessions_->StartQueued("primary", "held-native", "stale");
                require(sessions_->Snapshot()["canStartQueued"].toBool(), "stale head fingerprint accepted");
                sessions_->StartQueued("primary", "held-native", queue.first().toObject()["entryFingerprint"].toString());
                stage_ = StartedCold;
                break;
            }
            require(state["threadId"] == "primary" && state["profileId"] == "chosen",
                    "permission test did not restore the same thread");
            if (accessPhase_ == "access-downgrade") {
                require(state["permission"] == "danger-full-access", "grant unavailable before explicit withdrawal");
                sessions_->SetPermission("read-only");
                stage_ = ReadOnly;
            } else if (accessPhase_ == "access-cold") {
                require(sawRestoring_ && !exposedDefault_, "default permission exposed while restoring selection");
                require(state["permission"] == "danger-full-access" && state["approvalsReviewer"] == "auto_review",
                        "lost native reviewer or full access on cold startup");
                auto renamed = settings_->ModelSettings();
                renamed.profiles[0].name = "Alias only";
                saveModels(renamed, [this] {
                    require(sessions_->Snapshot()["canSend"].toBool(), "alias edit invalidated native service binding");
                    sessions_->SelectThread("primary");
                    stage_ = AccessAlias;
                });
            } else {
                require(state["permission"] == "read-only", "unverified grant enabled write access");
                if (accessPhase_ == "access-plan") {
                    require(!state["planMode"].toBool() && state["approvalsReviewer"] == "user",
                            "unconfirmed collaboration mode or reviewer");
                    sessions_->SetPlanMode(true);
                    stage_ = AccessRejected;
                    break;
                }
                if (accessPhase_ != "access-reviewer" && accessPhase_ != "access-rejected" && accessPhase_ != "access-dropped" && accessPhase_ != "access-no-event") return finish();
                sessions_->SetPermission("danger-full-access");
                require(sessions_->Snapshot()["permissionChanging"].toBool(), "missing pending permission change");
                stage_ = accessPhase_ == "access-dropped" ? AccessLost : AccessRejected;
            }
            break;
        case StopActive:
            if (!activeQueue || state["activeTurnId"] != "halt") return;
            sendInput("input-preserved");
            stage_ = StopHeld;
            break;
        case StopHeld:
            if (!activeQueue || queue.size() != 1) return;
            sessions_->Stop("primary", "halt");
            stage_ = StopEnded;
            break;
        case StopEnded:
            if (!state["canStartQueued"].toBool()) return;
            require(queue.size() == 1 && receipt == 2, "stop changed submission count");
            return finish();
        case StartedCold:
            if (!writable || !queue.isEmpty() || find(rows, "input", "preserved").isEmpty()) return;
            require(receipt == 0 && !state["canStartQueued"].toBool(), "explicit start resubmitted input");
            return finish();
        case AccessAlias:
            if (!writable) return;
            require(state["permission"] == "danger-full-access", "alias edit lost authorization on hot resume");
            sendInput("input-cold");
            stage_ = AccessTurn;
            break;
        case AccessTurn: {
            if (!writable || receipt != 1 || find(rows, "input", "cold").isEmpty()) return;
            auto changed = settings_->ModelSettings();
            changed.profiles[0].model = "replacement";
            saveModels(changed, [this] {
                require(!sessions_->Snapshot()["canSend"].toBool(), "model switch reused a previous grant");
                stage_ = ReadOnly;
            });
            break;
        }
        case AccessLost:
            if (ready) return;
            require(!state["permissionChanging"].toBool() && !state["permissionConfirmed"].toBool()
                    && !writable, "disconnect retained permission or locked navigation");
            finish();
            break;
        case AccessRejected:
            require(!writable && !state["permissionConfirmed"].toBool()
                    && state["permission"] != "danger-full-access", "event granted a rejected setting");
            if (state["permissionPending"].toBool() || state["error"].toString().isEmpty()) return;
            require(!state["permissionChanging"].toBool(), "failed setting left navigation locked");
            if (accessPhase_ == "access-reviewer")
                require(state["approvalsReviewer"].toString().isEmpty(), "unknown reviewer presented as user");
            if (accessPhase_ == "access-plan") require(!state["planMode"].toBool(), "wrong plan accepted");
            finish();
            break;
        case AccessWindow:
            require(!writable && !state["permissionConfirmed"].toBool(), "window edit reused a stale connection");
            if (state["permissionPending"].toBool() || state["error"].toString().isEmpty()) return;
            saveModels(profiles(), [this] {
                finish();
            });
            break;
        case Setup:
            if (!projects_->ProjectsReady()) return;
            require(projects_->ProjectError().isEmpty() && projects_->Projects().isEmpty(), "initial native projects");
            saveModels(profiles(), [this] {
                openProject("unrelated", OpenOther);
            });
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
            require(!state["permissionPending"].toBool(), "empty project blocked creation on permission restore");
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
            sendInput("input-t1", QJsonArray{QJsonObject{{"name", skill["name"]}, {"path", skill["path"]}}});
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
        case Away: {
            // SelectProject publishes the active ID before the queued session
            // refresh. The previous project also has a nonempty skills list.
            require(projects_->ActiveProjectId() == otherProject_ && !writable, "project switch allowed sending");
            if (state["projectId"] == firstProject_) return;
            require(state["projectId"] == otherProject_ && state["threadId"].toString().isEmpty()
                    && threads.isEmpty() && rows.isEmpty() && pending.isEmpty() && !writable,
                    stage_ == ApprovalAway ? "pending conversation leaked into another project" : "old project selection leaked");
            if (markers.isEmpty()) return;
            require(markers.size() == 1 && marker == "fixture"
                    && QDir::fromNativeSeparators(markers.first().toObject()["path"].toString())
                        == root_.filePath("unrelated/SKILL.md"), "stale project skills after switch");
            require(projects_->SelectProject(firstProject_, error), qPrintable(error));
            require(!sessions_->Snapshot()["canRemoveProject"].toBool(true), "unverified project removable on return");
            stage_ = stage_ == ApprovalAway ? ApprovalBack : HotRefused;
            break;
        }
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
            direct("forbidden", {}, false);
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
            saveModels(changed, [this] {
                require(sessions_->Snapshot()["canSend"].toBool() && !sessions_->Snapshot()["canSteer"].toBool(true),
                        "unrelated settings disabled an idle thread or enabled steering");
                sessions_->SetPermission("workspace-write");
                stage_ = Plan;
            });
            break;
        }
        case Plan:
            if (!writable || state["permission"] != "workspace-write") return;
            sessions_->SetPlanMode(true);
            stage_ = SendPlan;
            break;
        case SendPlan:
            if (!writable || !state["planMode"].toBool()) return;
            require(receipt == 1, "first native queue callback missing or duplicated");
            beforePlanInput_ = receipt;
            sendInput("input-t2");
            stage_ = Running;
            break;
        case Running:
            if (!state["busy"].toBool() || !activeQueue) return;
            require(receipt == beforePlanInput_ + 1, "automatic submission not acknowledged once");
            require(!writable && state["planMode"].toBool() && queue.isEmpty(), "active plan lost state");
            history("archive", "primary", ActiveRefused);
            break;
        case ActiveRefused:
            require(!historyError_.isEmpty() && activeQueue, "active turn allowed archiving");
            historyError_.clear();
            sessions_->Send("invalid", QJsonArray{QJsonObject{{"name", "fixture"}, {"path", "not-listed"}}});
            require(!sessions_->Snapshot()["error"].toString().isEmpty(), "queue accepted an unlisted skill");
            sendInput("later");
            stage_ = Queued;
            break;
        case Queued: {
            if (queue.isEmpty() || !activeQueue) return;
            require(state["waitingOnUserInput"].toBool() && state["waitingOnApproval"].toBool()
                && state["authRecovery"].toBool() && state["strictReview"].toBool() && state["autoReview"].toBool()
                && primary["autoReview"].toBool() && !find(threads, "worker")["authRecovery"].toBool()
                && find(pending, "optional-answer")["isBlocking"] == QJsonValue(false)
                && !QJsonDocument(state).toJson().contains("PRIVATE-FIXTURE-"),
                "review, authentication scope, blocking state or redaction lost");
            sessions_->Respond("optional-answer", {{"answers", QJsonObject{}}});
            const auto reroute = state["modelReroute"].toObject();
            require(reroute["threadId"] == "primary" && reroute["turnId"] == "t2"
                    && reroute["fromModel"] == "fixture-model" && reroute["toModel"] == "alternate"
                    && reroute["reason"] == "highRiskCyberActivity" && state["profileId"] == "chosen",
                    "missing or stale native model reroute");
            require(find(primary["activities"].toArray(), "plan:1")["detail"] == "repeatable step",
                    "previous completed plan overrode a new in-progress snapshot");
            require(receipt == beforePlanInput_ + 2 && state["canRemoveQueued"].toBool(),
                    "queue receipt or removal permission missing");
            require(queue.size() == 1 && queue.first().toObject()["id"] == "native-queued"
                    && queue.first().toObject()["text"] == "later" && queue.first().toObject()["canSteer"].toBool()
                    && state["busy"].toBool() && state["canSteer"].toBool(),
                    "queue is not the authoritative native listing");
            require(markers.size() == 1 && marker == "fixture", "missing queue skill");
            queuedSkills_ = QJsonArray{QJsonObject{{"name", marker}, {"path", markers.first().toObject()["path"]}}};
            sendInput("adjust-t2", queuedSkills_);
            stage_ = Multiple;
            break;
        }
        case Multiple: {
            if (!activeQueue || queue.size() < 2) return;
            const auto selected = queue[1].toObject();
            require(!state["waitingOnUserInput"].toBool() && !state["waitingOnApproval"].toBool()
                && !state["authRecovery"].toBool() && !state["autoReview"].toBool() && state["strictReview"].toBool(),
                "review completion did not release the right state");
            require(receipt == beforePlanInput_ + 3 && queue.size() == 6 && selected["id"] == "chosen"
                    && selected["text"] == "adjust-t2" && selected["skills"].toArray() == queuedSkills_
                    && selected["canSteer"].toBool() && !find(queue, "attachment")["canSteer"].toBool(true),
                    "skill queue, unsupported input or client receipt changed");
            require(state["canReorderQueued"].toBool() && selected["canEdit"].toBool()
                    && !find(queue, "attachment")["canEdit"].toBool(true), "lossy queue edit enabled");
            const auto reject = [this](const QString& action, QJsonObject input) {
                bool refused = false;
                if (!input.contains("queueFingerprint"))
                    input["queueFingerprint"] = sessions_->Snapshot()["queueFingerprint"];
                sessions_->NativeAction(action, input, [&](QJsonObject, QString reason) { refused = !reason.isEmpty(); });
                require(refused, "invalid native queue change reached the adapter");
            };
            require(!state["queueFingerprint"].toString().isEmpty(), "missing native queue fingerprint");
            reject("thread/queue/update", {{"threadId", "primary"}, {"queueFingerprint", "stale"},
                    {"queuedSubmissionId", "chosen"}, {"text", "stale edit"}});
            sessions_->RemoveQueued("primary", "chosen", "stale");
            require(sessions_->Snapshot()["canReorderQueued"].toBool(), "stale remove reached kernel");
            reject("thread/queue/update", {{"threadId", "worker"}, {"queuedSubmissionId", "chosen"}, {"text", "foreign"}});
            reject("thread/queue/update", {{"threadId", "primary"}, {"queuedSubmissionId", "attachment"}, {"text", "lost"}});
            reject("thread/queue/reorder", {{"threadId", "primary"}, {"queuedSubmissionIds",
                QJsonArray{"chosen", "chosen", "gone", "reject", "uncertain", "attachment"}}});
            native("thread/queue/update", {{"threadId", "primary"}, {"queuedSubmissionId", "chosen"},
                                           {"text", "  amended  "}}, Edited);
            break;
        }
        case Edited:
            if (!activeQueue) return;
            require(queue.size() == 6 && queue[1].toObject()["text"] == "  amended  "
                    && queue[1].toObject()["skills"].toArray() == queuedSkills_, "edited entry lost skills");
            native("thread/queue/reorder", {{"threadId", "primary"}, {"queuedSubmissionIds",
                QJsonArray{"chosen", "native-queued", "gone", "reject", "uncertain", "attachment"}}}, Moved);
            break;
        case Moved:
            if (!activeQueue) return;
            require(queue.size() == 6 && queue[0].toObject()["id"] == "chosen"
                    && queue[0].toObject()["text"] == "  amended  "
                    && queue[0].toObject()["skills"].toArray() == queuedSkills_
                    && queue[1].toObject()["id"] == "native-queued", "reorder lost the native entry");
            native("thread/queue/update", {{"threadId", "primary"}, {"queuedSubmissionId", "chosen"},
                                           {"text", "adjust-t2"}}, RestoredEdit);
            break;
        case RestoredEdit: {
            if (!activeQueue) return;
            require(receipt == beforePlanInput_ + 3 && queue.size() == 6 && queue.first().toObject()["id"] == "chosen"
                    && queue.first().toObject()["text"] == "adjust-t2"
                    && queue.first().toObject()["skills"].toArray() == queuedSkills_,
                    "queue mutation resubmitted input or changed its native identity");
            steer("chosen", true);
            steer("chosen", false); // Double click cannot transfer the same entry twice.
            stage_ = Steered;
            break;
        }
        case Steered:
            if (find(rows, "steered", "t2").isEmpty() || !activeQueue) return;
            require(sawConfirming_ && !state["steerConfirming"].toBool() && state["steerRecovery"].toObject().isEmpty(),
                    "live native userMessage did not confirm delivery");
            require(receipt == beforePlanInput_ + 3 && queue.size() == 5 && find(queue, "chosen").isEmpty()
                    && queue.first().toObject()["id"] == "native-queued", "steer consumed a draft or the wrong row");
            require(find(rows, "steered", "t2")["text"] == "adjust-t2\n$fixture" && state["busy"].toBool(),
                    "text and skill did not reach the original native turn");
            steer("gone", false);
            stage_ = AlreadyGone;
            break;
        case AlreadyGone:
            if (!activeQueue || !find(queue, "gone").isEmpty()) return;
            require(queue.size() == 4 && receipt == beforePlanInput_ + 3, "failed delete changed input");
            steer("reject", false, {{"text", "recover me"}, {"skills", queuedSkills_}});
            stage_ = SteerRejected;
            break;
        case SteerRejected:
            if (!state["queueReady"].toBool() || !find(queue, "reject").isEmpty()) return;
            require(queue.size() == 3 && receipt == beforePlanInput_ + 3, "rejected steer was resubmitted");
            require(state["steerRecovery"].toObject()["reason"].toString().contains(QStringLiteral("当前回合不接受追加输入")),
                    "lost the safe native rejection category");
            reviewRecovery(state, "recover me", queuedSkills_);
            steer("uncertain", false, {{"text", "check before sending"}, {"skills", QJsonArray{}}});
            stage_ = Unconfirmed;
            break;
        case Unconfirmed:
            if (!state["queueReady"].toBool() || !find(queue, "uncertain").isEmpty()) return;
            require(queue.size() == 2 && receipt == beforePlanInput_ + 3, "wrong turn acknowledged an input");
            reviewRecovery(state, "check before sending", {});
            steer("attachment", false);
            stage_ = AttachmentRefused;
            break;
        case AttachmentRefused:
            require(state["canRemoveQueued"].toBool() && !find(queue, "attachment").isEmpty(),
                    "unrepresentable input was deleted or cannot be withdrawn");
            sessions_->RemoveQueued(state["threadId"].toString(), "attachment", find(queue, "attachment")["entryFingerprint"].toString());
            stage_ = AttachmentRemoved;
            break;
        case AttachmentRemoved:
            if (!state["canRemoveQueued"].toBool() || queue.size() != 1) return;
            require(queue.first().toObject()["id"] == "native-queued", "withdrawal lost the original queue head");
            sessions_->RemoveQueued(state["threadId"].toString(), queue.first().toObject()["id"].toString(), find(queue, queue.first().toObject()["id"].toString())["entryFingerprint"].toString());
            stage_ = Removed;
            break;
        case Removed:
            if (!queue.isEmpty() || !activeQueue) return;
            require(receipt == beforePlanInput_ + 3, "withdrawal counted as input");
            require(state["busy"].toBool(), "queue deletion interrupted active turn");
            sessions_->Stop("worker", "t2");
            sessions_->Stop("primary", "t1");
            require(!sessions_->Snapshot()["error"].toString().isEmpty(), "stale interruption accepted");
            sessions_->Stop(state["threadId"].toString(), state["activeTurnId"].toString());
            stage_ = Stopped;
            break;
        case Stopped: {
            if (!writable) return;
            require(rows.last().toObject()["role"] == "system" && rows.last().toObject()["turnId"] == "t2"
                    && rows.last().toObject()["text"] == QStringLiteral("原生回合已中断"),
                    "interrupt did not follow native terminal state");
            sendInput("input-continued");
            stage_ = HeldAfterStop;
            break;
        }
        case HeldAfterStop:
            if (!state["canStartQueued"].toBool()) return;
            require(queue.size() == 1 && queue.first().toObject()["id"] == "stopped-head"
                    && receipt == beforePlanInput_ + 4 && writable && !state["canChangeSettings"].toBool(),
                    "interrupted queue auto-started or allowed a permission change");
            sessions_->SetPermission("danger-full-access");
            sessions_->StartQueued("worker", "stopped-head", queue.first().toObject()["entryFingerprint"].toString());
            sessions_->StartQueued("primary", "stale", queue.first().toObject()["entryFingerprint"].toString());
            require(sessions_->Snapshot()["canStartQueued"].toBool(), "stale target consumed the head");
            sessions_->StartQueued("primary", "stopped-head", queue.first().toObject()["entryFingerprint"].toString());
            sessions_->StartQueued("primary", "stopped-head", queue.first().toObject()["entryFingerprint"].toString());
            stage_ = Continued;
            break;
        case Continued:
            if (!writable || !queue.isEmpty() || find(rows, "input", "continued").isEmpty()) return;
            require(!state["strictReview"].toBool(), "strict review leaked into next turn");
            require(!state["canStartQueued"].toBool() && receipt == beforePlanInput_ + 4,
                    "starting a queued submission counted another input");
            sessions_->SetPlanMode(false);
            stage_ = LeavePlan;
            break;
        case LeavePlan:
            if (!writable || state["planMode"].toBool(true)) return;
            require(state["modelReroute"].toObject().isEmpty(), "reroute leaked into another turn");
            require(state["approvalsReviewer"] == "auto_review" && state["permission"] == "workspace-write",
                    "on-request native reviewer lost or changed access");
            sessions_->SetPermission("danger-full-access");
            require(sessions_->Snapshot()["permissionChanging"].toBool(), "grant did not guard navigation");
            sessions_->SelectThread("worker");
            require(sessions_->Snapshot()["threadId"] == "primary", "switch discarded pending permission");
            stage_ = FullAccess;
            break;
        case FullAccess:
            if (!writable || state["permission"] != "danger-full-access") return;
            require(state["approvalsReviewer"] == "auto_review", "never policy lost native reviewer");
            sendInput("input-t3");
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
                    && state["permission"] == (cold_ ? "read-only" : "danger-full-access")
                    && pending.isEmpty(), "wrong selection on restore");
            require(find(threads, "worker")["isSubAgent"].toBool()
                    && find(threads, "worker")["parentThreadId"] == "primary", "saved spawn lineage");
            require(rows.size() == 2 && rows.last().toObject()["text"].toString().contains("HTTP 401")
                    && rows.last().toObject()["role"] == "error" && state["hasMore"].toBool(), "latest native page");
            sessions_->More();
            stage_ = Earlier;
            break;
        case Earlier:
            if (rows.size() < 11) return;
            require(rows.size() == 11 && !state["hasMore"].toBool() && !state["busy"].toBool(), "pagination");
            if (const auto tool = find(rows, "tool", "t1"); tool["outputDeferred"].toBool()) {
                require(!tool["text"].toString().contains("native result"), "deferred output already present");
                if (!tool["outputLoading"].toBool()) {
                    sessions_->ReadOutput("t1", "tool");
                    sessions_->ReadOutput("t1", "tool");
                }
                return;
            }
            verifyFirst(rows);
            require(rows[5].toObject()["text"] == "input-t2" && rows[6].toObject()["text"] == "adjust-t2\n$fixture"
                    && rows[6].toObject()["turnId"] == "t2" && rows[7].toObject()["role"] == "system"
                    && rows[8].toObject()["text"] == "input-continued" && rows[8].toObject()["turnId"] == "continued"
                    && rows[9].toObject()["text"] == "input-t3" && rows[10].toObject()["role"] == "error"
                    && rows[10].toObject()["text"].toString().contains("HTTP 401"),
                    "turn order or repeated item IDs across turns");
            if (!cold_) return finish();
            if (!checkedReadOnlyReconnect_) {
                checkedReadOnlyReconnect_ = true;
                stage_ = Restored;
                sessions_->Reconnect();
                return;
            } else {
                auto changed = settings_->ModelSettings();
                changed.profiles[0].apiKey = "fixture-new-key";
                saveModels(changed, [this] {
                    sessions_->Send("old credential");
                    const auto stale = sessions_->Snapshot();
                    require(!stale["canSend"].toBool() && !stale["error"].toString().isEmpty(), "stale provider");
                    finish();
                });
            }
            break;
        case ReadOnly: {
            if (!writable || state["permission"] != "read-only") return;
            require(!state["canSteer"].toBool(true) && queue.isEmpty(), "stale action on idle restored thread");
            if (accessPhase_ == "access-downgrade") return finish();
            auto changed = settings_->ModelSettings();
            changed.profiles[0].contextWindow = 32768;
            saveModels(changed, [this] {
                require(!sessions_->Snapshot()["canSend"].toBool(), "window change did not invalidate service stamp");
                sessions_->SelectThread("primary");
                stage_ = AccessWindow;
            });
            break;
        }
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
            history("archive", "spare", ActiveGoalRefused);
            break;
        case ActiveGoalRefused:
            require(!historyError_.isEmpty() && !find(threads, "spare").isEmpty()
                    && state["threadId"] == "source", "archived a cold root with an active goal");
            historyError_.clear();
            stage_ = UnknownGoalRefused;
            return sessions_->DeleteThread("spare");
        case UnknownGoalRefused:
            if (state["error"].toString().isEmpty() || find(threads, "spare")["operationPending"].toBool()) return;
            require(!find(threads, "spare").isEmpty() && state["threadId"] == "source",
                    "deleted a root with an unknown goal");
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
            sessions_->RemoveQueued(state["threadId"].toString(), "leftover", find(queue, "leftover")["entryFingerprint"].toString());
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
            sessions_->SelectThread("draft-b");
            require(sessions_->Snapshot()["threadId"] == "draft-a" && sessions_->Snapshot()["permissionChanging"].toBool(),
                    "event-first grant lost its thread");
            stage_ = Elevated;
            break;
        case Elevated:
            if (!writable || state["permission"] != "danger-full-access") return;
            sendInput("input-active");
            stage_ = ActiveFull;
            break;
        case ActiveFull:
            if (!activeQueue) return;
            require(receipt == 1 && state["busy"].toBool(), "active turn receipt missing");
            sendInput("after interrupt");
            stage_ = HeldQueue;
            break;
        case HeldQueue:
            if (!activeQueue || queue.isEmpty()) return;
            require(receipt == 2 && !find(queue, "held").isEmpty(), "queue submission not confirmed");
            direct("before switch", {}, true);
            sessions_->Stop(state["threadId"].toString(), state["activeTurnId"].toString());
            stage_ = InterruptedFull;
            break;
        case InterruptedFull:
            if (state["busy"].toBool()) return;
            require(!find(queue, "held").isEmpty() && pendingSteers_ == 1 && receipt == 2
                    && !find(rows, "direct-live", "active").isEmpty(), "interruption lost queued or immediate input");
            sessions_->SelectThread("draft-b");
            stage_ = SwitchAway;
            break;
        case SwitchAway:
            if (!writable) return;
            require(state["threadId"] == "draft-b" && queue.isEmpty() && receipt == 0
                    && find(rows, "direct-live").isEmpty() && state["steerRecovery"].toObject().isEmpty(),
                    "queue or client receipt crossed threads");
            sendInput("input-race");
            stage_ = RaceActive;
            break;
        case RaceActive:
            if (!activeQueue) return;
            require(receipt == 1, "race turn receipt missing");
            sendInput("for race only");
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
            require(state["steerRecovery"].toObject()["text"] == "for race only", "race lost transfer input");
            sessions_->SelectThread("draft-a");
            stage_ = RestrictionFailed;
            break;
        case RestrictionFailed: {
            require(!writable && !activeQueue, "failed restriction enabled input");
            require(state["steerRecovery"].toObject().isEmpty(), "recovery crossed thread identities");
            if (state["error"].toString().isEmpty() || !state["canRemoveQueued"].toBool()) return;
            require(state["threadId"] == "draft-a" && state["permission"] != "danger-full-access"
                    && !find(queue, "held").isEmpty() && receipt == 2, "lost blocked native submission");
            auto rotated = settings_->ModelSettings();
            rotated.profiles[0].apiKey = "fixture-revoked";
            saveModels(rotated, [this] {
                stage_ = Withdraw;
            });
            break;
        }
        case Withdraw:
            require(!writable && state["canRemoveQueued"].toBool(), "changed credential blocked withdrawal");
            sessions_->RemoveQueued(state["threadId"].toString(), "held", find(queue, "held")["entryFingerprint"].toString());
            stage_ = Withdrawn;
            break;
        case Withdrawn:
            if (!queue.isEmpty()) return;
            require(!writable && receipt == 2, "withdrawal sent input or restored authorization");
            finish();
            break;
        case QueuedConfirmed:
            if (!writable) return;
            require(receipt == 0 && queue.size() == 1 && queue.first().toObject()["id"] == "submitted"
                    && queue.first().toObject()["skills"].toArray() == queuedSkills_
                    && state["steerRecovery"].toObject().isEmpty(), "queued submission changed on explicit resume");
            return finish();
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
