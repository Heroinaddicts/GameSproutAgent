#include "ContextBudgetModule.h"
#include "IProjectModule.h"
#include "AgentStateFile.h"
#include <QCoreApplication>
#include <QDir>
#include <QJsonDocument>
#include <QSaveFile>
#include <QStandardPaths>
#include <QDebug>

bool ContextBudgetModule::Initialize(AgentApp::AgentModuleApi* api) {
    return AgentGetModule(api, projects_, ProjectModule);
}

bool ContextBudgetModule::Launch(AgentApp::AgentModuleApi*) {
    directory_ = QDir(projects_->DataDirectory()).absoluteFilePath("budget");
    if (!QDir().mkpath(directory_)) return false;
    policy_ = QDir(directory_).filePath("sessions.json");
    QJsonObject state;
    QString error;
    if (!AgentApp::StateFile::Load(policy_, state, error)) return false;
    sessions_ = state.value("sessions").toObject();
    bool hadReviewer = false;
    for (auto it = sessions_.begin(); it != sessions_.end(); ++it) {
        auto row = it.value().toObject();
        if (row.contains("reviewerModel")) {
            row.remove("reviewerModel");
            it.value() = row;
            hadReviewer = true;
        }
        const auto usage = row.value("usage").toObject();
        auto& snapshot = measurements_[it.key()];
        snapshot.requests = usage.value("requests").toInt();
        snapshot.lastInputTokens = usage.value("input").toInt();
        snapshot.lastOutputTokens = usage.value("output").toInt();
        snapshot.lastRejected = usage.value("rejected").toBool();
        snapshot.lastDecision = usage.value("decision").toString();
    }
    if (hadReviewer && !Save(error)) return false;
    const auto upstream = qEnvironmentVariable("AGENTAPP_QWEN_BASE_URL", "http://127.0.0.1:8081/v1");
    if (upstream != "http://127.0.0.1:8081/v1" && upstream != "http://localhost:8081/v1") defaultTarget_ = 0;
    for (const QString& name : {QStringLiteral("budget_guard.py"),QStringLiteral("strata_count.py")}) {
        QFile resource(":/gamesprout/budget/" + name);
        if (!resource.open(QIODevice::ReadOnly)) return false;
        const auto bytes = resource.readAll();
        QSaveFile file(QDir(directory_).filePath(name));
        if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit()) return false;
    }
    auto env = QProcessEnvironment::systemEnvironment();
    if (!env.contains("AGENTAPP_STRATA_PROFILE")) {
        QDir path(QCoreApplication::applicationDirPath());
        do {
            const auto profile = path.filePath("runtime/strata/qwen-local.json");
            if (QFileInfo::exists(profile)) { env.insert("AGENTAPP_STRATA_PROFILE", profile); break; }
        } while (path.cdUp());
    }
    process_.setProcessEnvironment(env);
    process_.setWorkingDirectory(directory_);
    QObject::connect(&process_, &QProcess::readyReadStandardOutput, &process_, [this] {
        buffer_ += process_.readAllStandardOutput();
        qsizetype pos;
        while ((pos = buffer_.indexOf('\n')) >= 0) {
            const auto row = QJsonDocument::fromJson(buffer_.left(pos)).object();
            buffer_.remove(0, pos + 1);
            Receive(row);
        }
    });
    QObject::connect(&process_, &QProcess::readyReadStandardError, &process_, [this] {
        diagnostics_ = (diagnostics_ + QString::fromUtf8(process_.readAllStandardError())).right(1200);
    });
    QObject::connect(&process_, &QProcess::finished, &process_, [this] {
        const bool wasReady = !endpoint_.isEmpty();
        endpoint_.clear();
        const auto error = QStringLiteral("上下文预算服务已退出，请重新打开会话。") + diagnostics_.trimmed();
        CompleteStartup(error);
        if (wasReady && disconnected_) disconnected_(error);
    });
    QObject::connect(&process_, &QProcess::errorOccurred, &process_, [this](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) CompleteStartup(QStringLiteral("无法启动 Python 预算服务：") + process_.errorString());
    });
    return true;
}

void ContextBudgetModule::EnsureEndpoint(Ready ready) {
    if (!endpoint_.isEmpty()) { ready(endpoint_, {}); return; }
    waiting_.append(std::move(ready));
    if (process_.state() != QProcess::NotRunning) return;
    QString exe = qEnvironmentVariable("AGENTAPP_PYTHON");
    QStringList args;
#ifdef Q_OS_WIN
    if (exe.isEmpty()) {
        exe = QStandardPaths::findExecutable("py");
        if (!exe.isEmpty()) args << "-3";
    }
#endif
    if (exe.isEmpty()) exe = QStandardPaths::findExecutable("python3");
    if (exe.isEmpty()) exe = QStandardPaths::findExecutable("python");
    if (exe.isEmpty()) { CompleteStartup(QStringLiteral("未找到 Python 3，请配置 AGENTAPP_PYTHON")); return; }
    diagnostics_.clear();
    buffer_.clear();
    args << "-u" << QDir(directory_).filePath("budget_guard.py") << policy_;
    process_.start(exe, args);
}

