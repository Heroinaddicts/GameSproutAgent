// Installed AgentAppTestHost, real modules and paired App Server. Only the
// Responses endpoint is a fixture. No service paths or grants enter this test.
#include "ICodexAdapterModule.h"
#include "IModelSettings.h"
#include "IProjectModule.h"
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSet>
#include <QDebug>
#include <QStringList>
#include <QUuid>

namespace {
using Object = QJsonObject;
using Array = QJsonArray;

class ReaNativeView final : public AgentApp::IAgentView {
    ICodexAdapterModule* adapter_ = nullptr;
    IProjectModule* projects_ = nullptr;
    IModelSettings* models_ = nullptr;
    enum Phase { Project, Catalog, Disable, Check, Create, Submit, Finish, Fork, ReadBranch,
                 SelectOther, DenyOther, SelectAgain, ReadAgain, Persist, Restore, ReadCold,
                 DenyMetadata, Done } phase_ = Project;
    QElapsedTimer clock_;
    QDir root_;
    QString project_, cwd_, thread_, fork_;
    quint64 sub_ = 0;
    bool pending_ = false, cold_ = false, finished_ = false;
    int resumed_ = 0;
    QStringList disable_;
    QSet<QString> agents_;
    void fail(const char* label) {
        if (phase_ == Done) return;
        qCritical("REA native step %d: %s", int(phase_), label);
        phase_ = Done;
        QCoreApplication::exit(2);
    }

    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api, projects_, ProjectModule) && (models_ = dynamic_cast<IModelSettings*>(projects_))
            && AgentGetModule(api, adapter_, CodexAdapterModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override {
        clock_.start();
        root_ = QDir(projects_->DataDirectory());
        if (!root_.cdUp()) return false;
        cwd_ = root_.filePath("project");
        QFile prior(root_.filePath("first-thread"));
        cold_ = prior.exists();
        if (cold_) {
            if (!prior.open(QIODevice::ReadOnly)) return false;
            thread_ = QString::fromUtf8(prior.readAll());
            if (thread_.isEmpty()) return false;
        }
        sub_ = adapter_->Subscribe([this](QString method,Object data,QJsonValue request) {
            if (phase_ == Done) return;
            if (!request.isUndefined() || method == "error" || method == "client/disconnected")
                return fail("unexpected request or error");
            if (data["threadId"] != thread_) return;
            if (method == "item/completed") {
                const auto item = data["item"].toObject();
                if (item["type"] == "dynamicToolCall") return fail("dynamic analysis call");
                if (item["type"] == "subAgentActivity" && item["kind"] == "started")
                    agents_.insert(item["agentThreadId"].toString());
            } else if (method == "turn/completed") {
                if (cold_ || finished_ || data["turn"].toObject()["status"] != "completed")
                    return fail("unexpected root completion");
                finished_ = true;
            }
        });
        return true;
    }
    void rpc(const QString& method, Object params, Phase next, std::function<bool(Object)> check, bool deny=false) {
        pending_ = true;
        adapter_->Request(method, params,[this,next,check=std::move(check),deny,current=phase_](Object data,QString error){
            if (phase_ == Done) return;
            if (phase_ != current || !pending_ || error.isEmpty() == deny || !check(data))
                return fail("invalid native reply");
            pending_ = false;
            phase_ = next;
            if (next == Done) QCoreApplication::quit();
        });
    }
    Object options() const {
        return {{"cwd",cwd_},{"_projectId",project_},{"_profileId","fixture"},{"sandbox","read-only"},
                {"approvalPolicy","on-request"},{"approvalsReviewer","user"}};
    }
    void read(const QString& id, Phase next, bool deny=false) {
        if (!deny && adapter_->McpStatus(id)["status"] != "ready") return;
        Object query{{"threadId",id},{"server","rea"},{"tool","rea_inspect"},
            {"arguments",Object{{"view","strings"},{"path","unit.txt"},{"query","ROOT_PUBLISHED"}}}};
        if (phase_ == DenyMetadata) query["_meta"] = Object{{"threadId","other"}};
        rpc("mcpServer/tool/call",query,next,[deny](Object data) {
            if (deny) return data.isEmpty();
            const auto body = data["structuredContent"].toObject();
            return !data["isError"].toBool() && body["ok"] == true && body["path"] == "unit.txt"
                && body["items"].toArray().contains(QStringLiteral("ROOT_PUBLISHED"));
        },deny);
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (phase_ == Done) return;
        if (clock_.elapsed() > 105000) return fail("test deadline");
        if (pending_ || !adapter_->Ready() || !projects_->ProjectsReady()) return;
        if (!projects_->ProjectError().isEmpty()) return fail("project error");
        switch (phase_) {
        case Project:
            pending_ = true;
            return projects_->OpenProject(cwd_,{},[this](QString error) {
                project_ = projects_->ActiveProjectId();
                if (!error.isEmpty() || project_.isEmpty()) return fail("open project");
                phase_ = Catalog;
                pending_ = false;
            });
        case Catalog:
        case Check: {
            AgentModelProfile profile;
            QString error;
            if (!models_->ResolveModelProfile("fixture",profile,error)) return;
            const bool verify = phase_ == Check || cold_;
            return rpc("skills/list",{{"cwds",Array{cwd_}},{"forceReload",true}},
                verify ? (cold_ ? Restore : Create) : Disable, [this,verify](Object reply) {
                const auto groups = reply["data"].toArray();
                if (groups.size() != 1) return false;
                QSet<QString> expected{"cpp-engineering","asset-engineering","web-engineering","dotnet-engineering"};
                for (const auto& value : groups.first().toObject()["skills"].toArray()) {
                    const auto row = value.toObject();
                    if (!expected.remove(row["name"].toString())) continue;
                    if (row["enabled"] != !verify || row["path"].toString().isEmpty()) return false;
                    if (!verify) disable_.append(row["path"].toString());
                }
                return expected.isEmpty();
            });
        }
        case Disable:
            if (disable_.isEmpty()) { phase_ = Check; return; }
            return rpc("skills/config/write",{{"path",disable_.takeFirst()},{"enabled",false}},Disable,
                [](Object reply){ return reply["effectiveEnabled"] == false; });
        case Create:
            return rpc("thread/start",options(),Submit,[this](Object data) {
                const auto root = data["thread"].toObject();
                thread_ = root["id"].toString();
                return !thread_.isEmpty() && root["projectId"] == project_ && data["sandbox"].toObject()["type"] == "readOnly";
            });
        case Submit: {
            // Do not wait for a status refresh before the first user input.
            const auto client = QUuid::createUuid().toString(QUuid::WithoutBraces);
            return rpc("thread/queue/add",{{"threadId",thread_},{"clientUserMessageId",client},
                {"input",Array{Object{{"type","text"},{"text","check-released-units"}}}}},Finish,
                [client](Object data){ return data["queuedSubmission"].toObject()["clientUserMessageId"] == client; });
        }
        case Finish:
            if (!finished_) return;
            if (agents_.size()!=2 || agents_.contains(QString()) || agents_.contains(thread_)) return fail("child identities");
            phase_ = Fork;
            return;
        case Fork: {
            auto params = options();
            params["threadId"] = thread_;
            params["excludeTurns"] = true;
            return rpc("thread/fork",params,ReadBranch,[this](Object data) {
                const auto branch = data["thread"].toObject();
                fork_ = branch["id"].toString();
                return !fork_.isEmpty() && fork_ != thread_ && branch["forkedFromId"] == thread_
                    && branch["projectId"] == project_ && data["sandbox"].toObject()["type"] == "readOnly";
            });
        }
        case ReadBranch: return read(fork_,SelectOther);
        case SelectOther:
            pending_ = true;
            return projects_->OpenProject(root_.filePath("other"),{},[this](QString error) {
                if (!error.isEmpty() || projects_->ActiveProjectId()==project_) return fail("other project");
                phase_ = DenyOther;
                pending_ = false;
            });
        case DenyOther: return read(thread_,SelectAgain,true);
        case SelectAgain: {
            QString error;
            if (!projects_->SelectProject(project_,error)) return fail("select prior project");
            phase_ = ReadAgain;
            return;
        }
        case ReadAgain: return read(thread_,Persist);
        case Persist: {
            QFile target(root_.filePath("first-thread"));
            if (!target.open(QIODevice::WriteOnly|QIODevice::NewOnly) || target.write(thread_.toUtf8())!=thread_.size())
                return fail("record thread");
            phase_ = Done;
            return QCoreApplication::quit();
        }
        case Restore: {
            auto params = options();
            params["threadId"] = thread_;
            params["excludeTurns"] = true;
            pending_ = true;
            for (int i=0; i<2; ++i)
                adapter_->Request("thread/resume",params,[this](Object data,QString error) {
                    if (!error.isEmpty() || data["thread"].toObject()["id"] != thread_ || ++resumed_>2)
                        return fail("coalesced resume");
                    if (resumed_==2) {
                        phase_ = ReadCold;
                        pending_ = false;
                    }
                });
            return;
        }
        case ReadCold: return read(thread_,DenyMetadata);
        case DenyMetadata: return read(thread_,Done,true);
        case Done: return;
        }
    }
    void Release(AgentApp::AgentViewApi*) override { adapter_->Unsubscribe(sub_); }
};
}
AgentViewInstance(ReaNativeView)
