#include "IChangeSetModule.h"
#include "IProjectModule.h"
#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QEventLoop>
#include <QTimer>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <cstdio>
#include <stdexcept>

namespace {
void require(bool ok, const QString& reason) {
    if (!ok) throw std::runtime_error(reason.toUtf8().constData());
}
void put(const QString& path, const QByteArray& bytes) {
    QFile file(path);
    require(file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size(), path);
}

class ChangeSetView final : public AgentApp::IAgentView {
    IProjectModule* projects_ = nullptr;
    IChangeSetModule* changes_ = nullptr;
    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api, projects_, ProjectModule) && AgentGetModule(api, changes_, ChangeSetModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void Release(AgentApp::AgentViewApi*) override {}
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        const QDir scratch(qEnvironmentVariable("AGENT_TEST_CHANGESETS"));
        const QDir work(scratch.filePath("project"));
        QString error;
        require(projects_->OpenProject(work.path(), error), error);
        const auto owner = projects_->ActiveProjectId();
        require(projects_->OpenProject(scratch.filePath("other"), error), error);
        const auto other = projects_->ActiveProjectId();
        const auto proof = scratch.filePath("ids.json");
        const QByteArray binary("a\0b", 3);
        const bool restoring = QFile::exists(proof);
        if (!restoring) {
            put(work.filePath("api.h"), "R1\n");
            put(work.filePath("icon.bin"), binary);
            QString first, second, repeat;
            require(changes_->Capture(owner, {"icon.bin","api.h"}, first, error), error);
            require(changes_->Capture(owner, {"./api.h","icon.bin"}, repeat, error) && repeat == first, "Unstable id");
            put(work.filePath("api.h"), "R2\n");
            require(changes_->Capture(owner, {"api.h","icon.bin"}, second, error) && second != first, "Missing revision");
            require(!changes_->Capture(owner, {"api.h","../ids.json"}, repeat,error) && repeat.isEmpty(), "Traversal accepted");
            require(!changes_->Capture(owner, {work.filePath("api.h")}, repeat,error), "Absolute path accepted");
            require(!changes_->Capture(owner, {"missing.h"}, repeat,error), "Missing attachment accepted");
            require(!changes_->Capture(owner, {"."}, repeat,error), "Directory accepted");
            put(work.filePath("large.bin"), QByteArray(8 * 1024 * 1024 + 1,'X'));
            require(!changes_->Capture(owner, {"large.bin"}, repeat,error), "Oversized attachment accepted");
            put(proof, QJsonDocument(QJsonObject{{"first",first},{"second",second}}).toJson());
            require(QFile::remove(work.filePath("api.h")), "Unable to remove fixture source");
        }
        QFile ids(proof);
        require(ids.open(QIODevice::ReadOnly), "Missing ids");
        const auto versions = QJsonDocument::fromJson(ids.readAll()).object();
        auto readAsync = [&](const QString& id) {
            QList<ChangeSetFile> files;
            QEventLoop loop;
            bool replied = false;
            changes_->ReadAsync(owner,id,[&](const auto& result, const QString& reason) {
                files = result;
                error = reason;
                replied = true;
                loop.quit();
            });
            require(!replied,"Archive read ran inline");
            QTimer::singleShot(5000,&loop,&QEventLoop::quit);
            loop.exec();
            require(replied,"Archive reader timed out");
            return files;
        };
        for (const auto& key : {QString("first"), QString("second")}) {
            const auto id = versions.value(key).toString();
            const auto files = readAsync(id);
            require(error.isEmpty() && files.size() == 2, "Stored files unavailable");
            require(files.first().utf8Text && !files.last().utf8Text, "Invalid text detection");
            require(files[0].path == "api.h" && files[0].sha256.size() == 64 &&
                    files[0].content == (key == "first" ? "R1\n" : "R2\n") && files[1].content == binary,
                    "Delivered bytes changed");
            require(changes_->Files(other, id, error).isEmpty() && !error.isEmpty(), "Project isolation failed");
        }
        if (restoring) {
            const auto id = versions.value("first").toString();
            QDirIterator stored(projects_->DataDirectory(), {id + ".json"}, QDir::Files, QDirIterator::Subdirectories);
            require(stored.hasNext(), "Fixture snapshot not found");
            put(stored.next(), "{}");
            require(readAsync(id).isEmpty() && !error.isEmpty(), "Stale archive was served from cache");
            require(changes_->Files(owner, id, error).isEmpty() && !error.isEmpty(), "Damaged snapshot passed validation");
        }
        std::puts("Verified immutable project snapshots");
        QCoreApplication::quit();
    }
};
}
AgentViewInstance(ChangeSetView)
