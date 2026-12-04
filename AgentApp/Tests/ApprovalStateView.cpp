#include "IApprovalModule.h"
#include "ProjectCommand.h"
#include <QCoreApplication>
#include <QDir>
#include <QTemporaryDir>
#include <QProcess>
#include <stdexcept>

using namespace AgentApp;
namespace {
void verify(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

void verifyCommandPaths() {
    QTemporaryDir temp;
    QDir root(temp.path());
    verify(temp.isValid() && root.mkpath("project") && root.mkpath("outside"), "Cannot create fixture");
    ProjectToolCall call{"s", "th", "t", "c", QFileInfo(root.filePath("project")).canonicalFilePath(), "run_project_command", {}};
    const auto accepts = [&](QStringList argv) {
        call.arguments = {{"reason","test"}, {"command", QJsonArray::fromStringList(argv)}};
        QString reason, error;
        QStringList parsed;
        return ProjectCommand::Parse(call, parsed, reason, error);
    };
    verify(accepts({"cmake", "-S", ".", "-B", "out/build", "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Debug"}), "Fresh project configure rejected");
    verify(accepts({"cmake", "-B", "b", "-S", ".", "-A", "ARM64"}), "Reordered configure rejected");
    verify(!accepts({"cmake", "-S", ".", "-B", "../outside/b"}) &&
           !accepts({"cmake", "-S", ".", "-B", "AUX/sub"}) &&
           !accepts({"cmake", "-S", ".", "-B", "out", "-P", "arbitrary.cmake"}), "Invalid configure accepted");
    verify(!accepts({"cmd", "/c", "dir"}) && !accepts({"cmake", "-E", "env", "unrelated-program"}), "Unexpected command allowed");
#ifdef Q_OS_WIN
    QProcess link;
    link.setWorkingDirectory(root.absolutePath());
    link.start("cmd.exe", {"/d", "/c", "mklink", "/J", "project\\link", "outside"});
    verify(link.waitForFinished() && link.exitCode() == 0, "Cannot create fixture junction");
#else
    verify(QFile::link(root.filePath("outside"), root.filePath("project/link")), "Cannot create fixture link");
#endif
    verify(!accepts({"cmake", "-S", ".", "-B", "link/new-build"}), "New build path followed external link");
}

class ApprovalStateView final : public IAgentView {
    IApprovalModule* approvals_ = nullptr;
    bool finished_ = false;
    int starts_ = 0;
    int replies_ = 0;
    ProjectToolCall call_{"s", "thread", "turn", "once", "test-root", "run_project_command", {}};
    bool Initialize(AgentViewApi* api) override { return AgentGetModule(api, approvals_, ApprovalModule); }
    bool Launch(AgentViewApi*) override { return true; }
    void Release(AgentViewApi*) override {}

    void send(const QString& callId) {
        call_.callId = callId;
        approvals_->Submit(call_, {"cmake", "--version"}, "test",
            [this](const ProjectCommandRecord&){ ++starts_; },
            [this](bool, const QString&){ ++replies_; });
    }
    ProjectCommandRecord find(const QString& callId) const {
        for (const auto& r : approvals_->Records("s")) if (r.callId == callId) return r;
        throw std::runtime_error("Missing command");
    }
    void Update(AgentViewApi*) override {
        if (finished_) return;
        finished_ = true;
        QString error;
        if (qEnvironmentVariable("AGENT_TEST_APPROVAL_PASS") == "first") {
            verifyCommandPaths();
            send("once");
            send("once");
            const auto id = find("once").requestId;
            verify(approvals_->Records("s").size() == 1 && starts_ == 0, "Executed before approval");
            verify(!approvals_->Decide("other", id, true, error), "Cross-session approval");
            verify(approvals_->Decide("s", id, true, error), "Cannot approve");
            verify(!approvals_->Decide("s", id, true, error), "Duplicate approval");
            approvals_->Output(id, "exact output");
            approvals_->Finish(id, 0, {});
            send("once");
            verify(starts_ == 1 && replies_ == 3 && find("once").exitCode == 0, "Repeated call relaunched");
            send("deny");
            verify(approvals_->Decide("s", find("deny").requestId, false, error), "Cannot deny");
            send("waiting");
            send("orphan");
            verify(approvals_->Decide("s", find("orphan").requestId, true, error), "Cannot stage interrupted process");
            verify(starts_ == 2 && replies_ == 4, "Pending call executed");
        } else {
            verify(find("once").status == "completed" && find("once").output == "exact output", "Lost completion");
            verify(find("deny").status == "denied" && find("waiting").status == "cancelled" &&
                   find("orphan").status == "unknown", "Revived stale decision or lost uncertain process");
            for (const auto& id : {"once", "deny", "waiting", "orphan"}) send(id);
            verify(starts_ == 0 && replies_ == 4, "Replayed a recovered command");
            verify(!approvals_->Decide("s", find("waiting").requestId, true, error), "Approved stale request");
        }
        std::puts("Verified approval lifecycle");
        QCoreApplication::quit();
    }
};
}
AgentViewInstance(ApprovalStateView)
