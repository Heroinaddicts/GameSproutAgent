#include "IProjectModule.h"
#include "ISessionModule.h"
#include "ICodexAdapterModule.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QDebug>
#include <QJsonArray>
#include <QJsonObject>
#include <cstdio>
#include <stdexcept>
#ifdef Q_OS_WIN
#include <QFile>
#include <QJsonDocument>
#include <QLockFile>
#include <QScopeGuard>
#include <qt_windows.h>
#endif

namespace {
class ProjectView final : public AgentApp::IAgentView {
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    ICodexAdapterModule* adapter_ = nullptr;
    QString stage_, first_, second_, originalId_, secondId_, failure_;
    QString searchCursor_;
    QJsonObject searchHit_, userHit_;
    const QString name_ = QStringLiteral("保留在列表中的工程");
    int step_ = 0, changes_ = 0;
    quint64 subscribed_ = 0;
    bool waiting_ = false;

#ifdef Q_OS_WIN
    bool staleMarkerVerified_ = true;

    void BeforeInitialize(AgentApp::AgentViewApi*) override {
        if (qEnvironmentVariable("AGENT_PROJECT_STAGE") != "fresh") return;
        const auto profile = QDir(qEnvironmentVariable("AGENTAPP_DATA_DIR"));
        if (!QDir().mkpath(profile.path())) {
            staleMarkerVerified_ = false;
            return;
        }
        // An abandoned marker can match this process's recycled PID and name.
        // A live owner is tested separately by Agent.Execution.ProfileExit.
        QLockFile previous(profile.filePath("previous.lock"));
        const auto marker = profile.filePath("client.lock");
        qint64 pid = 0;
        QString host, process;
        staleMarkerVerified_ = previous.tryLock(0) && QFile::copy(profile.filePath("previous.lock"), marker)
            && QLockFile(marker).getLockInfo(&pid, &host, &process)
            && pid == QCoreApplication::applicationPid()
            && process == QFileInfo(QCoreApplication::applicationFilePath()).completeBaseName();
    }
#endif

    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api, projects_, ProjectModule)
            && AgentGetModule(api, adapter_, CodexAdapterModule)
            && AgentGetModule(api, sessions_, SessionModule);
    }

    bool selectFirst(const QString& id, QString& error) {
#ifdef Q_OS_WIN
        // Exercise atomic snapshot replacement through the production project transaction.
        QDir profile(projects_->DataDirectory());
        const auto path = profile.filePath("project-selection.json");
        const auto read = [&] {
            QFile file(path);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
        };
        const auto files = [&] {
            return profile.entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
        };
        const auto original = read();
        const auto before = files();
        if (original.isEmpty() || projects_->ActiveProjectId() == id) return false;
        for (const bool allow : {false, true}) {
            const auto share = FILE_SHARE_READ | FILE_SHARE_WRITE | (allow ? FILE_SHARE_DELETE : 0);
            const auto held = CreateFileW(QDir::toNativeSeparators(path).toStdWString().c_str(),
                                          GENERIC_READ, share, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (held == INVALID_HANDLE_VALUE) return false;
            const auto close = qScopeGuard([&] { CloseHandle(held); });
            error.clear();
            if (!projects_->SelectProject(id, error) || projects_->ActiveProjectId() != id
                || files() != before || projects_->ProjectError().isEmpty() != allow) return false;
            if (!allow) {
                if (read() != original) return false;
                continue;
            }
            QByteArray bytes(original.size() + 1, '\0');
            DWORD count = 0;
            if (!ReadFile(held, bytes.data(), DWORD(bytes.size()), &count, nullptr)
                || bytes.left(count) != original) return false;
            if (QJsonDocument::fromJson(read()).object()["activeProject"] != id) return false;
        }
        return true;
#else
        return projects_->SelectProject(id, error);
#endif
    }

    bool Launch(AgentApp::AgentViewApi*) override {
        stage_ = qEnvironmentVariable("AGENT_PROJECT_STAGE");
        const QDir base(qEnvironmentVariable("AGENT_PROJECT_ROOT"));
        first_ = base.filePath(QStringLiteral("工程 A & B"));
        second_ = base.filePath("second");
#ifdef Q_OS_WIN
        if (!staleMarkerVerified_) return false;
#endif
        return base.isAbsolute();
    }

    static void require(bool valid, const char* step) {
        if (!valid) throw std::runtime_error(step);
    }

    IProjectModule::Completion done(bool success = true) {
        waiting_ = true;
        return [this, success, previous = step_](QString error) {
            if (!waiting_ || previous != step_) failure_ = "Repeated or stale completion";
            else if (success != error.isEmpty()) failure_ = error.isEmpty() ? QStringLiteral("Unexpected success") : error;
            waiting_ = false;
            ++step_;
        };
    }

    void finish() {
        std::fprintf(stdout, "PROJECT_OK %s\n", qPrintable(stage_));
        std::fflush(stdout);
        QCoreApplication::quit();
    }

    void searchBatches() {
        const auto state = sessions_->Snapshot();
        if (!state["canSend"].toBool() || state["threads"].toArray().size() != 65
            || !state["canRemoveProject"].toBool()) return;
        if (step_ == 5) return finish();
        const bool reject = step_ == 1 || step_ == 4;
        QJsonObject params{{"searchTerm", step_ == 1 ? "Different" : "Batch"}};
        if (step_) params["cursor"] = searchCursor_;
        sessions_->NativeAction("thread/searchOccurrences", params,
            [this, reject, next = done(!reject)](QJsonObject result, QString error) {
                if (reject || !error.isEmpty()) return next(error);
                const auto rows = result["data"].toArray();
                const auto cursor = result["nextCursor"].toString();
                const bool last = step_ == 3;
                if (cursor.isEmpty() != last || result["partial"].toBool() == last
                    || rows.size() != (step_ == 0 ? 100 : 1)
                    || rows.first().toObject()["id"] != (last ? "root-64" : "returning")
                    || rows.first().toObject()["itemId"] != (step_ == 2 ? "100" : "0")
                    || (!last && cursor == searchCursor_))
                    return next(QStringLiteral("正文续查未正确跨越原生页或第 64 个会话。"));
                if (!last) searchCursor_ = cursor;
                next({});
            });
    }

    void receipts() {
        const auto state = sessions_->Snapshot();
        if (!state["canSend"].toBool()) return;
        QJsonObject root, moving, unavailable;
        const auto threads = state["threads"].toArray();
        for (const auto& entry : threads) {
            const auto row = entry.toObject();
            if (row["id"] == "returning") root = row;
            else if (row["id"] == "moving") moving = row;
            else if (row["id"] == "unavailable") unavailable = row;
        }
        if (!root["canArchive"].toBool()) return;
        require(threads.size() == 3 && state["threadId"] == "returning" && root["canSetRead"].toBool()
                && !unavailable.isEmpty() && !unavailable["canSetRead"].toBool()
                && unavailable["readRevision"].toString().isEmpty(), "Read-state scope or availability");
        const auto revision = root["readRevision"].toString();
        if (stage_ == "receipts-cold") {
            require(revision == "f" && root["unread"].toBool() && !moving["canSetRead"].toBool(),
                    "Cold restoration must use thread/read and respect null readStates");
            require(root["canDelete"].toBool() && !state["canRemoveProject"].toBool()
                    && !moving["canDelete"].toBool(true) && !moving["canArchive"].toBool(true)
                    && !unavailable["canDelete"].toBool(true) && !unavailable["canArchive"].toBool(true),
                    "A damaged or mismatched input record lost protection or affected another conversation");
            if (step_ == 0 || step_ == 1) {
                const auto id = step_ ? QStringLiteral("moving") : QStringLiteral("unavailable");
                sessions_->DeleteThread(id);
                return sessions_->HistoryAction("archive", id,
                    [next = done(false)](QJsonObject, QString error) { next(error); });
            }
            return finish();
        }
        const auto mark = [this](QString id, QString version, QString type, bool success) {
            sessions_->NativeAction("thread/readState/update",
                {{"threadId", id}, {"operation", QJsonObject{{"type", type}}}, {"expectedRevision", version}},
                [next = done(success)](QJsonObject, QString error) { next(error); });
        };
        switch (step_) {
        case 0:
            require(revision == "a" && root["unread"].toBool() && moving["readRevision"] == "list-only"
                    && moving["unread"].toBool(), "Late metadata overwrote notification or ignored list");
            return mark("returning", "late", "read", false);
        case 1: return mark("outsider", "outside", "read", false);
        case 2: return mark("returning", "a", "read", true);
        case 3:
            require(revision == "c" && root["unread"].toBool(), "Late update overwrote newer attention");
            return mark("returning", "c", "read", false);
        case 4:
            require(revision == "d" && root["unread"].toBool(), "Conflict retried or not refreshed");
            return mark("returning", "d", "read", false);
        case 5:
            require(revision == "d2" && root["unread"].toBool(), "Incomplete conflict lacks readback");
            return mark("returning", "d2", "read", true);
        case 6:
            require(revision == "e" && !root["unread"].toBool(), "Read receipt ignored");
            return mark("returning", "e", "unread", true);
        case 7:
            require(revision == "f" && root["unread"].toBool(), "Unread receipt ignored");
            return sessions_->NativeAction("thread/searchOccurrences", {{"searchTerm", "Needle term"}, {"threadId", "outsider"}},
                [next = done(false)](QJsonObject, QString error) { next(error); });
        case 8:
            return sessions_->NativeAction("thread/searchOccurrences", {{"searchTerm", "Needle term"}},
                [this,next = done()](QJsonObject result, QString error) {
                    const auto rows = result["data"].toArray();
                    if (!result["partial"].toBool() || rows.size() != 2 || rows.first().toObject()["id"] != "returning"
                        || rows.first().toObject()["snippet"] != "Needle term 1" || rows.last().toObject()["itemId"] != "item-2"
                        || rows.last().toObject()["turnId"] != "turn-2"
                        || rows.last().toObject()["snippet"] != QStringLiteral("🧭 Needle term 2"))
                        return next(QStringLiteral("正文归属、分页或不完整标记有误。"));
                    userHit_ = rows.first().toObject();
                    searchHit_ = rows.last().toObject();
                    next(error);
                });
        case 9: {
            auto forged = searchHit_;
            forged["id"] = "outsider";
            return sessions_->NativeAction("thread/turns/list", forged,
                [next = done(false)](QJsonObject, QString error) { next(error); });
        }
        case 10:
            return sessions_->NativeAction("thread/turns/list", searchHit_,
                [next = done()](QJsonObject result, QString error) {
                    const auto range = result["snippetMatchRange"].toObject();
                    if (result["threadId"] != "returning" || result["turnId"] != "turn-2"
                        || result["itemId"] != "item-2" || result["role"] != "assistant"
                        || result["text"] != QStringLiteral("🧭 **Needle** term 2")
                        || result["snippet"] != QStringLiteral("🧭 Needle term 2") || range["start"] != 3 || range["end"] != 14)
                        return next(QStringLiteral("未能按原生游标和 UTF-16 命中范围定位。"));
                    next(error);
                });
        case 11:
            return sessions_->NativeAction("thread/turns/list", userHit_,
                [next = done()](QJsonObject result, QString error) {
                    if (result["threadId"] != "returning" || result["turnId"] != "turn-1"
                        || result["itemId"] != "item-1" || result["role"] != "user"
                        || result["text"] != "Needle\nterm 1" || result["snippet"] != "Needle term 1")
                        return next(QStringLiteral("多段输入的原生搜索命中无法定位。"));
                    next(error);
                });
        case 12:
            require(state["messages"].toArray().isEmpty(), "Jump changed the live transcript");
            return finish();
        default: throw std::runtime_error("Unexpected read-state step");
        }
    }

    void fresh() {
        QString error;
        AgentProject checked;
        const auto id = projects_->ActiveProjectId();
        const auto rows = projects_->Projects();
        switch (step_) {
        case 0:
            require(rows.isEmpty(), "Unexpected initial projects");
            return projects_->OpenProject(QFileInfo(first_).dir().filePath("plain.txt"), {}, done(false));
        case 1: return projects_->OpenProject("second", {}, done(false));
        case 2: return projects_->OpenProject(second_ + "/../second", {}, done(false));
        case 3:
            require(rows.isEmpty(), "Invalid project accepted");
            return projects_->OpenProject(first_, {}, done());
        case 4:
            require(rows.size() == 1 && projects_->CheckProjectRoot(id, checked, error)
                    && QFileInfo(checked.path) == QFileInfo(first_)
                    && checked.rootDriveIdentity.isEmpty() == !qEnvironmentVariableIsSet("AGENT_PROJECT_MAPPED"),
                    "Invalid native project binding");
            originalId_ = id;
            return projects_->OpenProject(first_, {}, done());
        case 5:
            require(rows.size() == 1 && id == originalId_, "Duplicate native project");
            return projects_->RenameProject(id, QStringLiteral("   "), done(false));
        case 6: return projects_->RenameProject("unknown", name_, done(false));
        case 7: return projects_->RenameProject(id, name_, done(false)); // Explicit RPC failure.
        case 8:
            require(rows.first().name != name_, "Rejected rename changed the project");
            subscribed_ = projects_->Subscribe([this] { ++changes_; });
            return projects_->RenameProject(id, name_, done());
        case 9:
            require(rows.first().name == name_ && changes_ == 1, "Rename notification or snapshot");
            projects_->Unsubscribe(subscribed_);
            subscribed_ = 0;
            projects_->SetNamedEmptyHints({"empty", "stale", "archived", "foreign", "child", "other", "temporary"});
            return projects_->OpenProject(second_, QStringLiteral("第二个工程"), done());
        case 10:
            require(rows.size() == 2 && id != originalId_ && changes_ == 1, "Second project or listener lifetime");
            require(selectFirst(originalId_, error) && projects_->ActiveProjectId() == originalId_,
                    "Atomic selection failed");
            return finish();
        default: throw std::runtime_error("Unexpected project operation");
        }
    }

    void reopen() {
        if (step_ == 0 || step_ == 3) {
            require(projects_->Projects().isEmpty(), "Removed project reappeared");
            if (step_ == 3) {
                const auto cleared = sessions_->Snapshot();
                require(cleared["threadId"].toString().isEmpty() && cleared["threads"].toArray().isEmpty()
                        && cleared["messages"].toArray().isEmpty() && !cleared["canSend"].toBool(),
                        "Project removal kept an old thread active");
            }
            if (stage_ == "mapped-reopen") projects_->SetNamedEmptyHints({"empty", "archived"});
            return projects_->OpenProject(first_, {}, done());
        }
        const auto state = sessions_->Snapshot();
        if (!state["error"].toString().isEmpty()) throw std::runtime_error(state["error"].toString().toStdString());
        const auto id = projects_->ActiveProjectId();
        const auto threads = state["threads"].toArray();
        if (stage_ == "mapped-reopen") {
            QString error;
            AgentProject selected;
            require(projects_->CheckProjectRoot(id, selected, error) && !selected.rootDriveIdentity.isEmpty()
                    && state["projectId"] == id && state["threadId"].toString().isEmpty()
                    && threads.isEmpty() && !state["canSend"].toBool(), "Unverified mapped-drive history restored");
        } else {
            if (!state["canSend"].toBool()) return;
            require(state["projectId"] == id && state["threadId"] == "returning" && threads.size() == 1
                    && threads.first().toObject()["id"] == "returning" && state["permission"] == "read-only"
                    && state["profileId"] == "local", "Foreign thread or changed read-only binding");
        }
        if (step_ == 1) {
            require(id != qEnvironmentVariable("AGENT_PROJECT_ID"), "Reused deleted project ID");
            originalId_ = id;
            ++step_;
            return projects_->RemoveProject(id, done());
        }
        if (step_ == 4) {
            require(id != originalId_, "Incorrect second native import");
            if (stage_ == "mapped-reopen") return finish();
            waiting_ = true;
            return sessions_->HistoryAction("archived", {}, [this](QJsonObject result, QString error) {
                const auto rows = result["data"].toArray();
                if (!error.isEmpty() || rows.size() != 1 || rows.first().toObject()["id"] != "past")
                    failure_ = QStringLiteral("The re-imported archive is missing or contains unrelated threads");
                waiting_ = false;
                ++step_;
            });
        }
        require(step_ == 5, "Unexpected archive confirmation");
        finish();
    }

    void Update(AgentApp::AgentViewApi*) override {
        if (!failure_.isEmpty()) throw std::runtime_error(failure_.toStdString());
        if (waiting_) return;
        if (stage_ == "bad-list" || stage_ == "duplicate-id") {
            if (projects_->ProjectError().isEmpty()) return;
            require(adapter_->Ready() && !projects_->ProjectsReady() && projects_->Projects().isEmpty(),
                    "Bad native page exposed a partial snapshot");
            return finish();
        }
        if (stage_ == "reconnect" && step_ == 1) {
            require(!projects_->ProjectsReady() && !adapter_->Ready(), "Lost reply was treated as success");
            ++step_;
            return adapter_->Reconnect();
        }
        if (!projects_->ProjectsReady()) return;
        const auto rows = projects_->Projects();
        const auto id = projects_->ActiveProjectId();
        QString error;
        AgentProject checked;
        if (stage_ == "fresh") return fresh();
        if (stage_ == "search-batches") return searchBatches();
        if (stage_ == "receipts" || stage_ == "receipts-cold") return receipts();
        if (stage_ == "reopen" || stage_ == "mapped-reopen") return reopen();
        if (stage_ == "history") {
            const auto state = sessions_->Snapshot();
            const auto rows = state["messages"].toArray();
            if (!state["canSend"].toBool() || rows.size() < 7) return;
            require(rows.size() == 7 && rows[2].toObject()["text"].toString().contains("visible diff"),
                    "A history item was duplicated or a file change was lost");
            const auto warning = state["skillWarning"].toString();
            require(!warning.isEmpty() && !warning.contains("private") && !warning.contains("not-displayed"),
                    "Skill error was silently lost or exposed");
            const auto past = rows[0].toObject();
            const auto tool = rows[1].toObject();
            const auto answer = rows[3].toObject();
            const auto repeated = rows[4].toObject()["text"].toString();
            if (step_ == 0) {
                if (answer["text"] == "start-middle") return; // Exact read still pending.
                require(tool["outputDeferred"].toBool() && answer["text"] == "start-middle-end",
                        "Partial output or history/live overlap is incorrect");
                require(repeated == QStringLiteral("哈哈") && rows[5].toObject()["text"] == "final wins"
                        && rows[6].toObject()["text"].toString().endsWith("tick\ntick\n"),
                        "Legitimate repeats were elided or late history replaced a final item");
                require(past["turnId"] == "past" && past["text"].toString().endsWith("early\nafter turn"),
                        "A command outliving its turn lost live output");
                ++step_;
                sessions_->ReadOutput("turn", "cmd");
                sessions_->ReadOutput("turn", "cmd");
                return;
            }
            if (tool["outputLoading"].toBool()) return;
            require(!tool["outputDeferred"].toBool() && tool["text"].toString().contains("full saved output")
                    && answer["text"] == "native complete", "Native output or final answer was not authoritative");
            require(repeated == QStringLiteral("哈哈哈") && past["text"].toString().contains("background finished"),
                    "A later repeated delta or command completion was suppressed");
            return finish();
        }
        if (stage_ == "unavailable") {
            // Six membership/queue refusals, then six goal refusals before an idle removal.
            constexpr int attempts = 13;
            if (step_ == attempts) {
                require(rows.isEmpty() && id.isEmpty(), "Offline project was not removed");
                return finish();
            }
            const auto state = sessions_->Snapshot();
            if (state["projectId"] != id || !state["rootUnavailable"].toBool() || !state["canRemoveProject"].toBool())
                return;
            require(rows.size() == 1 && id == qEnvironmentVariable("AGENT_PROJECT_ID")
                    && !projects_->CheckProjectRoot(id, checked, error) && !error.isEmpty()
                    && !state["canSend"].toBool() && state["threads"].toArray().isEmpty()
                    && state["skills"].toArray().isEmpty(), "Offline project gained execution privileges");
            projects_->SetNamedEmptyHints({"blind", "away"});
            return projects_->RemoveProject(id, done(step_ == attempts - 1));
        }
        if (stage_ == "reconnect") {
            if (!step_) return projects_->OpenProject(first_, {}, done(false));
            if (step_ == 2) {
                require(rows.size() == 1 && rows.first().id == id, "Committed project not recovered on reconnect");
                return projects_->RemoveProject(id, done());
            }
            require(rows.isEmpty(), "Reconnected project not removed");
        } else if (stage_ == "identity") {
            require(!projects_->CheckProjectRoot(id, checked, error) && !error.isEmpty(),
                    "Changed project drive identity accepted");
        } else if (stage_ == "selection" || stage_ == "unsupported") {
            require(rows.size() == 2 && !projects_->ProjectError().isEmpty()
                    && projects_->CheckProjectRoot(id, checked, error), "Unrelated valid project suppressed");
            const auto other = rows.first().id == id ? rows.last().id : rows.first().id;
            require(projects_->SelectProject(other, error) && projects_->ActiveProjectId() == other,
                    "Local preference blocked switching");
        } else if (stage_ == "restore") {
            if (!step_) {
                require(rows.size() == 2 && projects_->CheckProjectRoot(id, checked, error)
                        && checked.id == id && checked.name == name_ && QFileInfo(checked.path) == QFileInfo(first_),
                        "Native project selection or name changed");
                originalId_ = id;
                secondId_ = rows.first().id == id ? rows.last().id : rows.first().id;
                return projects_->RemoveProject(secondId_, done());
            }
            if (step_ == 1) {
                require(rows.size() == 1 && id == originalId_ && !projects_->SelectProject(secondId_, error)
                        && !projects_->CheckProjectRoot(secondId_, checked, error), "Removed project still active");
                return projects_->RemoveProject(secondId_, done(false));
            }
            if (step_ == 2) return projects_->RemoveProject(originalId_, done());
            require(rows.isEmpty() && id.isEmpty(), "Last removal retained native selection");
        } else {
            require(stage_ == "removed" && rows.isEmpty() && id.isEmpty(), "Unknown stage or stale native list");
        }
        finish();
    }

    void Release(AgentApp::AgentViewApi*) override {
        if (subscribed_) projects_->Unsubscribe(subscribed_);
    }
};
}

AgentViewInstance(ProjectView)
