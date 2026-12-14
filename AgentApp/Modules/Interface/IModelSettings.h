#pragma once

#include <QList>
#include <QString>
#include <QUrl>
#include <functional>

struct AgentModelProfile {
    QString id;
    QString name;
    QString baseUrl;
    QString model;
    QString apiKey;
    int contextWindow = 0;
    QString apiKeyEnv; // Legacy name to strip from child-process environments.
    bool legacyKeyPending = false;
    int maxOutputTokens = 0; // Model capacity per response, 0 for automatic.
    int outputBudgetTokens = 0; // User limit per response in tokens, 0 for automatic.
    int taskBudgetFen = 0; // CNY cents. Zero means no monetary limit.
    int dailyBudgetFen = 0;
    int retryLimit = -1; // -1 follows the relay policy, 0 disables retries.
    bool HasDeepSeekPricing() const {
        const QUrl url(baseUrl);
        const auto path = url.adjusted(QUrl::StripTrailingSlash).path();
        return url.scheme() == "https" && url.host() == "api.deepseek.com" && url.port(443) == 443 &&
               (path.isEmpty() || path == "/" || path == "/v1") &&
               (model == "deepseek-v4-pro" || model == "deepseek-flash" || model == "deepseek-v4-flash");
    }
    int EffectiveContextWindow() const {
        if (contextWindow != 0) return contextWindow;
        return HasDeepSeekPricing() ? 1048576 : 0;
    }
    bool HasValidApiKey() const {
        for (const QChar ch : apiKey)
            if (ch.unicode() < 0x21 || ch.unicode() > 0x7e) return false;
        return true;
    }
    bool operator==(const AgentModelProfile&) const = default;
};

struct AgentModelSettings {
    QList<AgentModelProfile> profiles;
    QString defaultId;
};

// ActiveModel is pinned at application startup, including any explicit environment overrides.
// A failed load leaves it empty so an existing conversation cannot go to a fallback provider.
class IModelSettings {
public:
    virtual ~IModelSettings() = default;
    virtual AgentModelSettings ModelSettings() const = 0;
    virtual AgentModelProfile ActiveModel() const = 0;
    virtual bool ModelEnvironmentOverride() const = 0;
    virtual QString ModelSettingsLoadError() const = 0;
    virtual bool SaveModelSettings(const AgentModelSettings& settings, QString& error) = 0;
    // An empty ID follows the running application default. Named profiles use the latest saved configuration.
    virtual bool ResolveModelProfile(const QString& id, AgentModelProfile& profile, QString& error) const = 0;
    virtual quint64 SubscribeModelSettings(std::function<void()> listener) = 0;
    virtual void UnsubscribeModelSettings(quint64 token) = 0;
};
