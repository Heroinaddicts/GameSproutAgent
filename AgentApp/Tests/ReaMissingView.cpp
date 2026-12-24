// Test-only companion for the missing-runtime scenario. There must be no
// advertised MCP server in this state, so exercise the real preview API.
#include "IProjectModule.h"
#include "IToolRunModule.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QSaveFile>
#include <QThread>

namespace {
class ReaMissingView final : public AgentApp::IAgentView {
    IProjectModule* projects_ = nullptr;
    IToolRunModule* tools_ = nullptr;
    QDir root_;
    int next_ = 0;
    bool pending_ = false;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api, projects_, ProjectModule) && AgentGetModule(api, tools_, ToolRunModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override {
        root_ = QDir(projects_->DataDirectory());
        return root_.cdUp() && root_.exists("offline");
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (pending_) return;
        QFile file(root_.filePath(QStringLiteral("preview-%1.in").arg(next_)));
        if (!file.exists()) return;
        if (!file.open(QIODevice::ReadOnly)) return QCoreApplication::exit(2);
        const auto request = QJsonDocument::fromJson(file.readAll());
        if (!request.isObject() || projects_->ActiveProjectId().isEmpty()) return QCoreApplication::exit(2);
        pending_ = true;
        auto reply = [this, index=next_](const QJsonObject& result) {
            if (!pending_ || index != next_ || QThread::currentThread() != QCoreApplication::instance()->thread())
                return QCoreApplication::exit(2);
            QSaveFile output(root_.filePath(QStringLiteral("preview-%1.out").arg(index)));
            const auto bytes = QJsonDocument(result).toJson(QJsonDocument::Compact);
            if (!output.open(QIODevice::WriteOnly) || output.write(bytes) != bytes.size() || !output.commit())
                return QCoreApplication::exit(2);
            ++next_;
            pending_ = false;
        };
        if (next_ == 0) return reply(tools_->Definition());
        tools_->InspectLocal(projects_->ActiveProjectId(), request.object(), std::make_shared<std::atomic_bool>(false),
            [reply](bool ok,const QString& text) {
                const auto result = QJsonDocument::fromJson(text.toUtf8()).object();
                if (ok || result["ok"] != false) return QCoreApplication::exit(2);
                reply(result);
            });
    }
    void Release(AgentApp::AgentViewApi*) override {
        if (pending_) qFatal("preview not settled");
    }
};
}
AgentViewInstance(ReaMissingView)
