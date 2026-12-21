#include "CodexTransport.h"
#include "CodexExecutable.h"
#include "../Shared/ManagedProcess.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QProcess>
#include <QTimer>
#include <QVariant>
#include <utility>

namespace {
// Adjacent output fragments are cumulative in the client. Never combine
// different RPCs, commands, actors, turns or streams separated by an event.
bool mergeDelta(QJsonObject& last, const QJsonObject& next) {
    const auto method = next["method"];
    if (next.contains("id") || last.contains("id") || method != last.value("method") ||
        (method != "item/agentMessage/delta" && method != "item/commandExecution/outputDelta")) return false;
    auto params = last.value("params").toObject();
    auto more = next["params"].toObject();
    const auto left = params.take("delta"), right = more.take("delta");
    if (!left.isString() || !right.isString() || params != more || left.toString().size() >= 65536) return false;
    params.insert("delta", left.toString() + right.toString());
    last.insert("params", params);
    return true;
}
}

// At most MaxBatches are in flight, including posted events not yet seen by
// the host. A worker never blocks for credit, so an interrupt can still be
// sent when the owner is busy. Bound raw data as well as decoded objects.
class CodexTransport::Worker final : public QObject {
public:
    explicit Worker(CodexTransport* owner) : owner_(owner) {
        // Writer owns the process even when a timed-out shutdown outlives the worker.
        process_.moveToThread(&owner->io_);
        connect(&process_, &QProcess::started, this, [this] {
            QMetaObject::invokeMethod(owner_, [host=owner_,pid=process_.processId()] {
                host->processId_ = pid;
                if (!host->cancelled_.load()) host->started_();
            }, Qt::QueuedConnection);
        });
        connect(&process_, &QProcess::readyReadStandardError, this, [this] {
            const auto bytes = process_.readAllStandardError();
            if (!bytes.isEmpty()) qDebug().noquote() << QString::fromUtf8(bytes).trimmed();
        });
        connect(&process_, &QProcess::readyReadStandardOutput, this, [this] {
            if (process_.bytesAvailable() > 128 * 1024 * 1024) {
                fault_ = QStringLiteral("Codex 未处理的协议输出超过 128 MiB，已中止连接，请重新打开会话。");
                process_.kill();
            }
            Pump();
        });
        connect(&process_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart) {
                fault_ = QStringLiteral("无法启动 Codex：") + process_.errorString();
                // Qt can signal FailedToStart before it has reaped the child.
                // Retire its writer record only after startup cleanup returns.
                QTimer::singleShot(0,this,[this] { if (!stopped_) End(-1); });
            }
        });
        connect(&process_, &QProcess::finished, this, [this](int code, QProcess::ExitStatus) { End(code); });
    }

    void Launch(const QString& executable, const QStringList& args, const QString& home,
                const QProcessEnvironment& environment, const std::optional<Runtime>& runtime) {
        fault_.clear();
        ended_.reset();
        if (runtime) {
            package_.emplace(runtime->applicationDir);
#if defined(QT_DEBUG) && !defined(NDEBUG)
            constexpr bool requireAnchor = false;
#else
            constexpr bool requireAnchor = true;
#endif
            if (executable != CodexExecutable::bundledPath(runtime->applicationDir) ||
                !package_->check(runtime->manifestSha256, fault_, owner_->cancelled_, requireAnchor)) {
                if (fault_.isEmpty()) fault_ = QStringLiteral("Codex 配套程序位置与当前应用不一致。");
                End(-1);
                return;
            }
        }
        // The native arg0 loader reads this file even when the parent cleared
        // its own environment. Never import additional startup settings.
        const QFileInfo dotenv(QDir(home).filePath(".env"));
        if (dotenv.exists() || ProjectFileAccess::isLink(dotenv)) {
            fault_ = QStringLiteral("Codex 专用目录中存在 .env，可能覆盖启动设置。请将该文件移出后重新打开会话。");
            End(-1);
            return;
        }
        if (owner_->cancelled_.load()) { End(-1); return; }
        if (!ManagedProcess::prepareWriter(process_, QFileInfo(home).absolutePath(), QStringLiteral("codex"))) {
            fault_ = QStringLiteral("无法取得 Codex 写入保护或建立独立进程组，已停止启动。");
            End(-1);
            return;
        }
        process_.setProcessEnvironment(environment);
        process_.setWorkingDirectory(home);
        process_.start(executable, args);
    }

    void Send(const QJsonObject& object) {
        if (process_.state() == QProcess::Running)
            process_.write(QJsonDocument(object).toJson(QJsonDocument::Compact) + '\n');
    }

    void Kill() { process_.kill(); }

    void Close() {
        stopped_ = true;
        disconnect(&process_, nullptr, this, nullptr);
        ManagedProcess::finish(process_,QStringLiteral("codex"),1000,1500);
    }

    void Credit() {
        --outstanding_;
        Pump();
    }

