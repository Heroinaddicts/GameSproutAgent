#include "AgentLauncherApi.h"
#include "IModelSettings.h"
#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QDialog>
#include <QDoubleSpinBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMainWindow>
#include <QPointer>
#include <QPushButton>
#include <QSpinBox>
#include <QUrl>
#include <cstdio>
#include <stdexcept>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <dpapi.h>
#endif

namespace {
void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

template<class T> T* control(QWidget* host, const char* name) {
    auto* found = host->findChild<T*>(name);
    require(found != nullptr, name);
    return found;
}

QByteArray savedFile() {
    QFile file(QDir(qEnvironmentVariable("AGENTAPP_DATA_DIR")).filePath("model-services.json"));
    require(file.open(QIODevice::ReadOnly), "Missing model-services.json");
    return file.readAll();
}

AgentModelProfile byId(const AgentModelSettings& settings, const QString& id) {
    for (const auto& profile : settings.profiles)
        if (profile.id == id) return profile;
    throw std::runtime_error("Missing expected profile");
}

const QString fixtureKey = QStringLiteral("fixture-pasted-key-for-model-settings");

#ifdef Q_OS_WIN
void verifyProtectedKey(const QJsonObject& settings, const QString& profileId) {
    const auto name = settings.value("credentialFile").toString();
    require(!name.isEmpty() && QFileInfo(name).fileName() == name, "Expected a credential file in the fixture profile");
    QFile file(QDir(qEnvironmentVariable("AGENTAPP_DATA_DIR")).filePath(name));
    require(file.open(QIODevice::ReadOnly), "Cannot open the saved credential file");
    auto ciphertext = file.readAll();
    require(!ciphertext.isEmpty() && !ciphertext.contains(fixtureKey.toUtf8()), "Credential file empty or plaintext");
    DATA_BLOB input{static_cast<DWORD>(ciphertext.size()), reinterpret_cast<BYTE*>(ciphertext.data())};
    DATA_BLOB clear{};
    require(CryptUnprotectData(&input, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &clear),
            "The current Windows user could not decrypt the saved credential with DPAPI");
    const auto keys = QJsonDocument::fromJson(
        QByteArray::fromRawData(reinterpret_cast<const char*>(clear.pbData), clear.cbData)).object();
    SecureZeroMemory(clear.pbData, clear.cbData);
    LocalFree(clear.pbData);
    require(keys.value(profileId).toObject().value("key").toString() == fixtureKey,
            "DPAPI returned the wrong credential for the selected profile");
}
#endif

AgentModelProfile fixtureProfile(const QString& id, const QString& key = fixtureKey) {
    AgentModelProfile result;
    result.id = id;
    result.name = "Fixture service";
    result.baseUrl = "https://fixture.invalid/openai/v1";
    result.model = "fixture-model";
    result.contextWindow = 32768;
    result.maxOutputTokens = 12288;
    result.outputBudgetTokens = 3072;
    result.apiKey = key;
    return result;
}

QLineEdit* passwordField(QDialog* dialog) {
    auto* field = control<QLineEdit>(dialog, "modelApiKey");
    require(field->echoMode() == QLineEdit::Password, "The model credential field is not masked");
    return field;
}

void pasteKey(QLineEdit* field, const QString& value) {
    require(QGuiApplication::platformName() == "offscreen", "Credential paste requires an isolated Qt clipboard");
    auto* clipboard = QGuiApplication::clipboard();
    clipboard->setText(value);
    field->selectAll();
    field->paste();
    clipboard->clear();
    require(field->text() == value && field->displayText() != value, "Pasted credential was lost or displayed in clear");
}

class ModelSettingsView final : public AgentApp::IAgentView {
    IModelSettings* models_ = nullptr;
    bool done_ = false;
    QPointer<QDialog> connectionDialog_;
    QElapsedTimer connectionTime_;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        AgentModelProfile cap;
        cap.baseUrl = "https://api.deepseek.com/v1/";
        cap.model = "deepseek-v4-pro";
        require(cap.EffectiveContextWindow() == 1048576, "DeepSeek V4 Pro auto capacity missing");
        cap.contextWindow = 131072;
        require(cap.EffectiveContextWindow() == 131072, "Explicit model capacity was overridden");
        cap.contextWindow = 0;
        cap.baseUrl = "https://proxy.example/v1";
        require(cap.EffectiveContextWindow() == 0 && !cap.HasDeepSeekPricing(),
                "Unverified endpoint inherited DeepSeek capacity or pricing");
        models_ = api->GetAgentModule<IModelSettings>("ProjectModule");
        return models_ != nullptr;
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {}

