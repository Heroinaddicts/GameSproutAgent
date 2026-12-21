#include "IModelSettings.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include "IToolRunModule.h"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QThread>

namespace {
class ReaView final : public AgentApp::IAgentView {
    IProjectModule* projects_ = nullptr;
    IModelSettings* settings_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    IToolRunModule* tools_ = nullptr;
    QDir root_;
    QString id_;
    enum Step { Project, Unknown, Outside, Cancel, Manual, Open, Send, Await, Finished } step_ = Project;
    bool pending_ = false;
    bool offline_ = false;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api, projects_, ProjectModule) && (settings_ = dynamic_cast<IModelSettings*>(projects_))
            && AgentGetModule(api, sessions_, SessionModule)
            && AgentGetModule(api, tools_, ToolRunModule);
    }

    bool Launch(AgentApp::AgentViewApi*) override {
        root_ = QDir(projects_->DataDirectory());
        if (!root_.cdUp()) return false;
        offline_ = root_.exists("offline");
        return tools_->Definition()["name"] == "rea_inspect";
    }

    void fail(const QString& reason) {
        qCritical() << "REA fixture" << int(step_) << reason;
        step_ = Finished;
        QCoreApplication::exit(2);
    }

    void preview(Step next, const QString& expected) {
        pending_ = true;
        auto cancelled = std::make_shared<std::atomic_bool>(false);
        const auto project = step_ == Unknown ? QStringLiteral("unregistered") : id_;
        const auto path = step_ == Outside ? QStringLiteral("../q/outside.bin") : QStringLiteral("Service/sample data.bin");
        const auto step = step_;
        tools_->InspectLocal(project, {{"view","exports"},{"path",path}}, cancelled,
            [this,next,step,expected](bool ok, const QString& text) {
                if (QThread::currentThread() != QCoreApplication::instance()->thread() || !pending_ || step_ != step)
                    return fail("unexpected preview completion");
                const auto document = QJsonDocument::fromJson(text.toUtf8());
                const auto result = document.object();
                if (ok != expected.isEmpty() || result.value("ok") != ok ||
                    (!ok && result.value("code") != expected) ||
                    (ok && result.value("items").toArray() != QJsonArray{"ExampleExport"}))
                    return fail(text.left(300));
                if (step == Manual) {
                    const auto bytes = document.toJson(QJsonDocument::Compact);
                    QFile file(root_.filePath("preview.json"));
                    if (!file.open(QIODevice::WriteOnly|QIODevice::NewOnly) || file.write(bytes) != bytes.size() ||
                        !file.flush()) return fail("preview missing");
                }
                pending_ = false;
                step_ = next;
            });
        // The host must honor a cancellation between scheduling and delivery.
        if (step == Cancel) cancelled->store(true);
    }

    void Update(AgentApp::AgentViewApi*) override {
        if (pending_ || step_ == Finished) return;
        if (step_ == Project) {
            if (!projects_->ProjectError().isEmpty()) return fail(projects_->ProjectError());
            if (!projects_->ProjectsReady()) return;
            pending_ = true;
            const auto path = root_.filePath("p");
            return projects_->OpenProject(path, {}, [this,path](QString error) {
                if (QThread::currentThread() != QCoreApplication::instance()->thread() || !pending_ || step_ != Project)
                    return fail("unexpected project completion");
                if (!error.isEmpty()) return fail(error);
                id_ = projects_->ActiveProjectId();
                AgentProject project;
                if (id_.isEmpty() || !projects_->CheckProjectRoot(id_, project, error) ||
                    project.id != id_ || QFileInfo(project.path) != QFileInfo(path))
                    return fail(error.isEmpty() ? QStringLiteral("project snapshot missing at completion") : error);
                pending_ = false;
                step_ = Unknown;
            });
        }
        if (step_ == Unknown) return preview(Outside,"INVALID_WORKSPACE");
        if (step_ == Outside) return preview(Cancel,"OUT_OF_SCOPE");
        if (step_ == Cancel) return preview(Manual,"CANCELLED");
        if (step_ == Manual) return preview(Open,offline_ ? QStringLiteral("REA_UNAVAILABLE") : QString{});
        // Local previews have no provider prerequisite. Wait only before thread/start.
        if (step_ == Open) {
            AgentModelProfile profile;
            QString error;
            if (!settings_->ResolveModelProfile("fixture", profile, error)) return;
            if (profile.id != "fixture") return fail("wrong model profile");
        }
        const auto view = sessions_->Snapshot();
        if (!view["error"].toString().isEmpty()) return fail(view["error"].toString());
        if (step_ == Open && view["ready"].toBool() && view["projectId"] == id_) {
            step_ = Send;
            sessions_->NewThread(id_,"fixture","read-only");
        } else if (step_ == Send && view["canSend"].toBool()) {
            step_ = Await;
            sessions_->Send("Inspect the local fixture.");
        } else if (step_ == Await && root_.exists("verified") && view["canSend"].toBool()) {
            step_ = Finished;
            QCoreApplication::quit();
        }
    }

    void Release(AgentApp::AgentViewApi*) override {}
};
}

AgentViewInstance(ReaView)
