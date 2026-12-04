#pragma once

#include "AgentLauncherApi.h"
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QString>

struct ProjectToolCall {
    QString sessionId;
    QString threadId;
    QString turnId;
    QString callId;
    QString cwd;
    QString name;
    QJsonObject arguments;
};

struct ProjectToolRecord {
    ProjectToolCall call;
    QString status; // running, completed, failed, cancelled
    QString summary;
    qint64 startedMs = 0;
};

class IToolRunModule : public AgentApp::IAgentModule {
public:
    using Completion = std::function<void(bool, const QString&)>;
    virtual QJsonArray Definitions() const = 0;
    // 主线程接收协议调用和回传结果，文件操作在后台执行。
    virtual void Execute(const ProjectToolCall& call, Completion completion) = 0;
    virtual void Cancel(const QString& sessionId, const QString& turnId) = 0;
    virtual QList<ProjectToolRecord> Records(const QString& sessionId) const = 0;
    virtual quint64 Subscribe(std::function<void(const QString&)> listener) = 0;
    virtual void Unsubscribe(quint64 subscription) = 0;
};
