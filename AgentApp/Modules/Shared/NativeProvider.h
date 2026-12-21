#pragma once

#include "../Interface/IModelSettings.h"

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

namespace NativeProvider {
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

    // Keep provider names distinct even when two services publish the same
    // model. Neither user labels nor credentials are persisted as provider IDs.
    // Codex rejects provider changes on resume. Model, key or window changes
    // on this same service must not change the provider identity.
    const QJsonArray identity{profile.id, profile.baseUrl};
    const auto digest = QCryptographicHash::hash(QJsonDocument(identity).toJson(QJsonDocument::Compact),
                                                QCryptographicHash::Sha256);
    const auto id = QStringLiteral("agentapp_") + QString::fromLatin1(digest.toHex());
    auto config = params.value("config").toObject();
    auto providers = config.value("model_providers").toObject();
    if ((params.contains("config") && !params.value("config").isObject()) ||
        (config.contains("model_providers") && !config.value("model_providers").isObject())) {
        error = QStringLiteral("原生模型配置格式无效。");
        return false;
    }
    QJsonObject provider{{"name", id}, {"base_url", profile.baseUrl}, {"wire_api", "responses"},
                         {"requires_openai_auth", false}, {"supports_websockets", false}};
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
