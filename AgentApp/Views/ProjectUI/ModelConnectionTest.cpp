#include "ModelConnectionTest.h"
#include "IModelSettings.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QTimer>
#include <QUrl>
#include <utility>

namespace {
constexpr int timeoutMs = 5000;
constexpr qint64 maxListBytes = 4 * 1024 * 1024;

QString modelListResult(QNetworkReply& reply, const QString& model) {
    const int status = reply.attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (status >= 300 && status < 400)
        return QStringLiteral("服务返回了重定向，请填写模型服务的最终地址。");
    if (status == 401 || status == 403)
        return QStringLiteral("认证失败，请检查 API Key 和服务权限。");
    if (status && (status < 200 || status >= 300))
        return QStringLiteral("获取模型列表失败（HTTP %1）。").arg(status);
    if (!status || reply.error() != QNetworkReply::NoError)
        return QStringLiteral("无法读取模型列表，请检查服务地址和网络连接。");
    if (reply.bytesAvailable() > maxListBytes)
        return QStringLiteral("模型列表超过大小限制。");

    const auto data = QJsonDocument::fromJson(reply.readAll()).object().value(QStringLiteral("data"));
    if (!data.isArray()) return QStringLiteral("模型服务返回的列表格式无效。");
    for (const auto& entry : data.toArray()) {
        if (entry.toObject().value(QStringLiteral("id")).toString() == model)
            return QStringLiteral("连接成功，服务已列出所选模型。");
    }
    return QStringLiteral("服务已连接，模型列表中没有所选模型。");
}
}

ModelConnectionTest::ModelConnectionTest(QObject* parent)
    : QObject(parent), network_(new QNetworkAccessManager(this)) {}

ModelConnectionTest::~ModelConnectionTest() { Cancel(); }

void ModelConnectionTest::Start(const AgentModelProfile& profile, std::function<void(const QString&)> finished) {
    Cancel();
    finished_ = std::move(finished);
    QUrl url(profile.baseUrl.trimmed(), QUrl::StrictMode);
    if (!url.isValid() || (url.scheme() != "http" && url.scheme() != "https") || url.host().isEmpty() ||
        url.authority().contains('@') || url.hasQuery() || url.hasFragment() || url.port() == 0) {
        Finish(QStringLiteral("请填写有效的 HTTP 或 HTTPS 服务地址，移除用户信息、查询参数和片段。"));
        return;
    }
    const auto model = profile.model.trimmed();
    static const QRegularExpression control(QStringLiteral(R"([\x00-\x1F\x7F])"));
    if (model.isEmpty() || model.contains(control)) {
        Finish(QStringLiteral("请填写有效的模型 ID，移除其中的控制字符。"));
        return;
    }
    auto path = url.path(QUrl::FullyEncoded);
    while (path.endsWith('/')) path.chop(1);
    url.setPath(path + QStringLiteral("/models"), QUrl::StrictMode);
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    request.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
    request.setRawHeader("Accept", "application/json");
    if (profile.legacyKeyPending && profile.apiKey.isEmpty()) {
        Finish(QStringLiteral("请直接填写该服务的 API Key。"));
        return;
    }
    if (!profile.HasValidApiKey()) {
        Finish(QStringLiteral("API Key 含空白或无效字符，请重新粘贴。"));
        return;
    }
    if (!profile.apiKey.isEmpty())
        request.setRawHeader("Authorization", "Bearer " + profile.apiKey.toLatin1());

    auto* reply = network_->get(request);
    reply_ = reply;
    reply->setReadBufferSize(maxListBytes + 1);
    connect(reply, &QNetworkReply::readyRead, this, [this, reply] {
        if (reply == reply_ && reply->bytesAvailable() > maxListBytes)
            Finish(QStringLiteral("模型列表超过大小限制。"));
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, model] {
        if (reply == reply_) Finish(modelListResult(*reply, model));
    });
    QTimer::singleShot(timeoutMs, reply, [this, reply] {
        if (reply == reply_) Finish(QStringLiteral("连接测试超时，请检查服务是否可用。"));
    });
}

void ModelConnectionTest::Cancel() {
    finished_ = {};
    auto* reply = std::exchange(reply_, nullptr);
    if (!reply) return;
    reply->disconnect(this);
    if (reply->isRunning()) reply->abort();
    reply->deleteLater();
}

void ModelConnectionTest::Finish(const QString& message) {
    auto finished = std::move(finished_);
    Cancel();
    if (finished) finished(message);
}
