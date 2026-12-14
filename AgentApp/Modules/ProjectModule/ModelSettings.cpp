#include "ProjectModule.h"
#include "AgentStateFile.h"
#include "ModelCredentials.h"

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

bool readSettings(const QString& path, AgentModelSettings& settings, bool& newer, QString& credentialFile, QString& error) {
    QJsonObject state;
    if (!AgentApp::StateFile::Load(path, state, error, std::numeric_limits<int>::max())) return false;
    if (state.isEmpty()) return true;
    const int version = state.value("version").toInt();
    newer = version > 2;
    if (newer) {
        error = QStringLiteral("模型配置来自更高版本，请升级 AgentApp 后编辑。");
        return false;
    }
    AgentModelSettings result;
    result.defaultId = state.value("defaultId").toString();
    for (const QJsonValue value : state.value("profiles").toArray()) {
        const auto row = value.toObject();
        const auto legacyName = row.value(version == 1 ? "apiKeyEnv" : "legacyKeyEnv");
        static const QRegularExpression envName(QStringLiteral(R"(\A[A-Za-z_][A-Za-z0-9_]*\z)"));
        const auto ref = legacyName.toString().trimmed();
        if ((!legacyName.isUndefined() && !legacyName.isString()) || (!ref.isEmpty() && !envName.match(ref).hasMatch())) {
            error = QStringLiteral("旧模型凭据配置无法识别。");
            return false;
        }
        const auto tokens = [&row](const QString& key) {
            const auto value = row.value(key);
            return value.isUndefined() ? 0 : value.toInt(-1);
        };
        result.profiles.append({row.value("id").toString(), row.value("name").toString(),
                                row.value("baseUrl").toString(), row.value("model").toString(), {},
                                tokens("contextWindow"), ref,
                                !ref.isEmpty() && (version == 1 || row.value("legacyKeyPending").toBool()),
                                tokens("maxOutputTokens"), tokens("outputBudgetTokens"),
                                tokens("taskBudgetFen"), tokens("dailyBudgetFen"),
                                row.contains("retryLimit") ? row.value("retryLimit").toInt(-2) : -1});
    }
    if (!validateSettings(result, error)) return false;
    settings = std::move(result);
    const auto store = state.value("credentialFile");
    if (!store.isUndefined() && !store.isString()) {
        error = QStringLiteral("模型凭据索引无效。");
        return false;
    }
    QJsonObject keys;
    if (!ModelCredentials::Read(QFileInfo(path).absolutePath(), store.toString(), keys, error)) return false;
    credentialFile = store.toString();
    for (auto& profile : settings.profiles) {
        if (keys.contains(profile.id)) {
            const auto entry = keys.value(profile.id).toObject();
            if (entry.value("baseUrl") != profile.baseUrl || !entry.value("key").isString()) {
                error = QStringLiteral("保存的 API Key 与服务地址不匹配，请重新填写。");
                return false;
            }
            profile.apiKey = entry.value("key").toString();
        } else if (profile.legacyKeyPending) {
            profile.apiKey = qEnvironmentVariable(profile.apiKeyEnv.toLatin1().constData());
        }
        if (!profile.apiKey.isEmpty()) profile.legacyKeyPending = false;
    }
    return validateSettings(settings, error);
}

// A URL override is independent of the stored default. Never attach that default's key
// to another host. Preserve the original model inference for scripts specifying only a URL.
AgentModelProfile environmentEndpoint(const QString& endpoint) {
    AgentModelProfile result{QStringLiteral("environment"), QStringLiteral("启动环境"), endpoint,
                             QStringLiteral("qwen3.8-flash-next"), {}, 0};
    const QUrl url(endpoint);
    if (url.scheme() == "http" && (url.host() == "127.0.0.1" || url.host() == "localhost" || url.host() == "::1") &&
        (url.path() == "/v1" || url.path() == "/v1/") && (url.port() == 8081 || url.port() == 8082)) {
        const auto defaults = builtins();
        result.model = defaults.profiles.at(url.port() == 8082 ? 0 : 1).model;
    }
    return result;
}
}

void ProjectModule::LoadModelSettings() {
    modelSettings_ = builtins();
    activeModel_ = {};
    modelSettingsError_.clear();
    modelSettingsNewer_ = false;
    modelEnvironmentOverride_ = qEnvironmentVariableIsSet("AGENTAPP_QWEN_BASE_URL") ||
                                qEnvironmentVariableIsSet("AGENTAPP_QWEN_MODEL");
    modelCatalogError_.clear();
    if (!readSettings(QDir(dataDirectory_).filePath("model-services.json"), modelSettings_, modelSettingsNewer_,
                      modelCredentialFile_, modelCatalogError_)) {
        modelSettingsError_ = modelCatalogError_;
        return;
    }
    AgentModelProfile selected;
    for (const auto& profile : std::as_const(modelSettings_.profiles)) {
        if (profile.id == modelSettings_.defaultId) selected = profile;
    }
    if (qEnvironmentVariableIsSet("AGENTAPP_QWEN_BASE_URL"))
        selected = environmentEndpoint(qEnvironmentVariable("AGENTAPP_QWEN_BASE_URL"));
    if (qEnvironmentVariableIsSet("AGENTAPP_QWEN_MODEL")) {
        const auto overrideModel = qEnvironmentVariable("AGENTAPP_QWEN_MODEL");
        if (selected.model != overrideModel) {
            selected.contextWindow = 0;
            selected.maxOutputTokens = 0;
        }
        selected.model = overrideModel;
    }
    modelSettingsError_ = validate(selected);
    if (modelSettingsError_.isEmpty() && selected.legacyKeyPending)
        modelSettingsError_ = QStringLiteral("旧配置中的密钥未设置，请在模型设置中直接填写 API Key。");
    if (modelSettingsError_.isEmpty()) activeModel_ = std::move(selected);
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
        if (saved.legacyKeyPending) {
            error = QStringLiteral("请在模型设置中为「%1」填写 API Key。").arg(saved.name);
            return false;
        }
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
        if (!p.apiKeyEnv.isEmpty()) row.insert("legacyKeyEnv", p.apiKeyEnv);
        if (p.legacyKeyPending && p.apiKey.isEmpty()) row.insert("legacyKeyPending", true);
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
