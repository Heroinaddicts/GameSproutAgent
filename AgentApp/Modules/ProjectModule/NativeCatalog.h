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
        // Even a local-only edit must observe the current native selection.
        // Reuse verified connections, never a previous save acknowledgement.
        endpoints_ = std::move(endpoints);
        staging_ = selectDefault;
        if (!staging_) savedEndpoints_ = endpoints_;
        requested_ = std::move(selected);
        selectDefault_ = selectDefault;
        error_.clear();
        ++revision_;
        if (!busy_) Read(Stage::Inspect);
    }

    void Published() {
        savedEndpoints_ = endpoints_;
        staging_ = false;
        ConfirmSaved(true);
    }

    // A failed save may still have reached the native user layer. Reconcile
    // only the saved identities and never write the old default back.
    void Recheck(std::function<void()> done) {
        staging_ = false;
        endpoints_ = savedEndpoints_;
        adapter_.Request("modelProvider/list",{},[weak = weak_from_this(),done = std::move(done)]
                         (QJsonObject result,QString error) {
            if (const auto self = weak.lock()) {
                self->Observe(error.isEmpty() ? result : QJsonObject{}, true);
                done();
            }
        });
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
        query->revision = revision_;
        query->done = std::move(done);
        // Unlike thread/start, model/list accepts no per-thread overrides.
        // Verify the named provider immediately before allowing discovery.
        adapter_.Request("modelProvider/list",{},[weak = weak_from_this(),query](QJsonObject result,QString error) {
            const auto self = weak.lock();
            if (!self || self->revision_ != query->revision || !error.isEmpty())
                return query->done({},QStringLiteral("无法确认服务目录，请重新读取。"));
            const auto previous = self->confirmed_;
            const auto selected = self->defaultProvider_;
            self->Observe(result,false);
            if (self->confirmed_ != previous || self->defaultProvider_ != selected) {
                self->error_ = QStringLiteral("Codex 服务目录已变化，请重新核对服务设置。");
                self->changed_(self->error_);
            }
            if (self->revision_ != query->revision || !self->confirmed_.contains(query->provider))
                return query->done({},QStringLiteral("无法唯一确认所选服务的地址和鉴权，未查询模型。"));
            query->isDefault = self->defaultProvider_ == query->provider;
            self->Page(query,{});
        });
    }

    void Retire(const AgentModelSettings& previous, const QStringList& hints, Changed done) {
        auto cleanup = std::make_shared<Cleanup>();
        cleanup->done = std::move(done);
        for (const auto& profile : previous.profiles) {
            const auto id = NativeProvider::ProviderId(profile);
            if (endpoints_.contains(id) || !published_.contains(id)) continue;
            if (editable_.value(id) == profile.baseUrl && id != defaultProvider_)
                cleanup->unused.insert(id, profile.baseUrl);
            else cleanup->kept = true;
        }
        if (cleanup->unused.isEmpty()) return cleanup->finish();
        cleanup->threads = hints;
        CheckLoaded(cleanup);
    }

