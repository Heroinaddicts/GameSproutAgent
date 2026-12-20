#include "AgentLauncherApi.h"
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QSaveFile>
#include <QThread>

namespace {
// Alphabetically before ProjectModule, so a simple reverse-order shutdown
// would drop the profile lock before this writer can commit its final state.
class AProfileExitWriter final : public AgentApp::IAgentModule {
    QString path_;
    bool Initialize(AgentApp::AgentModuleApi*) override { return true; }
    bool Launch(AgentApp::AgentModuleApi*) override {
        if (qEnvironmentVariableIsSet("AGENT_EXIT_WRITER"))
            path_=qEnvironmentVariable("AGENTAPP_DATA_DIR");
        return true;
    }
    void Release(AgentApp::AgentModuleApi*) override {
        if (path_.isEmpty()) return;
        const QDir root(path_);
        QSaveFile last(root.filePath("last-write"));
        if (!last.open(QIODevice::WriteOnly) || last.write("closed")!=6) return;
        QFile ready(root.filePath("releasing"));
        if (!ready.open(QIODevice::WriteOnly)) return;
        ready.close();
        QElapsedTimer timeout;
        timeout.start();
        while (!root.exists("finish")) {
            if (timeout.elapsed()>30000) return;
            QThread::msleep(10);
        }
        last.commit();
    }
};
}
AgentModuleInstance(AProfileExitWriter);
