#include "ICodexAdapterModule.h"
#include "IModelSettings.h"
#include "IProjectModule.h"
#include "ISessionModule.h"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QUrl>
#include <cstdio>

namespace {
// Use only the isolated TestHost's own App Server and loopback provider.
class EngineeringView final : public AgentApp::IAgentView {
    IProjectModule* projects_ = nullptr;
    IModelSettings* settings_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    ICodexAdapterModule* adapter_ = nullptr;
    enum Stage { Project, Create, Isolation, Skills, Status, Echo, Search, Read, Workflows,
                 OtherTool, OtherResource, Confirm, Submit, InFlight, Reconnecting,
                 Answer, Finished } stage_ = Project;
    QElapsedTimer clock_;
    QJsonObject evidence_, skill_;
    QHash<QString,QJsonObject> observed_;
    QJsonArray records_, childStates_;
    QString phase_, project_, thread_, locator_;
    QString clientId_, userId_, userTurn_;
    bool planRequested_ = false;
    quint64 subscription_ = 0;
    int disconnected_ = 0, reconnected_ = 0, rejected_ = 0;
    bool waiting_ = false;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api, projects_, ProjectModule) && (settings_ = dynamic_cast<IModelSettings*>(projects_))
            && AgentGetModule(api, sessions_, SessionModule)
            && AgentGetModule(api, adapter_, CodexAdapterModule);
    }

    bool Launch(AgentApp::AgentViewApi*) override {
        clock_.start();
        phase_ = qEnvironmentVariable("AGENT_ENGINEERING_PHASE");
        if (phase_ != "first" && phase_ != "restart" && phase_ != "isolation") return false;
        subscription_ = adapter_->Subscribe([this](QString method, QJsonObject params, QJsonValue id) {
            if (stage_ == Finished) return;
            if (method == "item/started" && params["threadId"] == thread_ &&
                params["item"].toObject()["type"] == "userMessage") {
                if (!userId_.isEmpty()) return fail("duplicate native user message");
                userId_ = params["item"].toObject()["clientId"].toString();
                userTurn_ = params["turnId"].toString();
                if (userId_.isEmpty() || userTurn_.isEmpty()) return fail("missing native input identity");
            }
            if (method == "client/mcpStatus") {
                const auto thread = params["threadId"].toString();
                if (!id.isUndefined() || thread.isEmpty() || !adapter_->Ready() ||
                    params != adapter_->McpStatus(thread))
                    return fail("unexpected MCP status binding");
                observed_.insert(thread,params);
                if (phase_ == "isolation" && thread == "child") {
                    if (adapter_->McpStatus(thread_)["status"] != "ready" ||
                        (params["status"] != "ready" && params.value("tools") != QJsonArray{}) ||
                        params["message"].toString().contains("private-diagnostic"))
                        return fail("child inventory crossed a scope or exposed private details");
                    childStates_.append(params["status"]);
                }
            } else if (method == "client/disconnected") {
                if (stage_ != Reconnecting || ++disconnected_ != 1 || adapter_->Ready() ||
                    !sessions_->Snapshot()["skills"].toArray().isEmpty())
                    return fail("unexpected disconnect or retained skills");
                const auto status = adapter_->McpStatus(thread_);
                if (status["status"] != "disconnected" || status["tools"] != QJsonArray{})
                    return fail("disconnected MCP tools still advertised");
                observed_.clear();
            } else if (method == "client/ready" && stage_ == Reconnecting) {
                if (disconnected_ != 1 || ++reconnected_ != 1 || !adapter_->Ready())
                    return fail("unexpected reconnect sequence");
            }
        });
        return true;
    }

    void fail(const QString& reason) {
        qCritical() << "Native engineering stage" << int(stage_) << reason.left(250);
        stage_ = Finished;
        QCoreApplication::exit(2);
    }

    void isolation() {
        const auto child = adapter_->McpStatus("child");
        if (child["status"] != "ready") return;
        const QJsonArray expected{"starting","unregistered","starting","failed","cancelled","starting","ready"};
        if (childStates_ != expected || child != observed_.value("child") ||
            child["tools"] != observed_.value(thread_)["tools"] || child["tools"].toArray().isEmpty())
            return fail("missing, stale or shared child MCP state");
        waiting_ = true;
        // Visibility is not permission to call a child's server directly.
        adapter_->Request("mcpServer/tool/call", {{"threadId","child"},{"server","rea"},
            {"tool","guided_workflows"},{"arguments",QJsonObject{{"action","list"}}}},
            [this](QJsonObject result,QString error) {
                if (error.isEmpty() || !result.isEmpty()) return fail("child direct call accepted");
                std::puts("ENGINEERING_ISOLATION_OK");
                std::fflush(stdout);
                stage_ = Finished;
                QCoreApplication::quit();
            });
    }

    void request(const QString& method, QJsonObject params, Stage next) {
        waiting_ = true;
        adapter_->Request(method, params, [this, next, current=stage_](QJsonObject result, QString error) {
            if (stage_ == Finished) return;
            if (!waiting_ || stage_ != current) return fail("unexpected native reply");
            if (current == OtherTool || current == OtherResource) {
                if (error.isEmpty() && result["isError"] != true) return fail("unapproved access succeeded");
                // A scoped server without any resources must not implement resources/read.
                // Its published catalog and a successful request after this denial are checked too.
                if (current == OtherTool && error.contains("-32601"))
                    return fail("missing tools/call in the negative control");
                if (!result["structuredContent"].toObject().isEmpty() || !result["contents"].toArray().isEmpty())
                    return fail("denied call returned data");
                evidence_[current == OtherTool ? "deniedTool" : "deniedResource"] = true;
            } else {
                if (!error.isEmpty()) return fail(error);
                if (current == Status) {
                    evidence_["status"] = result;
                } else if (current == Echo) {
                    const auto value = QStringLiteral("echo-回环-") + phase_;
                    if (result["isError"].toBool() ||
                        !result["structuredContent"].isObject() || result["structuredContent"].toObject() != QJsonObject{{"text",value}} ||
                        !result["content"].isArray() || result["content"].toArray() != QJsonArray{QJsonObject{{"type","text"},{"text",value}}})
                        return fail("wrong independent fixture result");
                    evidence_["echo"] = value;
                } else {
                    if (result["isError"].toBool()) return fail("guidance call failed");
                    const auto data = result["structuredContent"].toObject();
                    if (data.isEmpty()) return fail("missing structured guidance");
                    if (current == Search) {
                        const auto rows = data["matches"].toArray();
                        if (rows.isEmpty()) return fail("empty guidance search");
                        locator_ = rows.first().toObject()["locator"].toString();
                        if (locator_.isEmpty()) return fail("no guide locator");
                        evidence_["search"] = data;
                    } else if (current == Read) {
                        if (data["locator"] != locator_ || data["content"].toString().trimmed().isEmpty())
                            return fail("wrong or empty guide section");
                        evidence_["section"] = QJsonObject{{"status", data["status"]}, {"source", data["source"]},
                            {"bundle_sha256", data["bundle_sha256"]}, {"heading", data["heading"]},
                            {"guide", data["guide"]}, {"length", data["content"].toString().size()}};
                    } else if (data["action"] != "list" || data["workflows"].toArray().isEmpty()) {
                        return fail("missing workflow list");
                    } else {
                        evidence_[current == Confirm ? "confirmed" : "workflows"] = data["workflows"].toArray().size();
                    }
                }
            }
            waiting_ = false;
            stage_ = next;
        });
    }

    void tool(const QString& name, const QJsonObject& arguments, Stage next) {
        request("mcpServer/tool/call", {{"threadId", thread_}, {"server", "rea"},
                {"tool", name}, {"arguments", arguments}}, next);
    }

    void reconnect(const QJsonObject& state) {
        if (!QFileInfo::exists(QDir(qEnvironmentVariable("AGENT_FIXTURE_ROOT")).filePath("in-flight"))) return;
        if (!state["busy"].toBool() || state["activeTurnId"].toString().isEmpty()) return;
        if (clientId_.isEmpty() || userId_.isEmpty()) return;
        if (userId_ != clientId_ || state["activeTurnId"] != userTurn_)
            return fail("wrong in-flight skill submission");
        evidence_["clientId"] = clientId_;
        evidence_["turn"] = state["activeTurnId"];
        records_.append(evidence_);
        stage_ = Reconnecting;
        // Leave a real RPC outstanding in this Qt tick in addition to the
        // in-flight Responses exchange. Disconnect must reject it exactly once.
        adapter_->Request("thread/read", {{"threadId", thread_}, {"includeTurns", false}},
            [this](QJsonObject result, QString error) {
                if (++rejected_ != 1 || stage_ != Reconnecting || adapter_->Ready() ||
                    !result.isEmpty() || error.isEmpty()) fail("lost or replayed pending RPC");
            });
        sessions_->Reconnect();
    }

    void finish(const QJsonObject& state) {
        if (!state["canSend"].toBool() || state["busy"].toBool() || userId_.isEmpty() || clientId_.isEmpty()) return;
        int answers = 0;
        for (const auto& row : state["messages"].toArray()) {
            const auto item = row.toObject();
            if (item["role"] == "error") return fail("skill turn failed");
            if (item["role"] != "assistant") continue;
            if (++answers != 1 || item["text"] != "skill-ok-" + phase_ || item["turnId"].toString().isEmpty())
                return fail("wrong or duplicate answer");
            evidence_["turn"] = item["turnId"];
        }
        if (answers != 1 || clientId_ != userId_ || evidence_["turn"] != userTurn_)
            return fail("missing single skill answer for the native submission");
        evidence_["clientId"] = clientId_;
        records_.append(evidence_);
        const QJsonObject result{{"records", records_}, {"disconnects", disconnected_},
                                 {"reconnects", reconnected_}, {"rejected", rejected_}};
        const auto wire = QJsonDocument(result).toJson(QJsonDocument::Compact);
        std::fprintf(stdout, "NATIVE_ENGINEERING %s\n", wire.constData());
        std::fflush(stdout);
        stage_ = Finished;
        QCoreApplication::quit();
    }

    void Update(AgentApp::AgentViewApi*) override {
        if (stage_ == Finished) return;
        if (clock_.elapsed() > 65000) return fail("native operation incomplete: " + phase_);
        if (waiting_) return;
        const auto state = sessions_->Snapshot();
        if (stage_ == Reconnecting) {
            if (!reconnected_) return;
            if (rejected_ != 1) return fail("pending RPC was not rejected");
            phase_ = "reconnected";
            evidence_ = {};
            skill_ = {};
            clientId_.clear();
            userId_.clear();
            userTurn_.clear();
            stage_ = Create;
        }
        if (!projects_->ProjectError().isEmpty()) return fail(projects_->ProjectError());
        if (!state["error"].toString().isEmpty()) return fail(state["error"].toString());
        if (!projects_->ProjectsReady() || !state["ready"].toBool()) return;
        if (stage_ == Isolation) return isolation();
        if ((state["busy"].toBool() && stage_ != InFlight && stage_ != Answer) ||
            !state["requests"].toArray().isEmpty())
            return fail("unexpected turn or approval");
        if (stage_ == Project) {
            waiting_ = true;
            const auto path = QDir(qEnvironmentVariable("AGENT_FIXTURE_ROOT")).filePath("project");
            return projects_->OpenProject(path, {}, [this](QString error) {
                if (!error.isEmpty()) return fail(error);
                project_ = projects_->ActiveProjectId();
                if (project_.isEmpty()) return fail("no native project");
                stage_ = Create;
                waiting_ = false;
            });
        }
        if (stage_ == Create) {
            AgentModelProfile profile;
            QString error;
            if (state["projectId"] != project_ || !settings_->ResolveModelProfile("fixture", profile, error)) return;
            if (!state["threadId"].toString().isEmpty() && !state["canSend"].toBool()) return;
            if (phase_ == "isolation") {
                if (adapter_->McpStatus("child")["status"] != "unknown")
                    return fail("unbound thread reported a registration");
                waiting_ = true;
                const auto path = QDir(qEnvironmentVariable("AGENT_FIXTURE_ROOT")).filePath("project");
                return adapter_->Request("thread/start", {{"_projectId",project_},{"_profileId","fixture"},
                    {"cwd",path},{"sandbox","read-only"},{"approvalPolicy","on-request"},{"approvalsReviewer","user"}},
                    [this](QJsonObject result,QString error) {
                        if (!error.isEmpty()) return fail(error);
                        thread_ = result["thread"].toObject()["id"].toString();
                        waiting_ = false;
                        stage_ = Isolation;
                    });
            }
            stage_ = Skills;
            return sessions_->NewThread(project_, "fixture", "read-only");
        }
        if (stage_ == Skills) {
            if (!state["canSend"].toBool() || state["skills"].toArray().isEmpty()) return;
            thread_ = state["threadId"].toString();
            if (thread_.isEmpty() || state["permission"] != "read-only" || !state["messages"].toArray().isEmpty())
                return fail("wrong scope or stale input");
            for (const auto& entry : state["skills"].toArray())
                if (entry.toObject()["name"] == "dotnet-engineering") skill_ = entry.toObject();
            if (skill_.isEmpty()) return fail("packaged skill missing");
            evidence_["thread"] = thread_;
            evidence_["phase"] = phase_;
            evidence_["skills"] = state["skills"];
            stage_ = Status;
        }
        if (state["threadId"] != thread_ || state["projectId"] != project_) return fail("identity changed");
        switch (stage_) {
        case Status: {
            const auto status = adapter_->McpStatus(thread_);
            if (status["status"] == "starting") return;
            if (phase_ != "restart") {
                const auto servers = status["servers"].toArray();
                if (servers.size() != 2) return fail("trusted second service not registered");
                for (const auto& row : servers)
                    if (row.toObject()["status"] == "starting") return;
            }
            for (const auto& row : status["servers"].toArray()) {
                const auto peer = row.toObject();
                qInfo() << "MCP service" << peer["name"].toString() << peer["status"].toString()
                        << peer["tools"].toArray();
            }
            qInfo() << "MCP matches listener" << (observed_.value(thread_) == status)
                    << "session" << (state["mcpStatus"].toObject() == status);
            if (status["threadId"] != thread_ || status["status"] != "ready" ||
                observed_.value(thread_) != status || state["mcpStatus"].toObject() != status)
                return fail("MCP status missing or inconsistent with selected thread");
            evidence_["mcpStatus"] = status;
            // Independently inspect the full native inventory (including resources).
            return request("mcpServerStatus/list", {{"threadId", thread_}}, phase_ == "restart" ? Search : Echo);
        }
        case Echo: return request("mcpServer/tool/call", {{"threadId",thread_},{"server","fixture"},
            {"tool","echo"},{"arguments",QJsonObject{{"text",QStringLiteral("echo-回环-")+phase_}}}}, Search);
        case Search: return tool("search_guidance", {{"query", "managed"}, {"limit", 1}}, Read);
        case Read: return tool("read_guidance_section", {{"locator", locator_}}, Workflows);
        case Workflows: return tool("guided_workflows", {{"action", "list"}}, OtherTool);
        case OtherTool: return tool("inspect_analysis_settings", {}, OtherResource);
        case OtherResource: {
            const auto path = QDir(qEnvironmentVariable("AGENT_FIXTURE_ROOT")).filePath("outside.txt");
            return request("mcpServer/resource/read", {{"threadId", thread_}, {"server", "rea"},
                           {"uri", QUrl::fromLocalFile(path).toString()}}, Confirm);
        }
        case Confirm: return tool("guided_workflows", {{"action", "list"}}, Submit);
        case Submit:
            if (phase_ == "first" && !planRequested_) {
                planRequested_ = true;
                return sessions_->SetPlanMode(true);
            }
            if (!state["canSend"].toBool() || state["planMode"].toBool() != (phase_ == "first")) return;
            stage_ = phase_ == "first" ? InFlight : Answer;
            return sessions_->Send("Check the supplied engineering guidance: " + phase_, QJsonArray{skill_},
                [this, thread=thread_](QJsonObject reply, QString error) {
                    if (thread_ != thread || !clientId_.isEmpty() || !error.isEmpty())
                        return fail("unexpected skill submission reply");
                    clientId_ = reply["clientUserMessageId"].toString();
                    if (clientId_.isEmpty()) return fail("native queue did not acknowledge skill input");
                });
        case InFlight: return reconnect(state);
        case Answer: return finish(state);
        default: return fail("unexpected stage");
        }
    }

    void Release(AgentApp::AgentViewApi*) override {
        if (subscription_) adapter_->Unsubscribe(subscription_);
    }
};
}

AgentViewInstance(EngineeringView)
