#include "IContextBudgetModule.h"
#include "IModelSettings.h"
#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QProcess>
#include <QVariant>
#include <cstdio>

namespace {
class ModelSettingsRelayView final : public AgentApp::IAgentView {
    IModelSettings* settings_ = nullptr;
    IContextBudgetModule* budgets_ = nullptr;
    bool started_ = false;
    QElapsedTimer waitingForUsage_;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        settings_ = api->GetAgentModule<IModelSettings>("ProjectModule");
        return settings_ && AgentGetModule(api, budgets_, ContextBudgetModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void Release(AgentApp::AgentViewApi*) override {}

    void Update(AgentApp::AgentViewApi*) override {
        if (waitingForUsage_.isValid()) {
            // The relay client completes before Qt consumes the checked/usage events from the relay process.
            const auto snapshot = budgets_->Snapshot("optional-session", AgentContextRole::ComponentLead);
            const bool failed = qEnvironmentVariableIsSet("AGENT_TEST_FAILED_USAGE");
            const bool received = failed ? snapshot.requests == 2 : snapshot.lastOutputTokens >= 0;
            if (!received && waitingForUsage_.elapsed() < 5000) return;
            const bool ok = snapshot.targetTokens == 0 && snapshot.effectiveTokens == 131072 &&
                snapshot.reserveTokens == 4096 && !snapshot.lastRejected &&
                (failed ? snapshot.requests == 2 && snapshot.lastOutputTokens < 0 && snapshot.lastInputTokens > 0 &&
                          snapshot.preflightCountLabel == QStringLiteral("本地保守估算") &&
                          snapshot.previousReportedInput == 613 && snapshot.previousReportedOutput == 17
                        : snapshot.requests == 1 && snapshot.lastInputTokens == 613 && snapshot.lastOutputTokens == 17);
            if (!ok) std::fputs("Desktop budget snapshot confused preflight counts with upstream usage\n", stderr);
            waitingForUsage_.invalidate();
            QCoreApplication::exit(ok ? 0 : 1);
            return;
        }
        if (started_) return;
        started_ = true;
        const auto phase = qEnvironmentVariable("AGENT_TEST_MODEL_RELAY_PHASE");
        const bool optionalCount = phase == "optional-count";
        const auto profile = settings_->ActiveModel();
        const auto python = QCoreApplication::instance()->property("agentapp.pythonProgram").toString();
        QString error;
        AgentModelProfile resolved;
        if (!QDir::isAbsolutePath(python) || !settings_->ModelSettingsLoadError().isEmpty() ||
            profile.model.isEmpty() || profile.id != settings_->ModelSettings().defaultId ||
            profile.contextWindow != (optionalCount ? 131072 : 8192) ||
            !settings_->ResolveModelProfile({}, resolved, error) || resolved != profile ||
            !settings_->ResolveModelProfile(profile.id, resolved, error) || resolved != profile) {
            std::fputs("Unexpected active model profile\n", stderr);
            QCoreApplication::exit(1);
            return;
        }
        const auto cwd = QDir::currentPath();
        const QJsonObject context{{"host_os", "fixture"}, {"shell", "fixture"}, {"cwd", cwd},
                                  {"workspace_roots", QJsonArray{cwd}}};
        const auto bind = [&](const QString& id, const QString& thread, const QString& profileId = {}) {
            return budgets_->Bind(id, AgentContextRole::Reader, thread, error, {}, {}, context, profileId)
                && budgets_->SetTarget(id, 16384, error, AgentContextRole::Reader);
        };
        bool bound = false;
        if (phase == "sessions") {
            AgentModelProfile chosen, paired;
            if (!settings_->ResolveModelProfile("chosen", chosen, error) ||
                !settings_->ResolveModelProfile("paired", paired, error) ||
                chosen.id != "chosen" || paired.id != "paired" || chosen.baseUrl == paired.baseUrl ||
                chosen.model != profile.model || paired.model != profile.model || chosen.apiKey.isEmpty() ||
                paired.apiKey.isEmpty() || chosen.apiKey == paired.apiKey) {
                std::fputs("Expected two separately authenticated origins with the same model name\n", stderr);
                QCoreApplication::exit(1);
                return;
            }
            bound = bind("settings-reader-chosen", "settings-thread-chosen", chosen.id)
                 && bind("settings-reader-paired", "settings-thread-paired", paired.id);
        } else if (optionalCount) {
            const QString id = "optional-session", project = "optional-project";
            auto facts = context;
            facts["project_id"] = project;
            facts["session_id"] = id;
            const QJsonArray members{QJsonObject{{"id", id}, {"name", "Count fixture"}}};
            bound = budgets_->SetProjectSessions({{project, members}}, error) &&
                budgets_->Bind(id, AgentContextRole::ComponentLead, "settings-thread", error, {}, project, facts, profile.id);
        } else {
            bound = bind("settings-reader", "settings-thread");
        }
        if (!bound) {
            qCritical().noquote() << error;
            QCoreApplication::exit(1);
            return;
        }
        budgets_->EnsureEndpoint([this, phase, profile, python](const QString& endpoint, const QString& error) {
            if (!error.isEmpty() || endpoint.isEmpty()) {
                qCritical().noquote() << "Cannot start the private budget relay." << error;
                QCoreApplication::exit(1);
                return;
            }
            const int rc = QProcess::execute(python,
                {"-I", "-B", qEnvironmentVariable("AGENT_TEST_MODEL_RELAY_DRIVER"),
                 phase == "sessions" ? "--session-requests" : "--request", endpoint, profile.model});
            if (rc == 0 && phase == "optional-count") {
                waitingForUsage_.start();
                return;
            }
            if (rc == 0 && phase == "save-direct") {
                // Save through the same project-module API used by the settings dialog.
                auto next = settings_->ModelSettings();
                for (auto& entry : next.profiles) {
                    if (entry.id == next.defaultId) {
                        entry.apiKey = QStringLiteral("fixture-direct-settings-key");
                        entry.model = QStringLiteral("settings-saved-direct-model");
                    }
                }
                QString saveError;
                AgentModelProfile edited;
                if (!settings_->SaveModelSettings(next, saveError) || settings_->ActiveModel() != profile ||
                    !settings_->ResolveModelProfile(next.defaultId, edited, saveError) ||
                    edited.apiKey != "fixture-direct-settings-key" || edited.model != "settings-saved-direct-model") {
                    std::fputs("Saving the edited profile failed or changed the startup selection\n", stderr);
                    QCoreApplication::exit(1);
                    return;
                }
            }
            QCoreApplication::exit(rc == 0 ? 0 : 1);
        });
    }
};
}
AgentViewInstance(ModelSettingsRelayView)
