#pragma once

#include "ICodexAdapterModule.h"
#include "../Shared/NativeProvider.h"

#include <QMap>
#include <QSet>
#include <functional>
#include <memory>
#include <utility>

// One connection owns one set of verified public provider identities. A
// destroyed connection cannot publish a late result to its successor.
class NativeCatalog final : public std::enable_shared_from_this<NativeCatalog> {
public:
    using Changed = std::function<void(const QString&)>;
    NativeCatalog(ICodexAdapterModule& adapter, Changed changed)
        : adapter_(adapter), changed_(std::move(changed)) {}

    void Sync(const AgentModelSettings& settings, bool selectDefault) {
        QMap<QString,QString> endpoints;
        QString selected;
        for (const auto& profile : settings.profiles) {
            const auto id = NativeProvider::ProviderId(profile);
            endpoints.insert(id, profile.baseUrl);
            if (profile.id == settings.defaultId) selected = id;
        }
        // Key, model, label and window changes belong to individual threads.
        if (endpoints == endpoints_ && selected == defaultProvider_ && error_.isEmpty()) return;
        defaultProvider_.clear();
        endpoints_ = std::move(endpoints);
        requested_ = std::move(selected);
        selectDefault_ = selectDefault;
        confirmed_.removeIf([this](const QString& id) { return !endpoints_.contains(id); });
        error_.clear();
        ++revision_;
        if (!busy_) Read(Stage::Inspect);
    }

    QString DefaultId(const AgentModelSettings& settings) const {
        if (!defaultProvider_.isEmpty())
            for (const auto& profile : settings.profiles)
                if (NativeProvider::ProviderId(profile) == defaultProvider_) return profile.id;
        return {};
    }

    bool Confirmed(const AgentModelProfile& profile, QString& error) const {
        // Changing the desktop default does not revoke a running thread's
        // already verified, explicit provider binding.
        if (confirmed_.contains(NativeProvider::ProviderId(profile))) return true;
        error = error_.isEmpty() ? QStringLiteral("Codex 正在核对模型服务，请稍后再试。") : error_;
        return false;
    }

    void ListModels(const QString& provider, ICodexAdapterModule::Reply done) {
        auto query = std::make_shared<Query>();
        query->provider = provider;
        query->done = std::move(done);
        Page(query,{});
    }

private:
    struct Query {
        QString provider;
        QSet<QString> cursors, models;
        QJsonArray rows;
        ICodexAdapterModule::Reply done;
    };

    // This path is separate from Sync. Only a user-initiated lookup can
    // request model/list, which can perform online discovery on a cache miss.
    void Page(const std::shared_ptr<Query>& query, const QString& cursor) {
        QJsonObject params{{"modelProvider",query->provider},{"limit",100}};
        if (!cursor.isEmpty()) params.insert("cursor",cursor);
        adapter_.Request("model/list",params,[weak = weak_from_this(),query](QJsonObject result,QString error) {
            const auto self = weak.lock();
            if (!self || !self->confirmed_.contains(query->provider))
                return query->done({},QStringLiteral("服务或连接已变化，请重新读取。"));
            const auto data = result.value("data");
            if (!error.isEmpty() || !data.isArray())
                return query->done({},QStringLiteral("Codex 无法读取此服务的模型，仍可手动输入模型 ID。"));
            for (const auto& item : data.toArray()) {
                const auto row = item.toObject();
                const auto model = row.value("model").toString();
                if (model.trimmed().isEmpty() || query->models.contains(model)) continue;
                query->models.insert(model);
                query->rows.append(QJsonObject{{"model",model},{"displayName",row.value("displayName").toString()}});
            }
            const auto next = result.value("nextCursor");
            if (!next.isNull() && !next.isUndefined()) {
                const auto token = next.toString();
                if (token.isEmpty() || query->cursors.contains(token))
                    return query->done({},QStringLiteral("Codex 模型目录的分页标识无效。"));
                query->cursors.insert(token);
                return self->Page(query,token);
            }
            if (self->defaultProvider_ != query->provider)
                return query->done({{"data",query->rows}},{});
            // The capabilities RPC has no provider parameter. Do not attribute
            // its response to any other service, even across a default change.
            self->adapter_.Request("modelProvider/capabilities/read",{},
                [weak,query,revision = self->revision_](QJsonObject caps,QString failure) {
                    const auto current = weak.lock();
                    if (!current || !current->confirmed_.contains(query->provider))
                        return query->done({},QStringLiteral("服务或连接已变化，请重新读取。"));
                    QJsonObject reply{{"data",query->rows}};
                    if (failure.isEmpty() && current->revision_ == revision &&
                        caps.value("imageGeneration").isBool() && caps.value("webSearch").isBool())
                        reply.insert("defaultCapabilities",QJsonObject{{"imageGeneration",caps.value("imageGeneration")},
                                                                      {"webSearch",caps.value("webSearch")}});
                    query->done(reply,{});
                });
        });
    }

