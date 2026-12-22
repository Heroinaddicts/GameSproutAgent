#include "ICodexAdapterModule.h"
#include "IModelSettings.h"
#include "IProjectModule.h"
#include "ISessionModule.h"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QUrl>
#include <cstdio>

namespace {
// Use the normal client connection, without a model turn. Only the three
// documentation operations and explicit negative controls are sent.
class EngineeringView final : public AgentApp::IAgentView {
    IProjectModule* projects_ = nullptr;
    IModelSettings* settings_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    ICodexAdapterModule* adapter_ = nullptr;
    enum Stage { Project, Create, Skills, Status, Search, Read, Workflows,
                 OtherTool, OtherResource, Confirm, Finished } stage_ = Project;
    QElapsedTimer clock_;
    QJsonObject evidence_;
    QString project_, thread_, locator_;
    bool waiting_ = false;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api, projects_, ProjectModule) && (settings_ = dynamic_cast<IModelSettings*>(projects_))
            && AgentGetModule(api, sessions_, SessionModule)
            && AgentGetModule(api, adapter_, CodexAdapterModule);
    }

    bool Launch(AgentApp::AgentViewApi*) override {
        clock_.start();
        return true;
    }

    void fail(const QString& reason) {
        qCritical() << "Native engineering stage" << int(stage_) << reason.left(250);
        stage_ = Finished;
        QCoreApplication::exit(2);
    }

    void request(const QString& method, QJsonObject params, Stage next) {
        waiting_ = true;
        adapter_->Request(method, params, [this, next, current=stage_](QJsonObject result, QString error) {
            if (stage_ == Finished) return;
            if (!waiting_ || stage_ != current) return fail("unexpected native reply");
            if (current == OtherTool || current == OtherResource) {
                if (error.isEmpty() && result["isError"] != true) return fail("unapproved access succeeded");
                if (error.contains("-32601")) return fail("unknown native method: " + error);
                if (!result["structuredContent"].toObject().isEmpty() || !result["contents"].toArray().isEmpty())
                    return fail("denied call returned data");
                evidence_[current == OtherTool ? "deniedTool" : "deniedResource"] = true;
            } else {
                if (!error.isEmpty()) return fail(error);
                if (current == Status) {
                    evidence_["status"] = result;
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
            if (current == Confirm) {
                const auto wire = QJsonDocument(evidence_).toJson(QJsonDocument::Compact);
                std::fprintf(stdout, "NATIVE_ENGINEERING %s\n", wire.constData());
                std::fflush(stdout);
                QCoreApplication::quit();
            }
        });
    }

    void tool(const QString& name, const QJsonObject& arguments, Stage next) {
        request("mcpServer/tool/call", {{"threadId", thread_}, {"server", "rea"},
                {"tool", name}, {"arguments", arguments}}, next);
    }

    void Update(AgentApp::AgentViewApi*) override {
        if (stage_ == Finished) return;
        if (clock_.elapsed() > 35000) return fail("native operation incomplete");
        if (waiting_) return;
        const auto state = sessions_->Snapshot();
        if (!projects_->ProjectError().isEmpty()) return fail(projects_->ProjectError());
        if (!state["error"].toString().isEmpty()) return fail(state["error"].toString());
        if (!projects_->ProjectsReady() || !state["ready"].toBool()) return;
        if (state["busy"].toBool() || !state["requests"].toArray().isEmpty())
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
            stage_ = Skills;
            return sessions_->NewThread(project_, "fixture", "read-only");
        }
        if (stage_ == Skills) {
            if (!state["canSend"].toBool() || state["skills"].toArray().isEmpty()) return;
            thread_ = state["threadId"].toString();
            if (thread_.isEmpty() || state["permission"] != "read-only") return fail("wrong scope");
            evidence_["skills"] = state["skills"];
            stage_ = Status;
        }
        if (state["threadId"] != thread_ || state["projectId"] != project_) return fail("identity changed");
        switch (stage_) {
        case Status: return request("mcpServerStatus/list", {{"threadId", thread_}}, Search);
        case Search: return tool("search_guidance", {{"query", "managed"}, {"limit", 1}}, Read);
        case Read: return tool("read_guidance_section", {{"locator", locator_}}, Workflows);
        case Workflows: return tool("guided_workflows", {{"action", "list"}}, OtherTool);
        case OtherTool: return tool("inspect_analysis_settings", {}, OtherResource);
        case OtherResource: {
            const auto path = QDir(qEnvironmentVariable("AGENT_FIXTURE_ROOT")).filePath("outside.txt");
            return request("mcpServer/resource/read", {{"threadId", thread_}, {"server", "rea"},
                           {"uri", QUrl::fromLocalFile(path).toString()}}, Confirm);
        }
        case Confirm: return tool("guided_workflows", {{"action", "list"}}, Finished);
        default: return fail("unexpected stage");
        }
    }

    void Release(AgentApp::AgentViewApi*) override {}
};
}

AgentViewInstance(EngineeringView)