private:
    // Public definitions are never selected for deletion by prefix. Require
    // both the previous local identity and the exact unmodified user layer.
    struct Cleanup {
        Changed done;
        QMap<QString, QString> unused;
        QStringList threads;
        QSet<QString> cursors;
        bool kept = false;

        void finish(bool verified = true) const {
            done(verified && !kept ? QString{} :
                QStringLiteral("新设置已保存。旧服务仍被引用或无法安全核对，未确认全部清理。"));
        }
    };
    using Sweep = std::shared_ptr<Cleanup>;

    void CheckLoaded(const Sweep& job, const QString& cursor = {}) {
        QJsonObject params{{"limit",100}};
        if (!cursor.isEmpty()) params["cursor"] = cursor;
        adapter_.Request("thread/loaded/list",params,[weak = weak_from_this(),job](QJsonObject page,QString error) {
            const auto self = weak.lock();
            if (!self) return;
            if (!error.isEmpty() || !page["data"].isArray()) return job->finish(false);
            for (const auto& value : page["data"].toArray()) {
                if (value.toString().isEmpty()) return job->finish(false);
                job->threads.append(value.toString());
            }
            if (!page["nextCursor"].isNull()) {
                const auto next = page["nextCursor"].toString();
                if (next.isEmpty() || job->cursors.contains(next)) return job->finish(false);
                job->cursors.insert(next);
                return self->CheckLoaded(job,next);
            }
            job->threads.removeDuplicates();
            self->CheckBound(job);
        });
    }

    void CheckBound(const Sweep& job) {
        if (job->unused.isEmpty()) return job->finish();
        if (job->threads.isEmpty()) return CheckHistory(job,job->unused.keys(),false);
        const auto id = job->threads.takeLast();
        adapter_.Request("thread/read",{{"threadId",id},{"includeTurns",false}},
            [weak = weak_from_this(),job,id](QJsonObject result,QString error) {
                const auto self = weak.lock();
                if (!self) return;
                const auto row = result["thread"].toObject();
                const auto provider = row["modelProvider"].toString();
                if (!error.isEmpty() || row["id"] != id || provider.isEmpty()) return job->finish(false);
                if (job->unused.remove(provider)) job->kept = true;
                self->CheckBound(job);
            });
    }

    void CheckHistory(const Sweep& job, QStringList ids, bool archived) {
        if (job->unused.isEmpty()) return job->finish();
        if (ids.isEmpty()) return CheckLayer(job);
        const auto id = ids.last();
        const QJsonArray sources{"cli","vscode","exec","appServer","subAgent","subAgentReview",
                                 "subAgentCompact","subAgentThreadSpawn","subAgentOther","unknown"};
        adapter_.Request("thread/list",{{"modelProviders",QJsonArray{id}},{"archived",archived},
                                       {"sourceKinds",sources},{"limit",1}},
            [weak = weak_from_this(),job,ids = std::move(ids),archived](QJsonObject page,QString error) mutable {
                const auto self = weak.lock();
                if (!self) return;
                if (!error.isEmpty() || !page["data"].isArray() || !page["data"].toArray().isEmpty()
                    || !page["nextCursor"].isNull()) {
                    job->unused.remove(ids.last());
                    job->kept = true;
                } else if (!archived) return self->CheckHistory(job,std::move(ids),true);
                ids.removeLast();
                self->CheckHistory(job,std::move(ids),false);
            });
    }

    void CheckLayer(const Sweep& job) {
        adapter_.Request("config/read",{{"includeLayers",true}},[weak = weak_from_this(),job](QJsonObject result,QString error) {
            const auto self = weak.lock();
            if (!self) return;
            if (!error.isEmpty() || !result["layers"].isArray()) return job->finish(false);
            QString version;
            QJsonObject definitions;
            for (const auto& value : result["layers"].toArray()) {
                const auto layer = value.toObject();
                const auto name = layer["name"].toObject();
                const auto config = layer["config"].toObject();
                if (name.isEmpty() || !layer["config"].isObject()) return job->finish(false);
                const auto providers = config["model_providers"].toObject();
                if (job->unused.remove(config["model_provider"].toString())) job->kept = true;
                if (name["type"] == "user" && name["profile"].isNull()) {
                    if (!version.isEmpty() || layer["version"].toString().isEmpty()) return job->finish(false);
                    version = layer["version"].toString();
                    definitions = providers;
                } else {
                    for (const auto& key : providers.keys())
                        if (job->unused.remove(key)) job->kept = true;
                }
            }
            QJsonArray edits;
            for (const auto& id : job->unused.keys()) {
                if (definitions[id].toObject() != NativeProvider::PublicDefinition(id,job->unused[id])) {
                    job->unused.remove(id);
                    job->kept = true;
                    continue;
                }
                edits.append(QJsonObject{{"keyPath","model_providers." + id},{"mergeStrategy","replace"},
                                         {"value",QJsonValue::Null}});
            }
            if (edits.isEmpty()) return job->finish();
            self->adapter_.Request("config/batchWrite",{{"edits",edits},{"expectedVersion",version}},
                [weak,job](QJsonObject write,QString issue) {
                    const auto current = weak.lock();
                    if (!current) return;
                    if (!issue.isEmpty() || !validWrite(write)) return job->finish(false);
                    current->adapter_.Request("modelProvider/list",{},[weak,job](QJsonObject read,QString failure) {
                        const auto catalog = weak.lock();
                        if (!catalog) return;
                        catalog->Observe(failure.isEmpty() ? read : QJsonObject{},false);
                        if (catalog->defaultProvider_.isEmpty() || catalog->confirmed_.size() != catalog->savedEndpoints_.size())
                            return job->finish(false);
                        for (const auto& row : read["data"].toArray())
                            if (job->unused.contains(row.toObject()["id"].toString())) return job->finish(false);
                        job->finish();
                    });
                });
        });
    }

    struct Query {
        QString provider;
        quint64 revision = 0;
        bool isDefault = false;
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
            if (!self || self->revision_ != query->revision || !self->confirmed_.contains(query->provider))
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
            if (!query->isDefault || self->defaultProvider_ != query->provider)
                return query->done({{"data",query->rows}},{});
            // The capabilities RPC has no provider parameter. Do not attribute
            // its response to any other service, even across a default change.
            self->adapter_.Request("modelProvider/capabilities/read",{},
                [weak,query](QJsonObject caps,QString failure) {
                    const auto current = weak.lock();
                    if (!current || current->revision_ != query->revision || !current->confirmed_.contains(query->provider))
                        return query->done({},QStringLiteral("服务或连接已变化，请重新读取。"));
                    QJsonObject reply{{"data",query->rows}};
                    if (failure.isEmpty() && current->defaultProvider_ == query->provider &&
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
    QMap<QString,QString> endpoints_, savedEndpoints_, available_;
    QMap<QString,QString> editable_;
    QSet<QString> confirmed_, published_;
    QString requested_, defaultProvider_, observedDefault_, error_;
    quint64 revision_ = 0;
    bool busy_ = false, selectDefault_ = false, staging_ = false;

    static bool publicService(const QJsonObject& row, const QString& id) {
        const auto settings = row["settings"].toObject();
        return row["name"] == id && settings["type"] == "customGateway"
            && settings["auth"].toObject() == QJsonObject{{"mode","none"}};
    }

    static bool validWrite(const QJsonObject& result) {
        const auto overridden = result["overriddenMetadata"];
        return result["status"] == "ok" && (overridden.isUndefined() || overridden.isNull());
    }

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
            if (!validWrite(result))
                return self->Finish(QStringLiteral("Codex 未确认模型服务设置，请检查配置权限。"));
            self->Read(stage);
        });
    }

    void Read(Stage stage) { Request("modelProvider/list",{},stage,false); }

    QSet<QString> Matches(const QMap<QString,QString>& endpoints) const {
        QSet<QString> matched;
        for (auto it = endpoints.cbegin(); it != endpoints.cend(); ++it)
            if (available_.value(it.key()) == it.value()) matched.insert(it.key());
        return matched;
    }

    void ConfirmSaved(bool adoptDefault) {
        confirmed_ = Matches(savedEndpoints_);
        if (adoptDefault) defaultProvider_ = observedDefault_;
        if (defaultProvider_ != observedDefault_ || !confirmed_.contains(defaultProvider_))
            defaultProvider_.clear();
    }

    // All catalog readbacks share the same identity, address and auth check.
    // An incidental lookup may revoke a default, never select another one.
    void Observe(const QJsonObject& result, bool adoptDefault) {
        observedDefault_ = result["defaultProviderId"].toString();
        published_.clear();
        editable_.clear();
        available_.clear();
        for (const auto& value : result["data"].toArray()) {
            const auto row = value.toObject();
            const auto id = row.value("id").toString();
            if (published_.contains(id)) {
                editable_.remove(id);
                available_.remove(id);
                continue;
            }
            published_.insert(id);
            if (!publicService(row,id)) continue;
            if (row["canEdit"] == true) editable_.insert(id,row["baseUrl"].toString());
            available_.insert(id,row["baseUrl"].toString());
        }
        ConfirmSaved(adoptDefault);
    }

    void Check(const QJsonObject& result, Stage stage) {
        Observe(result,!staging_);
        if (!result.value("data").isArray() || observedDefault_.isEmpty())
            return Finish(QStringLiteral("Codex 服务目录响应不完整，无法核对模型服务。"));
        const auto rows = result.value("data").toArray();
        const auto matched = Matches(endpoints_);
        qsizetype seen = 0;
        for (auto it = endpoints_.cbegin(); it != endpoints_.cend(); ++it)
            if (published_.contains(it.key())) ++seen;
        // Never replace an existing conflicting identity, adopt an external
        // auth source or touch entries outside the selected profile set.
        const auto active = observedDefault_;
        if (selectDefault_ && (matched.size() != seen
            || (stage != Stage::Inspect && matched.size() != endpoints_.size())))
            return Finish(QStringLiteral("服务目录与请求的配置不一致，未确认保存。"));
        if (stage == Stage::Inspect) {
            // Only a pristine native catalog may be initialized automatically.
            // An unrelated or unrecognized selection requires an explicit save.
            if (rows.size() == 1 && !seen) {
                const auto initial = rows.first().toObject();
                if (initial["id"] == active && initial["settings"].toObject()["type"] == "openai" &&
                    initial["baseUrl"].isNull()) selectDefault_ = true;
            }
            QJsonArray edits;
            for (auto it = endpoints_.cbegin(); it != endpoints_.cend(); ++it) {
                if (published_.contains(it.key())) continue;
                edits.append(QJsonObject{{"keyPath", QStringLiteral("model_providers.") + it.key()},
                                         {"mergeStrategy","replace"},
                                         {"value", NativeProvider::PublicDefinition(it.key(),it.value())}});
            }
            if (!edits.isEmpty())
                return Request("config/batchWrite",{{"edits",edits}},Stage::Registered,true);
        }
        if (selectDefault_ && active != requested_) {
            if (matched.contains(requested_) && stage != Stage::Selected &&
                result.value("canChangeDefault") == QJsonValue(true)) {
                defaultProvider_.clear();
                return Request("modelProvider/default/set",{{"providerId",requested_}},Stage::Selected,true);
            }
            return Finish(QStringLiteral("Codex 未确认请求的默认服务，请明确选择已核实的模型服务。"));
        }
        if (!matched.contains(active))
            return Finish(QStringLiteral("Codex 的默认服务未绑定到可用配置，请明确选择已核实的模型服务。"));
        if (matched.size() != endpoints_.size())
            return Finish(QStringLiteral("部分 Codex 模型服务与已保存设置不一致，已停用未核实的服务。"));
        Finish({});
    }
};