    enum class Stage { Inspect, Registered, Selected };
    ICodexAdapterModule& adapter_;
    Changed changed_;
    QMap<QString,QString> endpoints_;
    QSet<QString> confirmed_;
    QString requested_, defaultProvider_, error_;
    quint64 revision_ = 0;
    bool busy_ = false, selectDefault_ = false;

    void Finish(const QString& error) {
        busy_ = false;
        error_ = error;
        changed_(error_);
    }

    // Serialize edits to the same native user layer. If a save supersedes an
    // outstanding RPC, verify the latest selection before any further writes.
    void Request(const QString& method, const QJsonObject& params, Stage stage, bool write) {
        busy_ = true;
        adapter_.Request(method,params,[weak = weak_from_this(), rev = revision_, stage, write]
                         (QJsonObject result, QString error) {
            const auto self = weak.lock();
            if (!self) return;
            if (rev != self->revision_) return self->Read(Stage::Inspect);
            if (!error.isEmpty())
                return self->Finish(QStringLiteral("无法同步 Codex 模型服务目录，请检查连接和服务设置。"));
            if (!write) return self->Check(result,stage);
            const auto overrideInfo = result.value("overriddenMetadata");
            if (result.value("status") != "ok" || (!overrideInfo.isUndefined() && !overrideInfo.isNull()))
                return self->Finish(QStringLiteral("Codex 未确认模型服务设置，请检查配置权限。"));
            self->Read(stage);
        });
    }

    void Read(Stage stage) { Request("modelProvider/list",{},stage,false); }

    void Check(const QJsonObject& result, Stage stage) {
        if (!result.value("data").isArray() || result.value("defaultProviderId").toString().isEmpty())
            return Finish(QStringLiteral("Codex 服务目录响应不完整，无法核对模型服务。"));
        const auto rows = result.value("data").toArray();
        QSet<QString> seen;
        QSet<QString> matched;
        for (const auto& value : rows) {
            const auto row = value.toObject();
            const auto id = row.value("id").toString();
            if (!endpoints_.contains(id)) continue;
            if (seen.contains(id)) {
                matched.remove(id);
                continue;
            }
            seen.insert(id);
            const auto settings = row.value("settings").toObject();
            if (row.value("name") == id && row.value("baseUrl") == endpoints_.value(id) &&
                settings.value("type") == "customGateway" &&
                settings.value("auth").toObject() == QJsonObject{{"mode","none"}})
                matched.insert(id);
        }
        // Never replace an existing conflicting identity, adopt an external
        // auth source or touch entries outside the selected profile set.
        const auto active = result.value("defaultProviderId").toString();
        confirmed_ = matched;
        if (stage == Stage::Inspect) {
            // Only a pristine native catalog may be initialized automatically.
            // An unrelated or unrecognized selection requires an explicit save.
            if (rows.size() == 1 && seen.isEmpty()) {
                const auto initial = rows.first().toObject();
                if (initial["id"] == active && initial["settings"].toObject()["type"] == "openai" &&
                    initial["baseUrl"].isNull()) selectDefault_ = true;
            }
            QJsonArray edits;
            for (auto it = endpoints_.cbegin(); it != endpoints_.cend(); ++it) {
                if (seen.contains(it.key())) continue;
                edits.append(QJsonObject{{"keyPath", QStringLiteral("model_providers.") + it.key()},
                                         {"mergeStrategy","replace"},
                                         {"value", NativeProvider::PublicDefinition(it.key(),it.value())}});
            }
            if (!edits.isEmpty())
                return Request("config/batchWrite",{{"edits",edits}},Stage::Registered,true);
        }
        if (selectDefault_ && active != requested_) {
            if (matched.contains(requested_) && stage != Stage::Selected &&
                result.value("canChangeDefault") == QJsonValue(true))
                return Request("modelProvider/default/set",{{"providerId",requested_}},Stage::Selected,true);
            return Finish(QStringLiteral("Codex 未确认请求的默认服务，请明确选择已核实的模型服务。"));
        }
        if (!matched.contains(active))
            return Finish(QStringLiteral("Codex 的默认服务未绑定到可用配置，请明确选择已核实的模型服务。"));
        defaultProvider_ = active;
        if (confirmed_.size() != endpoints_.size())
            return Finish(QStringLiteral("部分 Codex 模型服务与已保存设置不一致，已停用未核实的服务。"));
        Finish({});
    }
};