    QDialog* openSettings(QMainWindow* window) const {
        auto* action = control<QAction>(window, "openModelSettings");
        require(action->isEnabled(), "Settings menu action disabled");
        action->trigger();
        for (auto* widget : QApplication::topLevelWidgets()) {
            auto* dialog = qobject_cast<QDialog*>(widget);
            if (dialog && dialog->isVisible() && dialog->objectName() == "modelSettingsDialog") return dialog;
        }
        throw std::runtime_error("Settings menu did not open model settings");
    }

    void saveFromMenu(QMainWindow* window) {
        const auto initial = models_->ModelSettings();
        const auto active = models_->ActiveModel();
        require(initial.defaultId == "basalt" && active == byId(initial, "basalt"), "Wrong startup preset");
        auto* dialog = openSettings(window);
        control<QPushButton>(dialog, "modelAdd")->click();
        const auto expected = fixtureProfile({});
        auto* context = control<QSpinBox>(dialog, "modelContextWindow");
        auto* capacity = control<QSpinBox>(dialog, "modelMaxOutputTokens");
        auto* budget = control<QSpinBox>(dialog, "modelOutputBudgetTokens");
        for (auto* field : {context, capacity, budget})
            require(field->value() == 0 && field->text() == QStringLiteral("自动"),
                    "A new service did not default to automatic token limits");
        control<QLineEdit>(dialog, "modelProfileName")->setText(expected.name);
        control<QLineEdit>(dialog, "modelBaseUrl")->setText(expected.baseUrl);
        control<QLineEdit>(dialog, "modelId")->setText(expected.model);
        pasteKey(passwordField(dialog), expected.apiKey);
        context->setValue(expected.contextWindow);
        capacity->setValue(expected.maxOutputTokens);
        budget->setValue(expected.outputBudgetTokens);
        auto* profiles = control<QListWidget>(dialog, "modelProfileList");
        const auto added = profiles->currentRow();
        auto* task = control<QDoubleSpinBox>(dialog, "modelTaskBudget");
        auto* daily = control<QDoubleSpinBox>(dialog, "modelDailyBudget");
        auto* retry = control<QSpinBox>(dialog, "modelRetryLimit");
        require(!task->isEnabled() && !daily->isEnabled() && retry->value() == -1 && retry->isEnabled(),
                "Unpriced service should expose retry controls only");
        control<QPushButton>(dialog, "modelAdd")->click();
        control<QLineEdit>(dialog, "modelProfileName")->setText("Price fixture");
        control<QLineEdit>(dialog, "modelBaseUrl")->setText("https://api.deepseek.com");
        control<QLineEdit>(dialog, "modelId")->setText("deepseek-flash");
        require(task->isEnabled() && daily->isEnabled() && task->value() == 0 && daily->value() == 0,
                "Official DeepSeek profile missing optional spending controls");
        task->setValue(0.29);
        daily->setValue(12.34);
        retry->setValue(0);
        profiles->setCurrentRow(0);
        require(context->value() == 0 && capacity->value() == 0 && budget->value() == 0 &&
                task->value() == 0 && daily->value() == 0 && retry->value() == -1,
                "Token settings leaked into another service");
        profiles->setCurrentRow(added);
        require(context->value() == expected.contextWindow && capacity->value() == expected.maxOutputTokens &&
                budget->value() == expected.outputBudgetTokens, "Switching services lost independent token settings");
        control<QPushButton>(dialog, "modelMakeDefault")->click();
        control<QPushButton>(dialog, "modelSave")->click();
        require(!dialog->isVisible(), "Save did not accept the valid settings");
        const auto saved = models_->ModelSettings();
        require(saved.profiles.size() == initial.profiles.size() + 2 && saved.defaultId != initial.defaultId &&
                byId(saved, saved.defaultId) == fixtureProfile(saved.defaultId), "UI save lost the new default or a field");
        const auto priced = saved.profiles.last();
        require(priced.taskBudgetFen == 29 && priced.dailyBudgetFen == 1234 && priced.retryLimit == 0,
                "Saving the controls lost integer cents or the explicit retry prohibition");
        QString resolutionError;
        AgentModelProfile resolved;
        require(models_->ResolveModelProfile(saved.defaultId, resolved, resolutionError) &&
                resolved == byId(saved, saved.defaultId), "A newly saved service was unavailable for explicit session selection");
        require(models_->ResolveModelProfile({}, resolved, resolutionError) && resolved == active,
                "Saving a service changed the running process's default selection");
        const auto bytes = savedFile();
        const auto json = QJsonDocument::fromJson(bytes).object();
        require(json.value("version").toInt() == 2 && json.value("defaultId").toString() == saved.defaultId &&
                json.value("profiles").toArray().size() == saved.profiles.size() &&
                !bytes.contains(fixtureKey.toUtf8()), "Unexpected stored settings or plaintext credential");
#ifdef Q_OS_WIN
        verifyProtectedKey(json, saved.defaultId);
#endif

        auto reject = [&](const AgentModelSettings& invalid) {
            QString error;
            require(!models_->SaveModelSettings(invalid, error) && !error.isEmpty(), "Invalid settings accepted or no reason");
            const auto after = models_->ModelSettings();
            require(after.defaultId == saved.defaultId && after.profiles == saved.profiles && savedFile() == bytes,
                    "Rejected settings changed the in-memory or on-disk profiles");
        };
        auto invalid = saved;
        invalid.defaultId = "absent-profile";
        reject(invalid);
        invalid = saved;
        invalid.profiles.append(byId(saved, saved.defaultId));
        reject(invalid);
        for (auto limit : {&AgentModelProfile::contextWindow, &AgentModelProfile::maxOutputTokens,
                           &AgentModelProfile::outputBudgetTokens, &AgentModelProfile::taskBudgetFen,
                           &AgentModelProfile::dailyBudgetFen}) {
            invalid = saved;
            invalid.profiles.last().*limit = -1;
            reject(invalid);
        }
        invalid = saved;
        invalid.profiles.last().retryLimit = -2;
        reject(invalid);
        invalid = saved;
        invalid.profiles.last().baseUrl = "https://proxy.example/v1";
        reject(invalid);

        dialog = openSettings(window);
        require(control<QSpinBox>(dialog, "modelMaxOutputTokens")->value() == expected.maxOutputTokens &&
                control<QSpinBox>(dialog, "modelOutputBudgetTokens")->value() == expected.outputBudgetTokens,
                "Reopening lost the output capacity or budget");
        control<QSpinBox>(dialog, "modelOutputBudgetTokens")->setValue(0);
        auto* key = passwordField(dialog);
        require(key->text() == fixtureKey && key->displayText() != fixtureKey, "Reopening lost or exposed the saved credential");
        pasteKey(key, QStringLiteral("fixture-cancelled-replacement"));
        control<QPushButton>(dialog, "modelCancel")->click();
        require(byId(models_->ModelSettings(), saved.defaultId) == fixtureProfile(saved.defaultId) && savedFile() == bytes,
                "Cancelling a credential replacement changed saved settings");
        dialog = openSettings(window);
        require(passwordField(dialog)->text() == fixtureKey, "Cancelled edit reappeared on reopen");
        auto* url = control<QLineEdit>(dialog, "modelBaseUrl");
        require(url->text() == expected.baseUrl, "Reopened dialog did not select the saved default");
        url->setText("file:///fixture");
        control<QPushButton>(dialog, "modelSave")->click();
        require(dialog->isVisible() && control<QLabel>(dialog, "modelSettingsError")->isVisible() && savedFile() == bytes,
                "Invalid URL closed the dialog or disturbed the saved profile");
        control<QPushButton>(dialog, "modelRemove")->click();
        control<QPushButton>(dialog, "modelCancel")->click();
        const auto after = models_->ModelSettings();
        require(after.defaultId == saved.defaultId && after.profiles == saved.profiles && savedFile() == bytes,
                "Cancelled removal changed a saved profile");
        require(models_->ActiveModel() == active, "Saving changed the service in the running process");
    }

