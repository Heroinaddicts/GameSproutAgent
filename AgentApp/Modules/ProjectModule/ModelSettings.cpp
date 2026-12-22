#include "ProjectModule.h"
#include "AgentStateFile.h"
#include "ModelCredentials.h"
#include "NativeCatalog.h"
#include "../Shared/ProjectFileAccess.h"

#include <QDir>
#include <QJsonArray>
#include <QSet>
#include <QTemporaryFile>
#include <limits>
#include <utility>

namespace {
void notifyModels(const QHash<quint64, std::function<void()>>& listeners) {
    for (const auto token : listeners.keys()) {
        const auto listener = listeners.value(token);
        if (listener) listener();
    }
}

AgentModelSettings builtins() {
    return {{
        {QStringLiteral("basalt"), QStringLiteral("本地 Basalt"), QStringLiteral("http://127.0.0.1:8082/v1"),
         QStringLiteral("qwen3.8-flash-next-basalt"), {}, 0},
        {QStringLiteral("strata"), QStringLiteral("本地 Strata"), QStringLiteral("http://127.0.0.1:8081/v1"),
         QStringLiteral("qwen3.8-flash-next"), {}, 0}
    }, QStringLiteral("basalt")};
}

bool validateSettings(AgentModelSettings& settings, QString& error) {
    QSet<QString> ids;
    for (qsizetype i = 0; i < settings.profiles.size(); ++i) {
        auto& profile = settings.profiles[i];
        error = profile.Validate();
        if (!error.isEmpty()) {
            const auto label = profile.name.isEmpty() ? QString::number(i + 1) : profile.name.simplified();
            error = QStringLiteral("配置「%1」：%2").arg(label, error);
            return false;
        }
        if (ids.contains(profile.id)) {
            error = QStringLiteral("模型配置标识重复，请重新添加该服务。");
            return false;
        }
        ids.insert(profile.id);
    }
    if (!ids.contains(settings.defaultId)) {
        error = QStringLiteral("请选择一个默认模型服务。");
        return false;
    }
    return true;
}

bool supportedFields(const QJsonObject& object, const QSet<QString>& fields) {
    for (auto it = object.constBegin(); it != object.constEnd(); ++it)
        if (!fields.contains(it.key())) return false;
    return true;
}

bool readSettings(const QString& path, AgentModelSettings& settings, bool& newer, QString& credentialFile, QString& error) {
    const QFileInfo metadata(path);
    if (ProjectFileAccess::isLink(metadata) || (metadata.exists() && !metadata.isFile())) {
        error = QStringLiteral("模型配置必须是数据目录中的普通文件。");
        return false;
    }
    // Only a missing configuration gets the first-run presets. A file that
    // disappears after this check must not change the selected service.
    if (!metadata.exists()) {
        settings = builtins();
        return true;
    }
    QJsonObject state;
    if (!AgentApp::StateFile::Load(path, state, error, std::numeric_limits<int>::max())) return false;
    const int version = state.value("version").toInt();
    newer = version > 2;
    if (version != 2) {
        error = newer ? QStringLiteral("模型配置来自更高版本，请升级 AgentApp 后编辑。")
                      : QStringLiteral("不支持旧版模型配置，请在模型设置中重新填写服务和凭据。");
        return false;
    }
    if (!supportedFields(state, {"version", "defaultId", "profiles", "credentialFile"}) ||
        !state.value("profiles").isArray()) {
        error = QStringLiteral("模型配置格式无效，请检查第 2 版服务配置。");
        return false;
    }
    AgentModelSettings result;
    result.defaultId = state.value("defaultId").toString();
    static const QSet<QString> fields{"id", "name", "baseUrl", "model", "contextWindow"};
    for (const QJsonValue value : state.value("profiles").toArray()) {
        const auto row = value.toObject();
        if (!value.isObject() || !supportedFields(row, fields)) {
            error = QStringLiteral("模型服务配置包含不支持的字段，请在模型设置中重新填写服务和凭据。");
            return false;
        }
        result.profiles.append({row.value("id").toString(), row.value("name").toString(),
                                row.value("baseUrl").toString(), row.value("model").toString(), {},
                                row.value("contextWindow").toInt(-1)});
    }
    const auto store = state.value("credentialFile");
    if (!store.isUndefined()) {
        QJsonObject keys;
        if (!ModelCredentials::Read(metadata.absolutePath(), store.toString(), keys, error)) return false;
        // Anonymous services have no entry. Every stored credential must bind to
        // exactly one current profile and its validated endpoint.
        for (auto& profile : result.profiles) {
            if (!keys.contains(profile.id)) continue;
            const auto entry = keys.take(profile.id).toObject();
            profile.apiKey = entry.value("key").toString();
            if (entry.size() != 2 || entry.value("baseUrl") != profile.baseUrl || profile.apiKey.isEmpty()) {
                error = QStringLiteral("保存的 API Key 无效或与服务地址不匹配，请在模型设置中重新填写。");
                return false;
            }
        }
        if (!keys.isEmpty()) {
            error = QStringLiteral("模型凭据与当前服务标识不匹配，请在模型设置中重新填写。");
            return false;
        }
    }
    // Endpoint security depends on the effective key. Validate after attaching
    // the exact saved credential so cold startup follows the same rules as save.
    if (!validateSettings(result, error)) return false;
    credentialFile = store.toString();
    settings = std::move(result);
    return true;
}
}

