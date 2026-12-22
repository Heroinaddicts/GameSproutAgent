#pragma once

#include <QList>
#include <QJsonObject>
#include <QRegularExpression>
#include <QString>
#include <QUrl>
#include <functional>

struct AgentModelProfile {
    QString id;
    QString name;
    QString baseUrl;
    QString model;
    QString apiKey;
    int contextWindow = 0; // Zero leaves the window to the native model catalog.
    QString Validate() {
        id = id.trimmed();
        name = name.trimmed();
        model = model.trimmed();
        static const QRegularExpression control(QStringLiteral("[\\x00-\\x1F\\x7F]"));
        if (id.isEmpty() || name.isEmpty() || model.isEmpty() ||
            id.contains(control) || name.contains(control) || model.contains(control))
            return QStringLiteral("请填写配置标识、服务名称和模型 ID，且不能含控制字符。");
        const QUrl url(baseUrl.trimmed(), QUrl::StrictMode);
        if (!url.isValid() || (url.scheme() != "https" && url.scheme() != "http") ||
            url.host().isEmpty() || url.authority().contains('@') ||
            url.hasQuery() || url.hasFragment() || url.port() == 0)
            return QStringLiteral("基础 URL 需要有效的 HTTP 或 HTTPS 地址，不含用户信息、查询参数或片段。");
        // Compare the parsed host exactly. Never infer trust from a DNS lookup or a URL prefix.
        const auto host = url.host();
        if (!apiKey.isEmpty() && url.scheme() != "https" &&
            host != "localhost" && host != "127.0.0.1" && host != "::1")
            return QStringLiteral("带 API Key 的非本机服务必须使用 HTTPS，请修改基础 URL 或清除密钥。");
        for (const QChar ch : apiKey)
            if (ch.unicode() < 0x21 || ch.unicode() > 0x7e)
                return QStringLiteral("API Key 含空白或无效字符，请重新粘贴。");
        if (contextWindow < 0) return QStringLiteral("上下文窗口应为非负整数，0 表示自动。");
        baseUrl = url.adjusted(QUrl::StripTrailingSlash).toString(QUrl::FullyEncoded);
        return {};
    }
    bool operator==(const AgentModelProfile&) const = default;
};

struct AgentModelSettings {
    QList<AgentModelProfile> profiles;
    // Read: confirmed native default only. Write: requested provider to confirm.
    // An unconfirmed or unavailable default never selects a sibling.
    QString defaultId;
};

// A failed load leaves the selection empty. Never substitute another provider.
class IModelSettings {
public:
    virtual ~IModelSettings() = default;
    virtual AgentModelSettings ModelSettings() const = 0;
    virtual QString ModelSettingsLoadError() const = 0;
    // False rejects immediately without a callback. True means accepted;
    // only a successful callback confirms native readback and local storage.
    virtual bool SaveModelSettings(const AgentModelSettings& settings, QString& error,
                                   std::function<void(QString)> done = {}) = 0;
    // An empty ID resolves only a confirmed native default.
    virtual bool ResolveModelProfile(const QString& id, AgentModelProfile& profile, QString& error) const = 0;
    // Explicit user action only. The native catalog may access the provider.
    // Returns data[{model,displayName}] and defaultCapabilities for the verified default only.
    virtual void ListModels(const QString& profileId, std::function<void(QJsonObject, QString)> done) = 0;
    virtual quint64 SubscribeModelSettings(std::function<void()> listener) = 0;
    virtual void UnsubscribeModelSettings(quint64 token) = 0;
};