void ContextBudgetModule::CompleteStartup(const QString& error) {
    const auto callbacks = std::exchange(waiting_, {});
    for (const auto& cb : callbacks) cb(endpoint_, error);
}

bool ContextBudgetModule::Save(QString& error) const {
    return AgentApp::StateFile::Save(policy_, {{"sessions",sessions_}}, error);
}

bool ContextBudgetModule::Bind(const QString& id, const QString& thread, QString& error, const QString& reviewerModel) {
    if (id.isEmpty() || thread.isEmpty()) return false;
    const auto prior = sessions_;
    auto row = sessions_.value(id).toObject();
    if (row.value("thread") == thread && row.value("reviewerModel").toString() == reviewerModel) return true;
    if (!row.contains("target")) row.insert("target", defaultTarget_);
    row.insert("thread", thread);
    if (reviewerModel.isEmpty()) row.remove("reviewerModel");
    else row.insert("reviewerModel", reviewerModel);
    sessions_.insert(id, row);
    if (Save(error)) return true;
    sessions_ = prior;
    return false;
}

ContextBudgetSnapshot ContextBudgetModule::Snapshot(const QString& id) const {
    const auto row = sessions_.value(id).toObject();
    ContextBudgetSnapshot s = measurements_.value(id);
    s.targetTokens = row.value("target").toInt(defaultTarget_);
    s.effectiveTokens = std::min(capacity_, s.targetTokens);
    s.reserveTokens = std::min(s.effectiveTokens / 4, 4096);
    return s;
}

bool ContextBudgetModule::SetTarget(const QString& id, int tokens, QString& error) {
    if (id.isEmpty() || !QList<int>{0,8192,16384,32768,65536,131072}.contains(tokens)) {
        error = QStringLiteral("会话或上下文档位无效"); return false;
    }
    const auto prior = sessions_;
    auto row = sessions_.value(id).toObject();
    row.insert("target",tokens);
    sessions_.insert(id,row);
    if (!Save(error)) { sessions_ = prior; return false; }
    Notify(id);
    return true;
}

quint64 ContextBudgetModule::Subscribe(std::function<void(const QString&)> f) {
    listeners_.insert(++nextId_,std::move(f));
    return nextId_;
}
void ContextBudgetModule::Notify(const QString& id) {
    for (const auto token : listeners_.keys()) {
        const auto fn = listeners_.value(token);
        if (fn) fn(id);
    }
}
void ContextBudgetModule::Receive(const QJsonObject& event) {
    const auto kind = event.value("kind").toString();
    if (kind == "ready") {
        capacity_ = event.value("capacity").toInt(131072);
        endpoint_ = event.value("endpoint").toString();
        CompleteStartup({});
        return;
    }
    const auto id = event.value("session").toString();
    if (!sessions_.contains(id)) return;
    auto& s = measurements_[id];
    auto row = sessions_.value(id).toObject();
    auto usage = row.value("usage").toObject();
    const auto requestId = event.value("requestId").toString();
    if (kind == "usage") {
        if (usage.value("id").toString() != requestId) return;
        const auto actualInput = event.value("input").toInt();
        if (usage.value("counted").toInt() > 0 && usage.value("counted").toInt() != actualInput)
            s.lastDecision += QStringLiteral(" · 请求计数 %1，服务实际 %2").arg(usage.value("counted").toInt()).arg(actualInput);
        s.lastInputTokens = actualInput;
        s.lastOutputTokens = event.value("output").toInt();
        if (event.value("capped").toBool()) s.lastDecision += QStringLiteral(" · 已达到输出上限");
    } else if (kind == "checked" || kind == "error") {
        if (event.contains("capacity")) capacity_ = event.value("capacity").toInt(capacity_);
        ++s.requests;
        s.lastInputTokens = event.value("input").toInt();
        s.lastOutputTokens = 0;
        s.lastRejected = kind == "error" || event.value("rejected").toBool();
        s.lastDecision = event.value("decision").toString();
        usage.insert("id", requestId);
        usage.insert("counted", s.lastInputTokens);
    } else return;
    usage.insert("requests", s.requests);
    usage.insert("input", s.lastInputTokens);
    usage.insert("output", s.lastOutputTokens);
    usage.insert("rejected", s.lastRejected);
    usage.insert("decision", s.lastDecision);
    row.insert("usage", usage);
    sessions_.insert(id, row);
    QString error;
    if (!Save(error)) qWarning().noquote() << error;
    Notify(id);
}

void ContextBudgetModule::Release(AgentApp::AgentModuleApi*) {
    waiting_.clear();
    disconnected_ = {};
    listeners_.clear();
    process_.disconnect();
    if (process_.state() != QProcess::NotRunning) {
        process_.closeWriteChannel();
        if (!process_.waitForFinished(2500)) { process_.kill(); process_.waitForFinished(1000); }
    }
}
