#include "AgentLauncherApi.h"
#include "ICodexAdapterModule.h"
#include "IModelSettings.h"
#include "IProjectModule.h"
#include "../Modules/Shared/NativePermissions.h"
#include "../Modules/Shared/NativeProvider.h"

#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLineEdit>
#include <QListWidget>
#include <QMainWindow>
#include <QPushButton>
#include <stdexcept>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <dpapi.h>
#endif

namespace {
void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

template<class Widget>
Widget* control(const char* name) {
    for (auto* window : QApplication::topLevelWidgets())
        if (auto* widget = window->findChild<Widget*>(QString::fromLatin1(name))) return widget;
    throw std::runtime_error("Missing model settings control");
}

const QString original = QStringLiteral("isolated-model-fixture-key-A");
const QString rotated = QStringLiteral("isolated-model-fixture-key-B");

AgentModelSettings fixture(const QString& key) {
    // Deliberately share the model slug. The endpoint, not the slug, owns the key.
    return {{{"remote", "Remote", "https://fixture.invalid/openai/v1", "fixture-model", key, 32768},
             {"local", "Local", "http://127.0.0.1:8082/v1", "fixture-model", {}, 0}},
            key.isEmpty() ? QStringLiteral("local") : QStringLiteral("remote")};
}

void verifyBinding(const QString& cwd) {
    const auto base = fixture(original).profiles.first();
    const auto service = NativeProvider::serviceStamp(base);
    const auto model = NativeProvider::modelStamp(base);
    auto other = base;
    other.model += "-next";
    require(NativeProvider::serviceStamp(other) == service && NativeProvider::modelStamp(other) != model,
            "A model-only change lost provider continuity or reused a model grant");
    const auto differentService = [&](const AgentModelProfile& candidate) {
        require(NativeProvider::serviceStamp(candidate) != service && NativeProvider::modelStamp(candidate) != model,
                "Service settings reused a previous input binding");
    };
    other = base;
    other.apiKey = rotated;
    differentService(other);
    other = base;
    other.contextWindow *= 2;
    differentService(other);
    other = base;
    other.baseUrl += "/extra";
    differentService(other);
    other = base;
    other.id += "-other";
    differentService(other);

    const QString mode = QStringLiteral("workspace-write");
    const auto approval = NativePermissions::approval(mode);
    QJsonObject policy{{"type","workspaceWrite"},{"networkAccess",false},{"writableRoots",QJsonArray{cwd}},
                       {"excludeTmpdirEnvVar",true},{"excludeSlashTmp",true}};
    const QJsonObject settings{{"cwd",cwd},{"sandboxPolicy",policy},{"approvalPolicy",approval},
                               {"approvalsReviewer","user"}};
    require(NativePermissions::nativePermission(settings,cwd) == mode &&
            NativePermissions::nativePermission(settings,cwd + "/other").isEmpty() &&
            NativePermissions::effective(policy,"never",cwd).isEmpty(), "Workspace scope or approval mismatch");
    QJsonObject result{{"thread",QJsonObject{{"status",QJsonObject{{"type","idle"}}}}},
                       {"cwd",cwd},{"approvalsReviewer","user"},{"approvalPolicy",approval},{"sandbox",policy}};
    require(NativePermissions::effectivePermission(result,cwd) == mode &&
            !NativePermissions::canRestrict(mode,result) && NativePermissions::canRestrict("read-only",result),
            "Reapplying the workspace would loosen native temporary-directory restrictions");
    auto automatic = settings;
    automatic["approvalsReviewer"] = "auto_review";
    result["approvalsReviewer"] = "auto_review";
    require(NativePermissions::nativePermission(automatic,cwd) == mode &&
            NativePermissions::effectivePermission(result,cwd) == mode &&
            NativePermissions::nativePermission(automatic,cwd + "/other").isEmpty() &&
            !NativePermissions::canRestrict(mode,result) && NativePermissions::canRestrict("read-only",result),
            "Automatic review changed workspace boundaries");
    for (const auto& reviewer : {QJsonValue(QJsonValue::Undefined), QJsonValue("unknown")}) {
        auto changed = settings;
        changed.insert("approvalsReviewer",reviewer);
        result.insert("approvalsReviewer",reviewer);
        require(NativePermissions::nativePermission(changed,cwd).isEmpty() &&
                NativePermissions::effectivePermission(result,cwd).isEmpty() &&
                !NativePermissions::canRestrict("read-only",result), "Unknown reviewer was accepted");
    }
    policy["writableRoots"] = QJsonArray{cwd,cwd + "-other"};
    require(NativePermissions::effective(policy,approval,cwd).isEmpty(), "Extra writable root was lost");
    policy["writableRoots"] = QJsonArray{};
    policy["networkAccess"] = true;
    require(NativePermissions::effective(policy,approval,cwd).isEmpty(), "Ignored network expansion");
    policy["networkAccess"] = false;
    policy.remove("excludeSlashTmp");
    require(NativePermissions::effective(policy,approval,cwd).isEmpty(), "Missing temporary scope was accepted");
}

QByteArray readFile(const QString& path) {
    QFile file(path);
    require(file.open(QIODevice::ReadOnly), "Cannot open fixture state file");
    return file.readAll();
}

#ifdef Q_OS_WIN
// A matching credential for the HTTP negative case isolates cold-start validation
// from the independent endpoint-mismatch check.
void makeInsecureFixture(const QDir& directory) {
    const QJsonObject entry{{"baseUrl","http://fixture.invalid/openai/v1"},{"key",original}};
    auto data = QJsonDocument(QJsonObject{{"remote",entry}}).toJson(QJsonDocument::Compact);
    DATA_BLOB input{static_cast<DWORD>(data.size()),reinterpret_cast<BYTE*>(data.data())};
    DATA_BLOB output{};
    require(CryptProtectData(&input,nullptr,nullptr,nullptr,nullptr,CRYPTPROTECT_UI_FORBIDDEN,&output),
            "Could not prepare encrypted HTTP fixture");
    const QByteArray ciphertext(reinterpret_cast<const char*>(output.pbData),output.cbData);
    LocalFree(output.pbData);
    QFile pair(directory.filePath("../http-credential"));
    require(pair.open(QIODevice::WriteOnly) && pair.write(ciphertext) == ciphertext.size(),
            "Cannot store encrypted HTTP fixture");
}
#endif

void verifyStorage(const QDir& directory, const AgentModelSettings& expected) {
    const auto bytes = readFile(directory.filePath("model-services.json"));
    require(!bytes.contains(original.toUtf8()) && !bytes.contains(rotated.toUtf8()), "Plaintext in model settings");
    const auto state = QJsonDocument::fromJson(bytes).object();
    const auto profiles = state.value("profiles").toArray();
    const auto key = expected.profiles.first().apiKey;
    require(state.size() == (key.isEmpty() ? 3 : 4) && state.value("version").toInt() == 2 &&
            state.value("defaultId") == expected.defaultId && profiles.size() == expected.profiles.size(),
            "Wrong model settings envelope");
    for (qsizetype i = 0; i < profiles.size(); ++i) {
        const auto& profile = expected.profiles.at(i);
        require(profiles.at(i).toObject() == QJsonObject{{"id",profile.id},{"name",profile.name},
                {"baseUrl",profile.baseUrl},{"model",profile.model},{"contextWindow",profile.contextWindow}},
                "Unexpected or incomplete provider fields");
    }
    const auto files = directory.entryList({"model-credentials-*"}, QDir::Files);
    if (key.isEmpty()) {
        require(files.isEmpty() && !state.contains("credentialFile"), "Superseded credential was retained");
        return;
    }
    const auto name = state.value("credentialFile").toString();
    require(!name.isEmpty() && files == QStringList{name}, "Credential file must be private to this selection");
#ifdef Q_OS_WIN
    auto ciphertext = readFile(directory.filePath(name));
    require(!ciphertext.isEmpty() && !ciphertext.contains(key.toUtf8()), "Credential file empty or plaintext");
    DATA_BLOB input{static_cast<DWORD>(ciphertext.size()), reinterpret_cast<BYTE*>(ciphertext.data())};
    DATA_BLOB clear{};
    require(CryptUnprotectData(&input,nullptr,nullptr,nullptr,nullptr,CRYPTPROTECT_UI_FORBIDDEN,&clear),
            "DPAPI could not read this account's fixture credential");
    const auto keys = QJsonDocument::fromJson(QByteArray::fromRawData(
        reinterpret_cast<const char*>(clear.pbData),int(clear.cbData))).object();
    SecureZeroMemory(clear.pbData,clear.cbData);
    LocalFree(clear.pbData);
    require(keys.size() == 1 && keys.value("remote").toObject() == QJsonObject{
                {"key",key},{"baseUrl",expected.profiles.first().baseUrl}}, "Wrong endpoint or key in DPAPI data");
#else
    const auto permissions = QFileInfo(directory.filePath(name)).permissions();
    require(!(permissions & (QFile::ReadGroup | QFile::WriteGroup | QFile::ReadOther | QFile::WriteOther)),
            "Credential file is accessible to other users");
#endif
}

class ModelSettingsView final : public AgentApp::IAgentView {
    IProjectModule* projects_ = nullptr;
    IModelSettings* models_ = nullptr;
    ICodexAdapterModule* adapter_ = nullptr;
    QDir directory_;
    QString phase_, project_, cwd_, remoteThread_;
    QElapsedTimer clock_;
    int step_ = 0, catalogStep_ = 0;
    AgentModelSettings awaiting_;
    int notifications_ = 0;
    bool busy_ = false, failed_ = false, done_ = false;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        projects_ = api->GetAgentModule<IProjectModule>("ProjectModule");
        models_ = dynamic_cast<IModelSettings*>(projects_);
        adapter_ = api->GetAgentModule<ICodexAdapterModule>("CodexAdapterModule");
        return projects_ && models_ && adapter_;
    }

    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        require(QGuiApplication::platformName() == "offscreen", "Model fixture requires the offscreen launcher");
        const auto root = qEnvironmentVariable("AGENT_FIXTURE_ROOT");
        require(QDir::isAbsolutePath(root) && QFileInfo(projects_->DataDirectory()) == QFileInfo(QDir(root).filePath("profile")),
                "Model test is not in the isolated profile");
        directory_ = QDir(projects_->DataDirectory());
        phase_ = qEnvironmentVariable("AGENT_MODEL_SETTINGS_PASS");
        clock_.start();
    }

    void check(const AgentModelSettings& expected, bool confirmed = true) {
        const auto saved = models_->ModelSettings();
        QString error;
        AgentModelProfile active;
        require(saved.profiles == expected.profiles && models_->ModelSettingsLoadError().isEmpty(),
                "Current and saved model profiles disagree");
        verifyStorage(directory_,expected);
        if (!NativeProvider::Resolve(*models_,{},active,error)) {
            require(!confirmed && saved.defaultId.isEmpty() && active.id.isEmpty() && !error.isEmpty(),
                    "An unconfirmed provider became the default");
            return;
        }
        require(saved.defaultId == expected.defaultId && active.id == saved.defaultId && expected.profiles.contains(active),
                "Native default selection did not match the saved profile");
        for (const auto& profile : expected.profiles) {
            AgentModelProfile selected;
            require(models_->ResolveModelProfile(profile.id,selected,error) && profile == selected,
                    "Explicit selection did not resolve the saved profile");
        }
        require(!models_->ResolveModelProfile("missing",active,error) && !error.isEmpty() && active.id.isEmpty(),
                "A missing provider silently selected another profile");
    }

    void save(AgentModelSettings settings) {
        const auto previous = models_->ModelSettings().profiles;
        notifications_ = 0;
        const auto token = models_->SubscribeModelSettings([this] { ++notifications_; });
        QString error;
        busy_ = true;
        const auto ok = models_->SaveModelSettings(settings,error,[this,token](QString issue) {
            models_->UnsubscribeModelSettings(token);
            failed_ = !busy_ || !issue.isEmpty() || notifications_ != 1;
            busy_ = false;
        });
        require(ok && error.isEmpty() && busy_ && !notifications_ && models_->ModelSettings().profiles == previous,
                "Unconfirmed native settings published before readback");
        for (auto& profile : settings.profiles)
            require(profile.Validate().isEmpty(), "Invalid fixture model");
        awaiting_ = settings;
    }

    void seed() {
        const auto step = step_++;
        if (step == 0) {
            verifyBinding(directory_.absolutePath());
            AgentModelProfile preset;
            QString selectionError;
            require(models_->ResolveModelProfile({},preset,selectionError) &&
                    preset.id == "basalt" && preset.baseUrl == "http://127.0.0.1:8082/v1" &&
                    preset.apiKey.isEmpty() && preset.model == "qwen3.8-flash-next-basalt",
                    "The built-in provider was replaced by environment settings");
            auto anonymous = fixture(QString{});
            anonymous.profiles.first().baseUrl = "http://192.168.1.10:8080/v1";
            return save(anonymous);
        }
        const QStringList urls{"http://localhost:8082/v1", "http://127.0.0.1:8082/v1", "http://[::1]:8082/v1"};
        if (step <= urls.size()) {
            auto local = fixture(QStringLiteral("isolated-model-fixture-key-%1").arg(step));
            local.profiles.first().baseUrl = urls.at(step-1);
            return save(local);
        }
        auto settings = fixture(original);
        settings.profiles[0].baseUrl += '/';
        if (step == 4) return save(settings);
        const auto path = directory_.filePath("model-services.json");
        const auto before = readFile(path);
        const auto reject = [&](const AgentModelSettings& invalid) {
            QString error;
            require(!models_->SaveModelSettings(invalid,error) && !error.isEmpty() && !error.contains(original) &&
                    !error.contains(rotated) &&
                    readFile(path) == before, "Invalid provider was saved or exposed a credential");
        };
        // Use a fresh key so the endpoint-change check cannot mask a transport failure.
        for (const auto* url : {"http://fixture.invalid/v1", "http://192.168.1.10:8080/v1",
                                "http://localhost.invalid/v1", "http://127.0.0.1.invalid/v1", "http://[::2]/v1"}) {
            auto invalid = fixture(rotated);
            invalid.profiles.first().baseUrl = url;
            reject(invalid);
        }
        for (const auto* url : {"https://user:password@fixture.invalid/v1","https://fixture.invalid/v1?token=x",
                                "https://fixture.invalid/v1#other","file:///example","https://other.invalid/v1"}) {
            auto invalid = settings;
            invalid.profiles.first().baseUrl = url;
            reject(invalid);
        }
        auto invalid = settings;
        invalid.profiles.first().contextWindow = -1;
        reject(invalid);
        invalid = settings;
        invalid.profiles.first().apiKey += '\n';
        reject(invalid);
        invalid = settings;
        invalid.profiles.last().id = invalid.profiles.first().id;
        reject(invalid);
        check(fixture(original),false);
#ifdef Q_OS_WIN
        makeInsecureFixture(directory_);
#endif
        done_ = true;
    }

    void request(const QString& method, const QString& profile = {}, const QString& thread = {}, bool deny = false) {
        QJsonObject params{{"_profileId",profile},{"_projectId",project_},{"cwd",cwd_},
                           {"config",QJsonObject{{"model_reasoning_summary","none"}}}};
        if (!thread.isEmpty()) params.insert("threadId",thread);
        if (method == "turn/start" || method == "thread/queue/add")
            params = {{"threadId",thread},{"input",QJsonArray{QJsonObject{{"type","text"},{"text","fixture"}}}}};
        if (method == "thread/queue/add") params.insert("clientUserMessageId","fixture-queued");
        AgentModelProfile selected;
        QString resolveError;
        if (!deny) require(models_->ResolveModelProfile(profile,selected,resolveError),"Unverified selection");
        const auto provider = NativeProvider::ProviderId(selected);
        busy_ = true;
        adapter_->Request(method,params,[this,deny,provider](QJsonObject result,QString error) {
            busy_ = false;
            const auto id = result.value("thread").toObject().value("id").toString();
            failed_ = deny ? error.isEmpty() || !result.isEmpty() || error.contains(original) || error.contains(rotated)
                           : !error.isEmpty() || id.isEmpty() || result.value("model") != "fixture-model" ||
                             result.value("modelProvider") != provider ||
                             result.value("thread").toObject().value("projectId") != project_;
            if (!deny && remoteThread_.isEmpty()) remoteThread_ = id;
        });
    }

    bool inspectPicker() {
        if (catalogStep_ == 0) {
            control<QPushButton>("workbenchSettings")->click();
            control<QListWidget>("modelProfileList")->setCurrentRow(0);
            ++catalogStep_;
            return false;
        }
        auto* fetch = control<QPushButton>("modelReadCatalog");
        auto* model = control<QLineEdit>("modelId");
        auto* list = control<QComboBox>("modelCatalog");
        if (!fetch->isEnabled()) return false;
        if (catalogStep_ == 1) {
            require(list->count() == 0 && model->text() == "fixture-model", "Unexpected automatic discovery");
            fetch->click();
            model->setText("manual-draft");
            ++catalogStep_;
            return false;
        }
        if (catalogStep_ == 2) {
            require(list->count() == 2 && list->itemData(0).toString() == "remote-first" &&
                    list->itemData(1).toString() == "remote-last" &&
                    list->currentIndex() < 0 && model->text() == "manual-draft", "Discovery changed the manual draft");
            control<QListWidget>("modelProfileList")->setCurrentRow(1);
            auto* url = control<QLineEdit>("modelBaseUrl");
            const auto saved = url->text();
            url->setText("https://unsaved.invalid/v1");
            fetch->click();
            require(fetch->isEnabled() && !list->count(), "Unsaved endpoint acquired a model catalog");
            url->setText(saved);
            fetch->click();
            ++catalogStep_;
            return false;
        }
        require(list->count() == 1 && list->itemData(0).toString() == "local-only" && list->currentIndex() < 0 &&
                model->text() == "fixture-model", "Provider catalog or selection crossed services");
        control<QPushButton>("modelCancel")->click();
        check(fixture({}));
        return true;
    }

    void advance() {
        QString error;
        AgentModelProfile profile;
        if (!awaiting_.profiles.isEmpty()) {
            check(awaiting_);
            awaiting_ = {};
        }
        if (phase_ == "invalid") {
            require(!models_->ModelSettingsLoadError().isEmpty() && models_->ModelSettings().defaultId.isEmpty() &&
                    models_->ModelSettings().profiles.isEmpty() &&
                    !models_->ResolveModelProfile("remote",profile,error) &&
                    !models_->ResolveModelProfile({},profile,error), "A malformed provider acquired a fallback");
            done_ = true;
            return;
        }
        if (phase_.startsWith("lookup-") || phase_ == "inspect-failure"
            || phase_ == "register-failure" || phase_ == "register-drift" || phase_ == "cleanup-drift") {
            const bool cleanup = phase_ == "cleanup-drift";
            if (!step_) {
                if (!models_->ResolveModelProfile({},profile,error)) return;
                require(profile.id == "local", "Expected a verified default before the catalog change");
                busy_ = true;
                ++step_;
                if (phase_.startsWith("lookup-"))
                    return models_->ListModels("local",[this](QJsonObject data,QString issue) {
                        failed_ = !busy_ || issue.isEmpty() || !data.isEmpty();
                        busy_ = false;
                    });
                auto draft = fixture({});
                if (!cleanup) draft.profiles.last().baseUrl = "http://127.0.0.1:8083/v1";
                require(models_->SaveModelSettings(draft,error,[this,cleanup](QString issue) {
                    failed_ = !busy_ || cleanup != issue.isEmpty();
                    busy_ = false;
                }), "Native catalog mutation was not accepted");
                require(models_->ResolveModelProfile({},profile,error) && profile == fixture({}).profiles.last(),
                        "A pending draft invalidated the saved provider");
                return;
            }
            verifyStorage(directory_,fixture({}));
            const bool unchanged = phase_ == "register-failure" || phase_ == "inspect-failure";
            require(!models_->ModelSettingsLoadError().isEmpty()
                    && models_->ModelSettings().profiles == fixture({}).profiles
                    && models_->ModelSettings().defaultId == (unchanged ? QStringLiteral("local") : QString{})
                    && models_->ResolveModelProfile({},profile,error) == unchanged
                    && models_->ResolveModelProfile("local",profile,error) == (unchanged || cleanup)
                    && models_->ResolveModelProfile("remote",profile,error) && profile.id == "remote",
                    "Catalog readback lost a verified provider or retained an unverified binding");
            done_ = true;
            return;
        }
        if (phase_ == "reject" || phase_ == "retained") {
            if (!step_) {
                if (!models_->ResolveModelProfile({},profile,error)) return;
                auto settings = fixture({});
                const bool reject = phase_ == "reject";
                if (reject) settings.defaultId = "remote";
                busy_ = true;
                ++step_;
                require(models_->SaveModelSettings(settings,error,[this,reject](QString issue) {
                    failed_ = !busy_ || reject == issue.isEmpty();
                    busy_ = false;
                }),"Expected a native settings check");
                return;
            }
            verifyStorage(directory_,fixture({}));
            require(!models_->ModelSettingsLoadError().isEmpty() && models_->ModelSettings().defaultId != "remote",
                    "Unconfirmed save or retained definitions incorrectly reported as fully synchronized");
            done_ = true;
            return;
        }
        if (phase_ == "locked") {
            if (models_->ModelSettingsLoadError().isEmpty()) return;
            require(models_->ModelSettings().defaultId.isEmpty() && !models_->ResolveModelProfile({},profile,error) &&
                    !error.isEmpty() && profile.id.isEmpty(), "Unavailable native default selected a local provider");
        } else if (!models_->ResolveModelProfile({},profile,error)) return;
        if (phase_ == "seed") return seed();
        if (project_.isEmpty()) {
            if (!projects_->ProjectsReady()) return;
            if (phase_ == "locked" || phase_ == "native") {
                verifyStorage(directory_,fixture(QString{}));
                if (phase_ == "native")
                    require(profile.id == "remote" && models_->ModelSettings().defaultId == profile.id &&
                            models_->ModelSettingsLoadError().isEmpty(), "Ignored a verified native default");
                for (const auto& item : fixture(QString{}).profiles)
                    require(models_->ResolveModelProfile(item.id,profile,error) && profile == item,
                            "Unavailable default disabled an explicitly selected provider");
            } else if (phase_ == "conflict") {
                require(!models_->ModelSettingsLoadError().isEmpty() && profile.id == "local" &&
                        !models_->ResolveModelProfile("remote",profile,error) && !error.isEmpty(),
                        "A conflicting provider was adopted or hid a healthy sibling");
            } else {
                require(phase_ == "cold" || phase_ == "rotated" || phase_ == "cleared", "Unknown fixture phase");
                check(fixture(phase_ == "cold" ? original : phase_ == "rotated" ? rotated : QString{}));
            }
            const auto path = QDir(qEnvironmentVariable("AGENT_FIXTURE_ROOT")).filePath("workspace");
            busy_ = true;
            projects_->OpenProject(path,{},[this,path](QString failure) {
                project_ = projects_->ActiveProjectId();
                AgentProject checked;
                failed_ = !failure.isEmpty() || !projects_->CheckProjectRoot(project_,checked,failure) ||
                          QFileInfo(checked.path) != QFileInfo(path);
                cwd_ = checked.path;
                busy_ = false;
            });
            return;
        }
        const int step = ++step_;
        if (phase_ == "cold") {
            if (step == 1) return request("thread/start");
            if (step == 2) return request("thread/resume","remote",remoteThread_);
            if (step == 3) return request("thread/start","local");
            if (step == 4) return request("thread/start","missing",{},true);
            if (step == 5) return save(fixture(rotated));
            if (step == 6) return request("turn/start",{},remoteThread_,true);
            if (step == 7) return request("thread/queue/add",{},remoteThread_,true);
            if (step == 8) return request("thread/resume","remote",remoteThread_,true);
            if (step == 9) return request("thread/resume","local","fixture-local");
            if (step == 10) {
                busy_ = true;
                return models_->ListModels("remote",[this](QJsonObject data,QString issue) {
                    failed_ = issue.isEmpty() || !data.isEmpty() || issue.contains(rotated);
                    busy_ = false;
                });
            }
        } else if (phase_ == "rotated") {
            if (step == 1) return request("thread/resume","remote","fixture-remote");
            if (step == 2) return save(fixture(QString{}));
            check(fixture(QString{}));
        } else if (phase_ == "locked" || phase_ == "native") {
            if (step == 1) return request("thread/start",{},{},phase_ == "locked");
            if (step == 2) return request("thread/start","local");
            if (step == 3 && phase_ == "locked") return request("thread/start","remote");
        } else {
            if (step == 1) return request("thread/start");
            if (step == 2) return request("thread/start","remote",{},phase_ == "conflict");
            if (phase_ == "cleared" && !inspectPicker()) return;
        }
        done_ = true;
    }

    void Update(AgentApp::AgentViewApi*) override {
        if (done_) return;
        require(!failed_ && clock_.elapsed() < 25000, "Model protocol check failed or stalled");
        if (busy_ || !adapter_->Ready()) return;
        advance();
        if (!done_) return;
        QFile marker(directory_.filePath("../model-pass"));
        const auto label = phase_.toUtf8();
        require(marker.open(QIODevice::WriteOnly | QIODevice::Truncate) && marker.write(label) == label.size(),
                "Cannot record fixture phase");
        marker.close();
        for (auto* widget : QApplication::topLevelWidgets())
            if (auto* window = qobject_cast<QMainWindow*>(widget)) {
                window->close();
                return;
            }
        throw std::runtime_error("Missing offscreen workbench");
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(ModelSettingsView)
