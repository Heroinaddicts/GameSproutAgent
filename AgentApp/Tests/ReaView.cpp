#include "IModelSettings.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include "IToolRunModule.h"

#include <QApplication>
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QRadioButton>
#include <QRegularExpression>
#include <QTextBrowser>
#include <QThread>
#include <QUuid>

namespace {
class ReaView final : public AgentApp::IAgentView {
    IProjectModule* projects_ = nullptr;
    IModelSettings* settings_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    IToolRunModule* tools_ = nullptr;
    QDir root_;
    QFile progress_;
    QByteArray lastStage_;
    QString id_;
    enum Step { Project, Unknown, Outside, Cancel, WindowCancel, Manual, Open, Send, Await, First, Next, Back, Revisit, Filtered,
                Verify, WrongDocument, Import, Finished } step_ = Project;
    QPointer<QDialog> dialog_;
    QPointer<QPlainTextEdit> draft_;
    QString materialPath_;
    QJsonArray pages_;
    bool pending_ = false;
    bool offline_ = false;

    // Keep the last transition even if the test host is terminated before
    // stderr can be collected. Never log input, paths, IDs or model data.
    void stage(const char* name) {
        if (lastStage_ == name) return;
        lastStage_ = name;
        progress_.write(QByteArray::number(QDateTime::currentMSecsSinceEpoch()) + " view " + lastStage_ + '\n');
    }

    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api, projects_, ProjectModule) && (settings_ = dynamic_cast<IModelSettings*>(projects_))
            && AgentGetModule(api, sessions_, SessionModule)
            && AgentGetModule(api, tools_, ToolRunModule);
    }

    bool Launch(AgentApp::AgentViewApi*) override {
        root_ = QDir(projects_->DataDirectory());
        if (!root_.cdUp()) return false;
        progress_.setFileName(root_.filePath("rea-view.log"));
        if (!progress_.open(QIODevice::WriteOnly | QIODevice::NewOnly | QIODevice::Unbuffered)) return false;
        stage("launch");
        offline_ = root_.exists("offline");
        return sessions_->Snapshot()["threadId"].toString().isEmpty();
    }

    void fail(const QString& reason) {
        stage("failed");
        qCritical() << "REA fixture" << int(step_) << reason;
        step_ = Finished;
        QCoreApplication::exit(2);
    }

    void preview(Step next, const QString& expected) {
        stage(step_ == Unknown ? "preview.unregistered" : step_ == Outside ? "preview.scope" :
              step_ == Cancel ? "preview.cancel" : step_ == WindowCancel ? "preview.window-cancel" : "preview.manual");
        pending_ = true;
        auto cancelled = std::make_shared<std::atomic_bool>(false);
        const auto project = step_ == Unknown ? QStringLiteral("unregistered") : id_;
        const auto path = step_ == Outside ? QStringLiteral("../q/outside.bin") : QStringLiteral("Service/sample data.bin");
        const auto step = step_;
        const auto scope = step == WindowCancel ? windowId() : QString{};
        tools_->InspectLocal(project, {{"view","inspect_native_exports"},{"path",path},{"query","ExampleExport"}}, cancelled,
            [this,next,step,expected](bool ok, const QString& text) {
                if (QThread::currentThread() != QCoreApplication::instance()->thread() || !pending_ || step_ != step)
                    return fail("unexpected preview completion");
                const auto document = QJsonDocument::fromJson(text.toUtf8());
                const auto result = document.object();
                if (ok != expected.isEmpty() || result.value("ok") != ok ||
                    (!ok && (result.value("code") != expected || result.value("message").toString().isEmpty())) ||
                    (ok && result.value("items").toArray() != QJsonArray{QStringLiteral("导出 ExampleExport")}))
                {
                    // Only emit known public categories, never the body or diagnostic text.
                    const auto code = result.value("code").toString();
                    const auto category = (code == "REA_UNAVAILABLE" || code == "INVALID_WORKSPACE" ||
                                           code == "CANCELLED" || code == "OUT_OF_SCOPE" || code == "REA_INPUT_LIMIT")
                        ? code : QStringLiteral("other");
                    return fail(QStringLiteral("local preview expected %1, got %2; JSON object=%3, message present=%4")
                        .arg(expected.isEmpty() ? QStringLiteral("success") : expected,
                             ok ? QStringLiteral("success") : category)
                        .arg(document.isObject()).arg(!result.value("message").toString().isEmpty()));
                }
                if (step == Manual) {
                    stage("preview.manual.done");
                    const auto bytes = document.toJson(QJsonDocument::Compact);
                    QFile file(root_.filePath("preview.json"));
                    if (!file.open(QIODevice::WriteOnly|QIODevice::NewOnly) || file.write(bytes) != bytes.size() ||
                        !file.flush()) return fail("preview missing");
                }
                pending_ = false;
                step_ = next;
            }, scope);
        // The host must honor a cancellation between scheduling and delivery.
        if (step == Cancel || step == WindowCancel) cancelled->store(true);
    }

    static QString windowId() {
        return QStringLiteral("ui:") + QUuid::createUuid().toString(QUuid::WithoutBraces);
    }

    void independentPage(const QJsonObject& evidence, int offset, bool separateWindows = false) {
        stage(separateWindows ? (offset ? "preview.window.second" : "preview.window.first")
                              : (offset ? "preview.independent.next" : "preview.independent.first"));
        // Neither unbound calls nor separate windows may share a prior analysis
        // even for the same project, file, query and pagination sequence.
        const auto scope = separateWindows ? windowId() : QString{};
        pending_ = true;
        const QJsonObject args{{"view","inspect_analysis_view"},{"query","methods"},
                               {"path","Service/inspect_managed_members.bin"},{"offset",offset},{"limit",3}};
        tools_->InspectLocal(id_, args, std::make_shared<std::atomic_bool>(false),
            [this,evidence,offset,separateWindows](bool ok, const QString& text) {
                const auto page = QJsonDocument::fromJson(text.toUtf8()).object();
                if (!pending_ || step_ != Await || QThread::currentThread() != QCoreApplication::instance()->thread()
                    || !ok || page["offset"] != offset || page["items"].toArray().size() != 3 || page["total"] != 6
                    || page["evidence_reused"] != false || page["cache_hit"] != false)
                    return fail("invalid or shared REA page in an independent scope");
                if (!offset) return independentPage(evidence, 3, separateWindows);
                if (!separateWindows) return independentPage(evidence, 0, true);
                pending_ = false;
                showPreview(evidence);
            }, scope);
    }

    void showPreview(const QJsonObject& evidence) {
        stage("dialog.open");
        for (auto* window : QApplication::topLevelWidgets()) {
            auto* open = window->findChild<QPushButton*>("reaAnalysisButton");
            if (!open || !open->isVisible() || !open->isEnabled()) continue;
            draft_ = window->findChild<QPlainTextEdit*>("messageInput");
            open->click();
            dialog_ = window->findChild<QDialog*>("reaAnalysisDialog");
            break;
        }
        if (!dialog_ || !dialog_->isVisible()) return fail("REA dialog unavailable");
        if (evidence["suite"] == "managed") {
            materialPath_ = evidence["material"].toString();
            return selectMaterial(false);
        }
        const auto combo = [this](const char* id) { return dialog_->findChild<QComboBox*>(id); };
        auto* group = combo("reaViewGroup");
        auto* view = combo("reaView");
        auto* collection = combo("reaAnalysisSelector");
        auto* limit = combo("reaPageSize");
        auto* input = dialog_->findChild<QLineEdit*>("reaFilePath");
        auto* name = dialog_->findChild<QLineEdit*>("reaQuery");
        auto* types = dialog_->findChild<QLineEdit*>("reaTypeNames");
        auto* declaring = dialog_->findChild<QLineEdit*>("reaDeclaringTypes");
        auto* previewButton = dialog_->findChild<QPushButton*>("reaPreviewButton");
        auto* error = dialog_->findChild<QLabel*>("reaError");
        if (!group || !view || !collection || !limit || !input || !name || !types || !declaring || !previewButton || !error)
            return fail("incomplete REA controls");
        QStringList views, selectors;
        int detailsGroup = -1;
        for (int i=0; i<group->count(); ++i) {
            group->setCurrentIndex(i);
            if (view->findData("inspect_analysis_view") >= 0) detailsGroup = i;
            for (int j=0; j<view->count(); ++j) views << view->itemData(j).toString();
        }
        for (int i=0; i<collection->count(); ++i) selectors << collection->itemData(i).toString();
        views.sort();
        selectors.sort();
        if (detailsGroup < 0 || QJsonArray::fromStringList(views) != evidence["views"].toArray()
            || QJsonArray::fromStringList(selectors) != evidence["selectors"].toArray())
            return fail("UI operation list differs from verified REA coverage");
        group->setCurrentIndex(detailsGroup);
        view->setCurrentIndex(view->findData("inspect_analysis_view"));
        collection->setCurrentIndex(collection->findData("references"));
        if (!collection->isVisible() || name->isVisible() || types->isVisible() || declaring->isVisible())
            return fail("unsupported exact-name filter");
        collection->setCurrentIndex(collection->findData("unresolved_definitions"));
        if (!types->isVisible() || declaring->isVisible()) return fail("wrong unresolved definition filters");
        collection->setCurrentIndex(collection->findData("methods"));
        limit->setCurrentIndex(limit->findData(1));
        if (!name->isVisible() || !limit->isVisible() || !types->isVisible() || !declaring->isVisible()
            || !previewButton->isEnabled()) return fail("no method filter");
        name->setText("Step");
        input->setText("../q/outside.bin");
        previewButton->click();
        if (!error->isVisible() || error->text().isEmpty()) return fail("outside preview not blocked");
        input->setText("Service/inspect_managed_members.bin");
        types->setText("Demo.Box;;Demo.Internal");
        previewButton->click();
        if (!error->isVisible() || error->text().isEmpty() || !previewButton->isEnabled())
            return fail("empty type name accepted");
        types->clear();
        pages_ = evidence["pages"].toArray();
        if (pages_.size()!=2 || pages_.first()==pages_.last()) return fail("missing paired method receipts");
        step_ = First;
        previewButton->click();
    }

    void checkPage() {
        if (!dialog_ || !dialog_->isVisible()) return fail("REA dialog closed");
        auto* run = dialog_->findChild<QPushButton*>("reaPreviewButton");
        auto* next = dialog_->findChild<QPushButton*>("reaNextPage");
        auto* back = dialog_->findChild<QPushButton*>("reaPreviousPage");
        auto* output = dialog_->findChild<QTextBrowser*>("reaPreviewResult");
        if (!run || !next || !back || !output) return fail("missing preview navigation");
        if (!run->isEnabled()) return;
        const int index = (step_ == Next || step_ == Revisit) ? 1 : 0;
        const auto text = output->toPlainText();
        if (!text.contains(pages_.at(index).toString()) || text.contains(pages_.at(1-index).toString())
            || next->isEnabled() != (index == 0) || back->isEnabled() != (index == 1))
            return fail("wrong method page");
        if (step_ == First) { step_ = Next; return next->click(); }
        if (step_ == Next) { step_ = Back; return back->click(); }
        if (step_ == Back) { step_ = Revisit; return next->click(); }
        if (step_ == Revisit) {
            auto* types = dialog_->findChild<QLineEdit*>("reaTypeNames");
            auto* declaring = dialog_->findChild<QLineEdit*>("reaDeclaringTypes");
            auto* cancel = dialog_->findChild<QPushButton*>("reaCancelPreviewButton");
            if (!types || !declaring || !cancel) return fail("missing preview controls");
            // Changing the filter on page two must start a new result at offset zero.
            declaring->setText("Demo.Internal");
            if (back->isVisible() || next->isVisible() || !output->toPlainText().isEmpty())
                return fail("filter change kept the previous page");
            run->click();
            if (!cancel->isVisible() || !cancel->isEnabled() || run->isEnabled()) return fail("no preview cancellation");
            cancel->click();
            if (!run->isEnabled() || back->isVisible() || next->isVisible()) return fail("stale navigation after cancel");
            declaring->setText("Demo.Box；Demo.Box");
            types->setText("Demo.Box");
            step_ = Filtered;
            return run->click();
        }
        auto* insert = dialog_->findChild<QPushButton*>("reaInsertButton");
        if (!insert || !insert->isEnabled() || !draft_ || !draft_->toPlainText().isEmpty())
            return fail("method preview affected the draft");
        insert->click();
        const auto draft = draft_->toPlainText();
        if (draft.count("Service/inspect_managed_members.bin") != 1 || !draft.contains("inspect_analysis_view")
            || !draft.contains("query=methods") || draft.contains("Demo.Box") || draft.contains("Step")
            || draft.contains("declaring_types") || draft.contains("type_names"))
            return fail("preview filters or results entered the draft");
        finishPreview();
    }

    void finishPreview() {
        stage("dialog.done");
        QFile verified(root_.filePath("preview-verified"));
        if (!verified.open(QIODevice::WriteOnly | QIODevice::NewOnly)) return fail("cannot record UI result");
        step_ = Finished;
        QCoreApplication::quit();
    }

    void selectMaterial(bool importing) {
        stage(importing ? "dialog.import" : "dialog.verify");
        auto* group = dialog_->findChild<QComboBox*>("reaViewGroup");
        auto* view = dialog_->findChild<QComboBox*>("reaView");
        auto* assembly = dialog_->findChild<QLineEdit*>("reaFilePath");
        auto* other = dialog_->findChild<QLineEdit*>("reaOtherPath");
        auto* left = dialog_->findChild<QRadioButton*>("reaBaseTarget");
        auto* right = dialog_->findChild<QRadioButton*>("reaOtherTarget");
        auto* error = dialog_->findChild<QLabel*>("reaError");
        auto* run = dialog_->findChild<QPushButton*>("reaPreviewButton");
        if (!group || !view || !assembly || !other || !left || !right || !error || !run || !draft_)
            return fail("missing managed inputs");
        group->setCurrentIndex(group->findData(".NET"));
        const auto operation = importing ? "import_managed_reconstruction" : "verify_managed_native_boundaries";
        view->setCurrentIndex(view->findData(operation));
        const auto format = other->accessibleDescription();
        if (view->currentIndex()<0 || !other->isVisible() || !other->text().isEmpty() ||
            left->text()!=QStringLiteral("程序集") || !right->text().contains("JSON") ||
            !format.contains("UTF-8") || !format.contains(importing ? "methods" : "native_observations") ||
            (importing && !format.contains("decompiler")) || !run->isEnabled())
            return fail("wrong assembly + JSON guidance or stale material");
        assembly->setText(importing ? "Service/Calculator.dll" : "Service/Interop.dll");
        other->setText("../q/outside.bin");
        run->click();
        if (!error->isVisible() || error->text().isEmpty()) return fail("outside material accepted");
        other->setText("Service/Native.json");
        step_ = importing ? WrongDocument : Verify;
        run->click();
    }

    void checkMaterial() {
        if (!dialog_ || !dialog_->isVisible() || !draft_ || !draft_->toPlainText().isEmpty())
            return fail("managed preview changed draft or closed");
        auto* run = dialog_->findChild<QPushButton*>("reaPreviewButton");
        auto* result = dialog_->findChild<QTextBrowser*>("reaPreviewResult");
        if (!run || !result) return fail("missing managed preview");
        if (!run->isEnabled()) return;
        const auto text = result->toPlainText();
        const QRegularExpression privateData("Omitted|HIDDEN|0x06000001|ev_[a-f0-9]{64}|HiddenSource|forty two");
        if (text.contains(privateData) || text.contains("Service/") || text.contains(root_.absolutePath()))
            return fail("private material in preview");
        if (step_ == Verify) {
            if (!text.contains("verified=1") || !text.contains("accepted=1")) return fail("no verified declaration");
            return selectMaterial(true);
        }
        if (step_ == WrongDocument) {
            if (!text.contains("decompiler") || !text.contains("methods") || text.contains("verified=1"))
                return fail("incorrect material error guidance");
            auto* other = dialog_->findChild<QLineEdit*>("reaOtherPath");
            if (!other || materialPath_.isEmpty()) return fail("no reconstruction material");
            other->setText(materialPath_);
            step_ = Import;
            return run->click();
        }
        auto* insert = dialog_->findChild<QPushButton*>("reaInsertButton");
        if (!text.contains("imported_methods=1") || !text.contains(QStringLiteral("推断")) ||
            !insert || !insert->isEnabled()) return fail("missing reconstruction conclusion");
        insert->click();
        const auto draft = draft_->toPlainText();
        if (draft.count("Service/Calculator.dll")!=1 || draft.count(materialPath_)!=1 ||
            !draft.contains("import_managed_reconstruction") || draft.contains("Service/Native.json") ||
            draft.contains("imported_methods") || draft.contains(privateData) || draft.contains("SHA-256"))
            return fail("draft lost selection or included private data");
        finishPreview();
    }

    void Update(AgentApp::AgentViewApi*) override {
        if (pending_ || step_ == Finished) return;
        if (step_ >= First && step_ <= Filtered) return checkPage();
        if (step_ == Verify || step_ == WrongDocument || step_ == Import) return checkMaterial();
        if (step_ == Project) {
            stage("project.wait");
            if (!projects_->ProjectError().isEmpty()) return fail(projects_->ProjectError());
            if (!projects_->ProjectsReady()) return;
            stage("project.open");
            pending_ = true;
            const auto path = root_.filePath("p");
            return projects_->OpenProject(path, {}, [this,path](QString error) {
                if (QThread::currentThread() != QCoreApplication::instance()->thread() || !pending_ || step_ != Project)
                    return fail("unexpected project completion");
                if (!error.isEmpty()) return fail(error);
                id_ = projects_->ActiveProjectId();
                AgentProject project;
                if (id_.isEmpty() || !projects_->CheckProjectRoot(id_, project, error) ||
                    project.id != id_ || QFileInfo(project.path) != QFileInfo(path))
                    return fail(error.isEmpty() ? QStringLiteral("project snapshot missing at completion") : error);
                stage("project.ready");
                pending_ = false;
                step_ = Unknown;
            });
        }
        if (step_ == Unknown) return preview(Outside,"INVALID_WORKSPACE");
        if (step_ == Outside) return preview(Cancel,"OUT_OF_SCOPE");
        if (step_ == Cancel) return preview(WindowCancel,"CANCELLED");
        if (step_ == WindowCancel) return preview(Manual,"CANCELLED");
        if (step_ == Manual) return preview(Open,offline_ ? QStringLiteral("REA_UNAVAILABLE") : QString{});
        // Local previews have no provider prerequisite. Wait only before thread/start.
        if (step_ == Open) {
            AgentModelProfile profile;
            QString error;
            if (!settings_->ResolveModelProfile("fixture", profile, error)) return stage("model.wait");
            if (profile.id != "fixture") return fail("wrong model profile");
            stage("model.ready");
        }
        const auto view = sessions_->Snapshot();
        if (!view["error"].toString().isEmpty()) return fail(view["error"].toString());
        if (step_ == Open && view["ready"].toBool() && view["projectId"] == id_) {
            stage("thread.open");
            step_ = Send;
            sessions_->NewThread(id_,"fixture","read-only");
        } else if (step_ == Send && view["canSend"].toBool()) {
            stage("queue.send");
            step_ = Await;
            sessions_->Send("Inspect the local fixture.");
        } else if (step_ == Send && !view["threadId"].toString().isEmpty()) {
            stage("queue.wait");
        } else if (step_ == Await && root_.exists("verified") && view["canSend"].toBool()) {
            stage("queue.done");
            QFile verified(root_.filePath("verified"));
            if (!verified.open(QIODevice::ReadOnly)) return fail("missing peer result");
            const auto evidence = QJsonDocument::fromJson(verified.readAll()).object();
            if (evidence["suite"] == "collections") return independentPage(evidence, 0);
            if (evidence["suite"] == "managed") return showPreview(evidence);
            step_ = Finished;
            QCoreApplication::quit();
        }
    }

    void Release(AgentApp::AgentViewApi*) override {
        stage("release");
        progress_.close();
    }
};
}

AgentViewInstance(ReaView)