    void verify(QMainWindow* window, const QString& pass) {
        const auto active = models_->ActiveModel();
        if (pass == "damaged" || pass.startsWith("invalid_")) {
            require(!models_->ModelSettingsLoadError().isEmpty() && active.baseUrl.isEmpty() && active.model.isEmpty(),
                    "Damaged settings silently selected a service");
            const auto before = savedFile();
            auto* dialog = openSettings(window);
            require(control<QLabel>(dialog, "modelSettingsNotice")->text().contains(models_->ModelSettingsLoadError()),
                    "Settings did not show the load error");
            control<QPushButton>(dialog, "modelCancel")->click();
            require(savedFile() == before, "Opening damaged settings rewrote the original");
            return;
        }
        const auto settings = models_->ModelSettings();
        require(models_->ModelSettingsLoadError().isEmpty(), "Valid model profiles did not load");
        if (pass == "legacy" || pass == "migrated" || pass == "clear_migrated" || pass == "cleared_migrated") {
            const QString oldKey = QStringLiteral("fixture-legacy-env-value");
            const auto expectedKey = pass == "cleared_migrated" ? QString{} : (pass == "legacy" ? oldKey : fixtureKey);
            auto expected = fixtureProfile("legacy", expectedKey);
            expected.maxOutputTokens = 0;
            expected.outputBudgetTokens = 0;
            expected.apiKeyEnv = QStringLiteral("AGENT_MODEL_FIXTURE_KEY");
            require(settings.defaultId == "legacy" && active == expected,
                    "Legacy migration selected the wrong model or credential");
            auto* dialog = openSettings(window);
            auto* field = passwordField(dialog);
            require(field->text() == expectedKey && (expectedKey.isEmpty() || field->displayText() != expectedKey),
                    "The migrated key was lost or displayed in clear");
            if (pass == "legacy") {
                pasteKey(field, fixtureKey);
                control<QPushButton>(dialog, "modelSave")->click();
                expected.apiKey = fixtureKey;
                require(!dialog->isVisible() && byId(models_->ModelSettings(), "legacy") == expected,
                        "Replacing a legacy key did not save the new credential");
                const auto bytes = savedFile();
                require(QJsonDocument::fromJson(bytes).object().value("version").toInt() == 2 &&
                        !bytes.contains(fixtureKey.toUtf8()) && !bytes.contains(oldKey.toUtf8()),
                        "Migration saved a wrong version or plaintext credential");
            } else if (pass == "clear_migrated") {
                field->clear();
                control<QPushButton>(dialog, "modelSave")->click();
                expected.apiKey.clear();
                require(!dialog->isVisible() && byId(models_->ModelSettings(), "legacy") == expected,
                        "Clearing a migrated credential kept the old environment binding active");
            } else {
                control<QPushButton>(dialog, "modelCancel")->click();
            }
            return;
        }
        const auto basalt = byId(settings, "basalt");
        const auto strata = byId(settings, "strata");
        require(basalt.baseUrl == "http://127.0.0.1:8082/v1" && basalt.model == "qwen3.8-flash-next-basalt" &&
                strata.baseUrl == "http://127.0.0.1:8081/v1" && strata.model == "qwen3.8-flash-next",
                "Local provider presets lost their endpoint or model");
        const bool urlOverride = pass == "url_only" || pass == "override";
        const bool modelOverride = pass == "model_only" || pass == "override";
        require(models_->ModelEnvironmentOverride() == (urlOverride || modelOverride), "Incorrect environment precedence status");
        if (pass == "restart" || pass == "url_only") {
            QString error;
            AgentModelProfile resolved;
            require(models_->ResolveModelProfile({}, resolved, error) && resolved == active,
                    "An unassigned session did not resolve to the startup default");
            const auto chosen = urlOverride ? byId(settings, settings.defaultId) : strata;
            require(models_->ResolveModelProfile(chosen.id, resolved, error) && resolved == chosen,
                    "An explicit session model did not resolve to the named profile");
            require(!models_->ResolveModelProfile("unknown-fixture-model", resolved, error) && !error.isEmpty(),
                    "Resolving a missing session model silently accepted another service");
        }
        if (pass == "save") {
            saveFromMenu(window);
        } else {
            const auto priced = settings.profiles.last();
            require(priced.model == "deepseek-flash" && priced.taskBudgetFen == 29 &&
                    priced.dailyBudgetFen == 1234 && priced.retryLimit == 0,
                    "Restart lost per-task spending, daily spending or retry limits");
            const auto expected = fixtureProfile(settings.defaultId, pass == "cleared" ? QString{} : fixtureKey);
            require(byId(settings, settings.defaultId) == expected, "Restart lost stored profile fields");
            if (urlOverride || modelOverride) {
                const auto slug = modelOverride ? QStringLiteral("fixture-environment-model") : strata.model;
                require(active.baseUrl == (urlOverride ? strata.baseUrl : expected.baseUrl) && active.model == slug &&
                        active.apiKey == (urlOverride ? QString{} : expected.apiKey) && active.contextWindow == 0 &&
                        active.maxOutputTokens == 0 && active.outputBudgetTokens == (urlOverride ? 0 : expected.outputBudgetTokens),
                        "Environment overrides selected the wrong endpoint, model, key reference or token limits");
            } else {
                require(active == expected, "Restart did not activate the saved default");
            }
            if (pass == "restart" || pass == "clear" || pass == "cleared") {
                auto* dialog = openSettings(window);
                auto* field = passwordField(dialog);
                require(field->text() == expected.apiKey && (expected.apiKey.isEmpty() || field->displayText() != expected.apiKey),
                        "Restart did not restore the saved credential state in the editor");
                if (pass == "clear") {
                    field->clear();
                    control<QPushButton>(dialog, "modelSave")->click();
                    require(!dialog->isVisible() && byId(models_->ModelSettings(), settings.defaultId) == fixtureProfile(settings.defaultId, {}),
                            "Clearing the credential did not save an unauthenticated profile");
                    require(models_->ActiveModel() == active, "Clearing the saved key changed the running session credential");
                } else {
                    control<QPushButton>(dialog, "modelCancel")->click();
                }
            }
        }
        require(control<QLabel>(window, "activeModelLabel")->accessibleDescription().contains(active.model),
                "Workbench model label does not describe the active service");
    }