void ProjectModule::LoadModelSettings() {
    modelSettings_ = {};
    modelCredentialFile_.clear();
    modelSettingsError_.clear();
    modelSettingsNewer_ = false;
    modelCatalogError_.clear();
    if (!readSettings(QDir(dataDirectory_).filePath("model-services.json"), modelSettings_, modelSettingsNewer_,
                      modelCredentialFile_, modelCatalogError_)) {
        modelSettingsError_ = modelCatalogError_;
        return;
    }
}

void ProjectModule::SetCatalogConnection(ICodexAdapterModule* adapter) {
    nativeCatalog_.reset();
    modelSettingsError_ = modelCatalogError_;
    if (!pendingModels_.profiles.isEmpty()) {
        pendingModels_ = {};
        if (context_) Post(std::exchange(modelSave_, {}), QStringLiteral("连接已变化，无法确认模型设置，请重新核对。"));
        else modelSave_ = {};
    }
    if (!adapter) return;
    nativeCatalog_ = std::make_shared<NativeCatalog>(*adapter, [this](QString error) { CatalogConfirmed(error); });
    if (modelCatalogError_.isEmpty()) nativeCatalog_->Sync(modelSettings_,false);
}

void ProjectModule::CatalogConfirmed(QString error) {
    if (pendingModels_.profiles.isEmpty()) {
        modelSettingsError_ = error;
        return notifyModels(modelListeners_);
    }
    const auto finish = [this](QString failure, QString notice) {
        modelSettingsError_ = failure.isEmpty() ? notice : failure;
        pendingModels_ = {};
        Post(std::exchange(modelSave_, {}), failure);
        notifyModels(modelListeners_);
    };
    // The old public definitions are still needed if local persistence fails.
    // Retire only identities from the previously published profile set.
    const auto previous = modelSettings_;
    if (!error.isEmpty() || !PublishModelSettings(pendingModels_, error))
        return nativeCatalog_->Recheck([finish,error] { finish(error, {}); });
    nativeCatalog_->Published();
    nativeCatalog_->Retire(previous, namedEmpty_, [finish](QString notice) { finish({}, notice); });
}

AgentModelSettings ProjectModule::ModelSettings() const {
    return {modelSettings_.profiles, nativeCatalog_ ? nativeCatalog_->DefaultId(modelSettings_) : QString{}};
}

bool ProjectModule::ResolveModelProfile(const QString& id, AgentModelProfile& profile, QString& error) const {
    profile = {};
    error.clear();
    if (!modelCatalogError_.isEmpty()) {
        error = modelCatalogError_;
        return false;
    }
    if (!nativeCatalog_) {
        error = QStringLiteral("Codex 尚未连接，无法核对所选模型服务。");
        return false;
    }
    const auto selected = id.isEmpty() ? nativeCatalog_->DefaultId(modelSettings_) : id;
    if (selected.isEmpty()) {
        error = modelSettingsError_.isEmpty() ? QStringLiteral("Codex 尚未确认默认模型服务。") : modelSettingsError_;
        return false;
    }
    for (const auto& saved : modelSettings_.profiles) {
        if (saved.id != selected) continue;
        if (!nativeCatalog_->Confirmed(saved,error)) return false;
        profile = saved;
        return true;
    }
    error = QStringLiteral("此会话所选的模型配置已移除，请重新选择会话模型。");
    return false;
}

