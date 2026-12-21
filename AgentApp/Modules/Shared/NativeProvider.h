#pragma once

#include "../Interface/IModelSettings.h"

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

namespace NativeProvider {
// Profiles are validated and normalized by the settings store. Persist only
// this public identity in Codex, independent of model, display name and key.
inline QString ProviderId(const AgentModelProfile& profile) {
    const QJsonArray identity{profile.id, profile.baseUrl};
    const auto digest = QCryptographicHash::hash(QJsonDocument(identity).toJson(QJsonDocument::Compact),
                                                QCryptographicHash::Sha256);
    return QStringLiteral("agentapp_") + QString::fromLatin1(digest.toHex());
}

// The public catalog never receives credentials, labels or model preferences.
inline QJsonObject PublicDefinition(const QString& id, const QString& baseUrl) {
    return {{"name", id}, {"base_url", baseUrl}, {"wire_api", "responses"},
            {"requires_openai_auth", false}, {"supports_websockets", false}};
}

// For thread/start and thread/resume over the private App Server connection.
// The result contains a secret when configured. Never persist the RPC params.
inline bool Configure(IModelSettings& settings, const QString& profileId, QJsonObject& params, QString& error) {
    AgentModelProfile profile;
    if (!settings.ResolveModelProfile(profileId, profile, error)) return false;
    error = profile.Validate();
    if (!error.isEmpty()) return false;
    if (!profileId.isEmpty() && profile.id != profileId) {
        error = QStringLiteral("模型配置与所选服务不一致。");
        return false;
    }

    const auto id = ProviderId(profile);
    auto config = params.value("config").toObject();
    auto providers = config.value("model_providers").toObject();
    if ((params.contains("config") && !params.value("config").isObject()) ||
        (config.contains("model_providers") && !config.value("model_providers").isObject())) {
        error = QStringLiteral("原生模型配置格式无效。");
        return false;
    }
    auto provider = PublicDefinition(id, profile.baseUrl);
    if (!profile.apiKey.isEmpty()) provider.insert("experimental_bearer_token", profile.apiKey);
    providers.insert(id, provider);
    config.insert("model_providers", providers);
    if (profile.contextWindow > 0) config.insert("model_context_window", profile.contextWindow);
    else config.remove("model_context_window");
    params.insert("model", profile.model);
    params.insert("modelProvider", id);
    params.insert("config", config);
    return true;
}
}
