#include "ProjectModule.h"
#include "AgentStateFile.h"
#include "ModelCredentials.h"
#include "../Shared/ProjectFileAccess.h"

#include <QDir>
#include <QJsonArray>
#include <QRegularExpression>
#include <QTemporaryFile>
#include <QUrl>
#include <limits>
#include <utility>

namespace {
AgentModelSettings builtins() {
    return {{
        {QStringLiteral("basalt"), QStringLiteral("本地 Basalt"), QStringLiteral("http://127.0.0.1:8082/v1"),
         QStringLiteral("qwen3.8-flash-next-basalt"), {}, 0},
        {QStringLiteral("strata"), QStringLiteral("本地 Strata"), QStringLiteral("http://127.0.0.1:8081/v1"),
         QStringLiteral("qwen3.8-flash-next"), {}, 0}
    }, QStringLiteral("basalt")};
}

QString validate(AgentModelProfile& profile) {
    profile.id = profile.id.trimmed();
    profile.name = profile.name.trimmed();
    profile.model = profile.model.trimmed();
    static const QRegularExpression control(QStringLiteral("[\\x00-\\x1F\\x7F]"));
    if (profile.id.isEmpty() || profile.name.isEmpty() || profile.model.isEmpty() ||
        profile.id.contains(control) || profile.name.contains(control) || profile.model.contains(control))
        return QStringLiteral("请填写服务名称和模型 ID，且标识中不能含控制字符。");
    const QUrl url(profile.baseUrl.trimmed(), QUrl::StrictMode);
    if (!url.isValid() || (url.scheme() != "https" && url.scheme() != "http") || url.host().isEmpty() ||
        url.authority().contains('@') || url.hasQuery() || url.hasFragment() || url.port() == 0)
        return QStringLiteral("基础 URL 需要有效的 HTTP 或 HTTPS 地址，不含用户信息、查询参数或片段。");
    profile.baseUrl = url.adjusted(QUrl::StripTrailingSlash).toString(QUrl::FullyEncoded);
    if (!profile.HasValidApiKey())
        return QStringLiteral("API Key 含空白或无效字符，请重新粘贴。");
    if (profile.contextWindow < 0)
        return QStringLiteral("上下文窗口应为非负整数，0 表示自动。");
    if (profile.maxOutputTokens < 0)
        return QStringLiteral("单次最大输出应为非负整数，0 表示自动。");
    if (profile.outputBudgetTokens < 0)
        return QStringLiteral("单次输出预算应为非负整数，0 表示自动。");
    if (profile.taskBudgetFen < 0 || profile.dailyBudgetFen < 0)
        return QStringLiteral("费用上限不能为负数，0 表示不限。");
    if ((profile.taskBudgetFen || profile.dailyBudgetFen) && !profile.HasDeepSeekPricing())
        return QStringLiteral("仅 DeepSeek 官方 Flash 和 Pro 模型支持人民币费用上限。");
    if (profile.retryLimit < -1)
        return QStringLiteral("重试次数应为非负整数，或选择系统默认。");
    return {};
}

bool validateSettings(AgentModelSettings& settings, QString& error) {
    QSet<QString> ids;
    for (qsizetype i = 0; i < settings.profiles.size(); ++i) {
        auto& profile = settings.profiles[i];
        error = validate(profile);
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
    static const QSet<QString> fields{"id", "name", "baseUrl", "model", "contextWindow", "maxOutputTokens",
                                      "outputBudgetTokens", "taskBudgetFen", "dailyBudgetFen", "retryLimit"};
    for (const QJsonValue value : state.value("profiles").toArray()) {
        const auto row = value.toObject();
        if (!value.isObject() || !supportedFields(row, fields)) {
            error = QStringLiteral("模型服务配置包含不支持的字段，请在模型设置中重新填写服务和凭据。");
            return false;
        }
        const auto tokens = [&row](const QString& key) {
            const auto value = row.value(key);
            return value.isUndefined() ? 0 : value.toInt(-1);
        };
        result.profiles.append({row.value("id").toString(), row.value("name").toString(),
                                row.value("baseUrl").toString(), row.value("model").toString(), {},
                                tokens("contextWindow"), tokens("maxOutputTokens"), tokens("outputBudgetTokens"),
                                tokens("taskBudgetFen"), tokens("dailyBudgetFen"),
                                row.contains("retryLimit") ? row.value("retryLimit").toInt(-2) : -1});
    }
    if (!validateSettings(result, error)) return false;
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
            if (entry.size() != 2 || entry.value("baseUrl") != profile.baseUrl ||
                profile.apiKey.isEmpty() || !profile.HasValidApiKey()) {
                error = QStringLiteral("保存的 API Key 无效或与服务地址不匹配，请在模型设置中重新填写。");
                return false;
            }
        }
        if (!keys.isEmpty()) {
            error = QStringLiteral("模型凭据与当前服务标识不匹配，请在模型设置中重新填写。");
            return false;
        }
        credentialFile = store.toString();
    }
    settings = std::move(result);
    return true;
}
}

void ProjectModule::LoadModelSettings() {
    modelSettings_ = {};
    activeModel_ = {};
    modelCredentialFile_.clear();
    modelSettingsError_.clear();
    modelSettingsNewer_ = false;
    modelCatalogError_.clear();
    if (!readSettings(QDir(dataDirectory_).filePath("model-services.json"), modelSettings_, modelSettingsNewer_,
                      modelCredentialFile_, modelCatalogError_)) {
        modelSettingsError_ = modelCatalogError_;
        return;
    }
    ResolveModelProfile(modelSettings_.defaultId, activeModel_, modelSettingsError_);
}

bool ProjectModule::ResolveModelProfile(const QString& id, AgentModelProfile& profile, QString& error) const {
    profile = {};
    error.clear();
    if (id.isEmpty()) {
        error = modelSettingsError_;
        if (!error.isEmpty()) return false;
        profile = activeModel_;
        return true;
    }
    if (!modelCatalogError_.isEmpty()) {
        error = modelCatalogError_;
        return false;
    }
    for (const auto& saved : modelSettings_.profiles) {
        if (saved.id != id) continue;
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

bool ProjectModule::SaveModelSettings(const AgentModelSettings& settings, QString& error) {
    if (modelSettingsNewer_) {
        error = modelSettingsError_;
        return false;
    }
    auto next = settings;
    if (!validateSettings(next, error)) return false;
    QJsonArray profiles;
    QJsonObject keys;
    for (const auto& p : std::as_const(next.profiles)) {
        QJsonObject row{{"id", p.id}, {"name", p.name}, {"baseUrl", p.baseUrl}, {"model", p.model},
                        {"contextWindow", p.contextWindow}, {"maxOutputTokens", p.maxOutputTokens},
                        {"outputBudgetTokens", p.outputBudgetTokens}};
        if (p.taskBudgetFen) row.insert("taskBudgetFen", p.taskBudgetFen);
        if (p.dailyBudgetFen) row.insert("dailyBudgetFen", p.dailyBudgetFen);
        if (p.retryLimit >= 0) row.insert("retryLimit", p.retryLimit);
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
    for (const auto token : modelListeners_.keys()) {
        const auto listener = modelListeners_.value(token);
        if (listener) listener();
    }
    return true;
}