quint64 ProjectModule::SubscribeModelSettings(std::function<void()> listener) {
    modelListeners_.insert(++nextToken_, std::move(listener));
    return nextToken_;
}

void ProjectModule::ListModels(const QString& profileId, std::function<void(QJsonObject, QString)> done) {
    if (!done) return;
    const QFileInfo file(QDir(dataDirectory_).filePath("model-services.json"));
    if (profileId.isEmpty() || !file.isFile() || ProjectFileAccess::isLink(file))
        return done({},QStringLiteral("请先保存所选服务，再从 Codex 读取模型。"));
    AgentModelProfile profile;
    QString error;
    if (!ResolveModelProfile(profileId,profile,error)) return done({},error);
    if (!profile.apiKey.isEmpty())
        return done({},QStringLiteral("此服务使用会话专用密钥，Codex 模型目录无法使用该密钥。请手动填写模型 ID。"));
    if (!pendingModels_.profiles.isEmpty())
        return done({},QStringLiteral("正在核对服务设置，请保存完成后再读取。"));
    nativeCatalog_->ListModels(NativeProvider::ProviderId(profile),std::move(done));
}

bool ProjectModule::SaveModelSettings(const AgentModelSettings& settings, QString& error, Completion done) {
    error.clear();
    if (modelSettingsNewer_) {
        error = modelSettingsError_;
        return false;
    }
    auto next = settings;
    if (!validateSettings(next, error)) return false;
    if (!nativeCatalog_ || !adapter_ || !adapter_->Ready() || !pendingModels_.profiles.isEmpty()) {
        error = QStringLiteral("请等待 Codex 连接和当前保存完成后再试。");
        return false;
    }
    for (const auto& p : std::as_const(next.profiles)) {
        // Editing the URL of a configured service must never silently send
        // its stored bearer to a different endpoint, even under a new label.
        if (!p.apiKey.isEmpty()) {
            for (const auto& saved : std::as_const(modelSettings_.profiles)) {
                if (saved.id == p.id && saved.baseUrl != p.baseUrl && saved.apiKey == p.apiKey) {
                    error = QStringLiteral("服务地址已更改，请先清除原 API Key 或填写新服务的密钥。");
                    return false;
                }
            }
        }
    }
    pendingModels_ = std::move(next);
    modelSave_ = std::move(done);
    nativeCatalog_->Sync(pendingModels_,true);
    return true;
}

bool ProjectModule::PublishModelSettings(AgentModelSettings next, QString& error) {
    QJsonArray profiles;
    QJsonObject keys;
    for (const auto& p : std::as_const(next.profiles)) {
        QJsonObject row{{"id", p.id}, {"name", p.name}, {"baseUrl", p.baseUrl}, {"model", p.model},
                        {"contextWindow", p.contextWindow}};
        if (!p.apiKey.isEmpty())
            keys.insert(p.id, QJsonObject{{"baseUrl", p.baseUrl}, {"key", p.apiKey}});
        profiles.append(row);
    }
    const QDir directory(dataDirectory_);
    QJsonObject state{{"profiles", profiles}, {"defaultId", next.defaultId}};
    // Publish the credential file and profile selection together. A failed save leaves the prior pair intact.
    QTemporaryFile staged(directory.filePath("model-credentials-XXXXXX"));
    QString newFile;
    if (!keys.isEmpty()) {
        if (!ModelCredentials::Write(staged, keys, error)) return false;
        newFile = QFileInfo(staged.fileName()).fileName();
        state.insert("credentialFile", newFile);
    }
    if (!AgentApp::StateFile::Save(directory.filePath("model-services.json"), state, error, 2)) return false;
    staged.setAutoRemove(false);
    if (!modelCredentialFile_.isEmpty() && !QFile::remove(directory.filePath(modelCredentialFile_)))
        qWarning("Could not remove the superseded model credential file.");
    modelCredentialFile_ = newFile;
    modelSettings_ = std::move(next);
    modelCatalogError_.clear();
    modelSettingsError_.clear();
    return true;
}