private:
    void End(int code) {
        // A killed or crashed server can still own live helper processes.
        if (!ManagedProcess::finish(process_,QStringLiteral("codex"),1000))
            fault_ += QStringLiteral("未能确认 Codex 的子进程已全部结束，已停止重新连接。");
        package_.reset();
        ended_ = code;
        Pump();
    }

    void Pump() {
        if (stopped_ || scheduled_ || outstanding_ == MaxBatches) return;
        QList<QJsonObject> batch;
        qint64 bytes = 0;
        int lines = 0;
        while (fault_.isEmpty() && batch.size() < BatchSize && lines < 128 &&
               bytes < 1024 * 1024 && process_.canReadLine()) {
            const auto line = process_.readLine();
            if (line.isEmpty()) break;
            ++lines;
            bytes += line.size();
            const auto doc = QJsonDocument::fromJson(line);
            if (!doc.isObject()) continue;
            auto message = doc.object();
            if (!batch.isEmpty() && mergeDelta(batch.last(), message)) continue;
            batch.append(std::move(message));
        }
        if (!batch.isEmpty()) {
            ++outstanding_;
            QMetaObject::invokeMethod(owner_, [host=owner_, batch=std::move(batch)]() mutable {
                host->Accept(std::move(batch));
            }, Qt::QueuedConnection);
        }
        if (fault_.isEmpty() && process_.canReadLine()) {
            scheduled_ = true;
            QTimer::singleShot(0, this, [this] { scheduled_ = false; Pump(); });
        } else if (ended_) {
            const int code = *ended_;
            ended_.reset();
            QMetaObject::invokeMethod(owner_, [host=owner_, code, fault=fault_] {
                host->exit_.emplace(code, fault);
                host->Drain();
            }, Qt::QueuedConnection);
        }
    }

    CodexTransport* owner_;
    std::optional<CodexExecutable::Package> package_;
    ManagedProcess::Writer writer_;
    QProcess& process_ = writer_.process();
    QString fault_;
    std::optional<int> ended_;
    int outstanding_ = 0;
    bool scheduled_ = false;
    bool stopped_ = false;
};

CodexTransport::CodexTransport(Started started, Message message, Exited exited)
    : started_(std::move(started)), message_(std::move(message)), exited_(std::move(exited)),
      worker_(new Worker(this)) {
    io_.setObjectName(QStringLiteral("Codex IO"));
    worker_->moveToThread(&io_);
    connect(&io_, &QThread::finished, worker_, &QObject::deleteLater);
    io_.start();
    PublishMetrics(0);
}

CodexTransport::~CodexTransport() {
    // No producer may retain a pointer into the plugin after Release.
    cancelled_.store(true);
    QMetaObject::invokeMethod(worker_, &Worker::Close, Qt::BlockingQueuedConnection);
    io_.quit();
    io_.wait();
}

void CodexTransport::Start(QString executable, QStringList args, QString home, QProcessEnvironment environment,
                           std::optional<Runtime> runtime) {
    if (active_) return;
    active_ = true;
    cancelled_.store(false);
    QMetaObject::invokeMethod(worker_, [w=worker_, executable, args, home, environment, runtime] {
        w->Launch(executable, args, home, environment, runtime);
    }, Qt::QueuedConnection);
}

void CodexTransport::Write(const QJsonObject& object) {
    if (active_) QMetaObject::invokeMethod(worker_, [w=worker_, object] { w->Send(object); }, Qt::QueuedConnection);
}

void CodexTransport::Kill() {
    if (!active_) return;
    cancelled_.store(true);
    QMetaObject::invokeMethod(worker_, &Worker::Kill, Qt::QueuedConnection);
}

void CodexTransport::Accept(QList<QJsonObject> batch) {
    backlog_ += int(batch.size());
    peak_ = qMax(peak_, backlog_);
    batches_.push_back(std::move(batch));
    Drain();
}

void CodexTransport::Drain() {
    if (draining_) return;
    draining_ = true;
    QElapsedTimer timer;
    timer.start();
    int count = 0;
    while (!batches_.empty() && count < BatchSize && timer.nsecsElapsed() < 4000000) {
        auto& batch = batches_.front();
        const auto message = batch.takeFirst();
        --backlog_;
        ++count;
        message_(message);
        if (batch.isEmpty()) {
            batches_.pop_front();
            QMetaObject::invokeMethod(worker_, &Worker::Credit, Qt::QueuedConnection);
        }
    }
    PublishMetrics(timer.nsecsElapsed() / 1000);
    if (!batches_.empty()) {
        QTimer::singleShot(0, this, [this] { draining_ = false; Drain(); });
        return;
    }
    draining_ = false;
    if (exit_) {
        auto [code, error] = std::move(*exit_);
        exit_.reset();
        active_ = false;
        processId_ = 0;
        exited_(code, std::move(error));
    }
}

void CodexTransport::PublishMetrics(qint64 us) {
    maxDispatchUs_ = qMax(us, maxDispatchUs_);
    if (auto* app = QCoreApplication::instance()) {
        app->setProperty("agentappCodexBacklog", backlog_);
        app->setProperty("agentappCodexPeakBacklog", peak_);
        app->setProperty("agentappCodexMaxDispatchUs", maxDispatchUs_);
    }
}