    bool testConnection(QMainWindow* window) {
        if (!connectionTime_.isValid()) {
            const auto base = qEnvironmentVariable("AGENT_MODEL_FIXTURE_URL");
            const QUrl url(base);
            require(url.scheme() == "http" && url.host() == "127.0.0.1" &&
                    url.port() > 0 && url.port() != 8081 && url.port() != 8082, "Expected ephemeral local test URL");
            connectionDialog_ = openSettings(window);
            control<QPushButton>(connectionDialog_, "modelAdd")->click();
            control<QLineEdit>(connectionDialog_, "modelProfileName")->setText("Local test service");
            control<QLineEdit>(connectionDialog_, "modelBaseUrl")->setText(base);
            control<QLineEdit>(connectionDialog_, "modelId")->setText("fixture-model");
            const auto token = qEnvironmentVariable("AGENT_MODEL_BUTTON_FIXTURE_TOKEN");
            require(!token.isEmpty(), "Missing connection fixture credential");
            passwordField(connectionDialog_)->setText(token);
            connectionTime_.start();
            control<QPushButton>(connectionDialog_, "modelTestConnection")->click();
            return false;
        }
        require(connectionDialog_ && connectionDialog_->isVisible(), "Connection test closed its dialog unexpectedly");
        const auto status = control<QLabel>(connectionDialog_, "modelTestStatus")->text();
        if (!status.contains(QStringLiteral("连接成功"))) {
            if (connectionTime_.elapsed() > 8000)
                throw std::runtime_error(("Model connection did not succeed: " + status).toStdString());
            return false;
        }
        control<QPushButton>(connectionDialog_, "modelCancel")->click();
        require(models_->ModelSettings().defaultId == "basalt" && models_->ActiveModel().id == "basalt",
                "Testing a draft changed the default or active model");
        return true;
    }

    void Update(AgentApp::AgentViewApi*) override {
        if (done_) return;
        for (auto* widget : QApplication::topLevelWidgets()) {
            if (auto* window = qobject_cast<QMainWindow*>(widget)) {
                const auto pass = qEnvironmentVariable("AGENT_MODEL_SETTINGS_PASS");
                if (pass == "connection") {
                    if (!testConnection(window)) return;
                } else {
                    verify(window, pass);
                }
                done_ = true;
                std::printf("Verified model settings %s\n", qPrintable(pass));
                std::fflush(stdout);
                window->close();
                return;
            }
        }
        throw std::runtime_error("No workbench window");
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(ModelSettingsView)
