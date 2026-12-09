#pragma once

#include <QObject>
#include <QString>
#include <functional>

struct AgentModelProfile;
class QNetworkAccessManager;
class QNetworkReply;

class ModelConnectionTest final : public QObject {
public:
    explicit ModelConnectionTest(QObject* parent);
    ~ModelConnectionTest() override;

    void Start(const AgentModelProfile& profile, std::function<void(const QString&)> finished);
    void Cancel();

private:
    void Finish(const QString& message);

    QNetworkAccessManager* network_;
    QNetworkReply* reply_ = nullptr;
    std::function<void(const QString&)> finished_;
};
