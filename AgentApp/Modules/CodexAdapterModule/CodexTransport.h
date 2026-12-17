#pragma once

#include <QJsonObject>
#include <QObject>
#include <QProcessEnvironment>
#include <QThread>
#include <atomic>
#include <deque>
#include <functional>
#include <optional>

// Host-thread facade. Only Worker touches QProcess. Each connection is fully
// drained before it can be replaced, including messages buffered at EOF.
class CodexTransport final : public QObject {
public:
    using Started = std::function<void()>;
    using Message = std::function<void(const QJsonObject&)>;
    using Exited = std::function<void(int, QString)>;

    CodexTransport(Started started, Message message, Exited exited);
    ~CodexTransport() override;
    struct Runtime {
        QString applicationDir;
        QByteArray manifestSha256;
    };
    void Start(QString executable, QStringList args, QString home, QProcessEnvironment environment,
               std::optional<Runtime> runtime = std::nullopt);
    void Write(const QJsonObject& object);
    void Kill();
    bool Active() const { return active_; }
    qint64 ProcessId() const { return processId_; }

    static constexpr int BatchSize = 32;
    static constexpr int MaxBatches = 4;

private:
    class Worker;
    void Accept(QList<QJsonObject> batch);
    void Drain();
    void PublishMetrics(qint64 us);

    Started started_;
    Message message_;
    Exited exited_;
    QThread io_;
    Worker* worker_;
    std::deque<QList<QJsonObject>> batches_;
    std::optional<std::pair<int,QString>> exit_;
    std::atomic_bool cancelled_{false};
    qint64 processId_ = 0;
    bool active_ = false;
    bool draining_ = false;
    int backlog_ = 0, peak_ = 0;
    qint64 maxDispatchUs_ = 0;
};
