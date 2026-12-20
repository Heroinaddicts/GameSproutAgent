#include "IProjectModule.h"
#include "IProjectSetup.h"
#include "ISessionModule.h"
#include "../Modules/Shared/ProjectFileAccess.h"
#include "SessionTreeDriver.h"
#include <QAccessible>
#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QDockWidget>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemModel>
#include <QFrame>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLabel>
#include <QListWidget>
#include <QMainWindow>
#include <QMenu>
#include <QMessageBox>
#include <QPointer>
#include <QRadioButton>
#include <QScopedValueRollback>
#include <QStackedWidget>
#include <QToolButton>
#include <cstdio>
#ifdef Q_OS_WIN
#include <QLockFile>
#include <QProcess>
#include <qt_windows.h>
#endif

namespace {
void require(bool condition, const char* reason) {
    if (!condition) throw std::runtime_error(reason);
}
template<class T> T* control(QWidget* parent, const char* name) {
    auto* widget = parent->findChild<T*>(name);
    require(widget != nullptr, name);
    return widget;
}
// macOS can toggle a checkable button through accessibility without a click.
// Verify the displayed page as well as both button states on every transition.
void checkNavigation(QPushButton* first, QPushButton* second, QWidget* firstPage, QWidget* secondPage) {
    auto* pages = qobject_cast<QStackedWidget*>(secondPage->parentWidget());
    require(pages && pages->indexOf(firstPage)>=0 && pages->currentWidget()==firstPage,
            "Unexpected initial navigation page");
    int changes = 0, clicks = 0;
    QObject observer;
    QObject::connect(pages,&QStackedWidget::currentChanged,&observer,[&] { ++changes; });
    for (auto* button : {first,second})
        QObject::connect(button,&QPushButton::clicked,&observer,[&] { ++clicks; });
    const auto verify = [&](QPushButton* selected, int expected) {
        auto* page = selected==first ? firstPage : secondPage;
        require(changes==expected && pages->currentWidget()==page && page->isVisibleTo(pages),
                "Navigation switched to the wrong page or emitted duplicate page changes");
        for (auto* button : {first,second}) {
            auto* accessible = QAccessible::queryAccessibleInterface(button);
            require(button->isChecked()==(button==selected) && accessible &&
                    bool(accessible->state().checked)==(button==selected),
                    "Navigation did not expose exactly one checked button");
        }
    };
    verify(first,0);
    for (auto* button : {second,first}) {
        const int next = changes+1;
        button->toggle();
        verify(button,next);
        button->toggle();
        verify(button,next);
        require(!clicks,"Toggle regression accidentally exercised clicked");
    }
    for (auto* button : {second,first}) {
        const int next = changes+1;
        auto* actions = QAccessible::queryAccessibleInterface(button)->actionInterface();
        require(actions && actions->actionNames().contains(QAccessibleActionInterface::toggleAction()),
                "Checkable navigation is missing its accessibility toggle");
        actions->doAction(QAccessibleActionInterface::toggleAction());
        verify(button,next);
        actions->doAction(QAccessibleActionInterface::toggleAction());
        verify(button,next);
    }
    second->click();
    verify(second,5);
    second->click();
    verify(second,5);
    for (int i=0;i<2;++i) {
        QKeyEvent press(QEvent::KeyPress,Qt::Key_Space,Qt::NoModifier);
        QKeyEvent release(QEvent::KeyRelease,Qt::Key_Space,Qt::NoModifier);
        QCoreApplication::sendEvent(first,&press);
        QCoreApplication::sendEvent(first,&release);
        verify(first,6);
    }
}
template<class Pending> void waitWhile(Pending pending) {
    QElapsedTimer timer;
    timer.start();
    while (pending()) {
        require(timer.elapsed() < 10000, "project dialog operation timed out");
        QCoreApplication::processEvents();
    }
}
void saveForm(QPointer<QDialog> form, const char* action) {
    control<QPushButton>(form, action)->click();
    waitWhile([&] { return form && form->isVisible() && form->property("projectSaving").toBool(); });
}
QStringList listedDirectories(QWidget* form) {
    auto* list = control<QListWidget>(form, "additionalDirectoryList");
    QStringList paths;
    for (int i = 0; i < list->count(); ++i) {
        const auto* item = list->item(i);
        require(item->toolTip() == item->text(), "full directory path missing from tooltip");
        paths.append(QDir::fromNativeSeparators(item->text()));
    }
    return paths;
}
void addDirectory(QWidget* form, const QString& path, bool pressReturn = false) {
    auto expected = listedDirectories(form);
    expected.append(path);
    auto* input = control<QLineEdit>(form, "additionalDirectoryInput");
    auto* add = control<QPushButton>(form, "addAdditionalDirectory");
    require(input->isEnabled() && control<QPushButton>(form, "browseProjectAdditionalDirectory")->isVisible(),
            "additional directory controls unavailable");
    input->setText(QDir::toNativeSeparators(path));
    if (pressReturn) {
        QKeyEvent key(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
        QCoreApplication::sendEvent(input, &key);
    } else add->click();
    require(input->text().isEmpty() && !add->isEnabled() && listedDirectories(form) == expected &&
            control<QListWidget>(form, "additionalDirectoryList")->isVisible() && !form->property("projectSaving").toBool(),
            "directory was not appended or unexpectedly submitted the form");
}
void removeDirectory(QWidget* form, int index) {
    auto expected = listedDirectories(form);
    require(index >= 0 && index < expected.size(), "missing directory to remove");
    expected.removeAt(index);
    control<QListWidget>(form, "additionalDirectoryList")->setCurrentRow(index, QItemSelectionModel::ClearAndSelect);
    control<QPushButton>(form, "removeAdditionalDirectory")->click();
    require(listedDirectories(form) == expected, "removed the wrong directory");
}
QDir externalBase(const QDir& work) {
    auto base = QDir::fromNativeSeparators(qEnvironmentVariable("AGENTAPP_TEST_MAPPED_OUTPUT"));
    if (base.isEmpty()) base = work.absolutePath();
#ifdef Q_OS_WIN
    else {
        const auto root = QDir::toNativeSeparators(base.left(3));
        require(base.mid(1, 2) == ":/" && GetDriveTypeW(reinterpret_cast<LPCWSTR>(root.utf16())) == DRIVE_REMOTE,
                "AGENTAPP_TEST_MAPPED_OUTPUT must point to a mapped network drive");
        base[0] = base.at(0).toUpper();
    }
#endif
    // The fixture's nonce is stable across the three processes. Never canonicalize a mapped drive to UNC.
    return QDir(base);
}

class ProjectSetupView final : public AgentApp::IAgentView {
    QMainWindow* window_ = nullptr;
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    const QDir run_{QFileInfo(qApp->property("agentapp.dataDirectory").toString()).absolutePath()};
    const QDir root_{qEnvironmentVariable("AGENT_SETUP_WORK")};
    const QString pass_ = qEnvironmentVariable("AGENT_SETUP_PASS");
    QString external_, local_, secondary_, removable_;
    const QString relative_ = QStringLiteral("reports/本地 汇总");
    const QString renamed_ = QStringLiteral("本地报表");
    QPointer<QDialog> dialog_;
    QFrame *runtime_ = nullptr, *editor_ = nullptr;
    bool updating_ = false;
    int step_ = 0;

#ifdef Q_OS_WIN
    void BeforeInitialize(AgentApp::AgentViewApi*) override {
        if (pass_ != "create") return;
        // All BeforeInitialize hooks run before ProjectModule takes the profile lock.
        // Copy Qt's real record for this PID and executable, without a live owner.
        const auto marker = run_.filePath("profile/client.lock");
        const auto source = run_.filePath("previous.lock");
        QLockFile previous(source);
        require(previous.tryLock(0) && QFile::copy(source, marker), "cannot seed stale profile lock");
        qint64 pid = 0;
        QString host, name;
        // Qt records the executable name. Both launchers share the AgentApp data namespace.
        const auto process = QFileInfo(QCoreApplication::applicationFilePath()).completeBaseName();
        require(QLockFile(marker).getLockInfo(&pid, &host, &name) &&
                pid == QCoreApplication::applicationPid() && name == process,
                "stale lock must have the current PID and process name");
    }

    void checkProfileExclusion() {
        // The first host has recovered the stale marker. Its live lock must exclude a second host.
        QProcess other;
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert("AGENTAPP_STARTUP_TRACE", "1");
        env.insert("QT_QPA_PLATFORM", "offscreen");
        other.setProcessEnvironment(env);
        other.start(QCoreApplication::applicationFilePath(), {"--smoke-test"});
        require(other.waitForFinished() && other.exitStatus() == QProcess::NormalExit && other.exitCode() == 1,
                "second host did not reject the occupied profile");
        const auto trace = other.readAllStandardError();
        require(trace.contains("phase=plugin_initialize event=failed") && trace.contains("ProjectModule.dll"),
                "second host failed outside ProjectModule initialization");
    }
#endif

    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api,projects_,ProjectModule) && AgentGetModule(api,sessions_,SessionModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        const auto base = externalBase(root_);
        external_ = base.filePath(QStringLiteral("外部交付 %1/报告 数据").arg(root_.dirName()));
        // On a mapped project keep one additional directory on the local fixture volume.
        const auto secondaryBase = root_.path() == run_.path() ? base : run_;
        secondary_ = secondaryBase.filePath(QStringLiteral("agent-setup-%1").arg(root_.dirName()));
        const QDir work(root_.absolutePath());
        local_ = work.filePath(QStringLiteral("共享 资源"));
        removable_ = work.filePath(QStringLiteral("旧版 资料"));
        if (pass_ == "create") {
#ifdef Q_OS_WIN
            checkProfileExclusion();
#endif
            require(work.mkdir(local_) && work.mkdir(removable_) && secondaryBase.mkdir(secondary_), "cannot prepare workspaces");
            QFile marker(QDir(removable_).filePath("keep.txt"));
            require(marker.open(QIODevice::WriteOnly | QIODevice::NewOnly) && marker.write("keep") == 4, "marker write failed");
        }
        for (auto* w : QApplication::topLevelWidgets())
            if ((window_ = qobject_cast<QMainWindow*>(w))) {
                window_->setAttribute(Qt::WA_DontShowOnScreen);
                window_->resize(1500, 900);
                window_->resizeDocks({control<QDockWidget>(window_, "HierarchyUI")}, {340}, Qt::Horizontal);
                break;
            }
    }
    void open(const QString& folder) {
        auto* button = control<QPushButton>(window_, "newProjectButton");
        require(button->isEnabled(), "new project button disabled");
        button->click();
        dialog_.clear();
        for (auto* widget : QApplication::topLevelWidgets())
            if (widget->objectName() == "projectSetupDialog" && widget->isVisible())
                dialog_ = qobject_cast<QDialog*>(widget);
        if (!dialog_) std::fprintf(stderr, "No visible setup dialog at step %d\n", step_);
        require(dialog_ && dialog_->objectName() == "projectSetupDialog", "new project dialog did not open");
        require(listedDirectories(dialog_).isEmpty(), "new project inherited other workspaces");
        control<QLineEdit>(dialog_, "setupRoot")->setText(root_.filePath(folder));
        require(control<QLineEdit>(dialog_, "setupName")->text() == folder, "directory name suggestion missing");
        auto* output = control<QLineEdit>(dialog_, "projectOutputDirectory");
        require(output->text().isEmpty() && QDir::fromNativeSeparators(output->placeholderText()) == root_.filePath(folder + "/Output"),
                "new project output default does not follow the root");
    }
    QFrame* add(const QString& name, const QString& duty) {
        control<QPushButton>(dialog_, "addSetupChild")->click();
        auto* card = dialog_->findChildren<QFrame*>("childSetupCard").last();
        control<QLineEdit>(card, "childName")->setText(name);
        control<QLineEdit>(card, "childDuty")->setText(duty);
        return card;
    }
    void scopes(QFrame* card, const QStringList& dirs) {
        control<QPushButton>(card, "chooseSetupScopes")->click();
        QDialog* picker = nullptr;
        for (auto* item : dialog_->findChildren<QDialog*>("scopePicker"))
            if (item->isVisible()) picker = item;
        require(picker && picker->objectName() == "scopePicker", "scope picker missing");
        auto* view = control<QTreeView>(picker, "scopeTree");
        auto* model = qobject_cast<QFileSystemModel*>(view->model());
        require(model && model->filePath(view->rootIndex()) == root_.filePath("Engine"), "wrong picker root");
        for (const auto& dir : dirs) {
            auto index = model->index(root_.filePath("Engine/" + dir));
            require(index.isValid() && model->setData(index, Qt::Checked, Qt::CheckStateRole), "cannot select directory");
        }
        control<QPushButton>(picker, "acceptScopes")->click();
        require(control<QLineEdit>(card, "childScopes")->text().contains(dirs.last()), "picker result lost");
    }
    void submit() { saveForm(dialog_, "confirmProject"); }
    void invalid(const QString& message) {
        submit();
        require(dialog_ && dialog_->isVisible() && control<QLabel>(dialog_, "setupError")->text().contains(message) &&
                projects_->Projects().size() == 1, "invalid input partially applied or wrong feedback");
    }
    void checkProjects(const QString& first, const QString& second, const QString& firstDirectory) const {
        QFile file(run_.filePath("profile/projects.json"));
        require(file.open(QIODevice::ReadOnly), "cannot read saved projects");
        const auto rows = QJsonDocument::fromJson(file.readAll()).object()["projects"].toArray();
        const auto projects = projects_->Projects();
        require(rows.size() == 2 && projects.size() == 2 && projects_->ActiveProjectId() == projects.last().id,
                "output edit lost or switched projects");
        const auto active = sessions_->Sessions(projects.last().id);
        require(!active.isEmpty() && sessions_->ActiveSessionId(projects.last().id) == active.first().id,
                "project edit switched the active session");
        require(!QFileInfo::exists(external_), "project configuration created the external output directory");
        QFile marker(QDir(removable_).filePath("keep.txt"));
        require(marker.open(QIODevice::ReadOnly) && marker.readAll() == "keep", "removing a directory affected its files");
        for (int i = 0; i < 2; ++i) {
            const auto& project = projects[i];
            const auto expected = QDir(project.path).absoluteFilePath(i == 0 ? first : second);
            require(QDir::isAbsolutePath(project.outputDirectory) &&
                    QDir::fromNativeSeparators(project.outputDirectory) == expected, "wrong project output directory");
            const auto row = rows[i].toObject();
            const auto directories = i == 0 ? QStringList{firstDirectory} : QStringList{local_, secondary_};
            require(project.path == root_.filePath(i == 0 ? "Empty" : "Engine"),
                    "Project root lost the selected drive or directory spelling");
            if (run_.path() != root_.path()) {
                const auto drive = ProjectFileAccess::DriveBinding::forPath(project.path);
                require(drive.available() && drive.mapped() && !drive.identity().isEmpty() &&
                        project.rootDriveIdentity == drive.identity() && row["rootDriveIdentity"] == drive.identity(),
                        "Mapped root identity missing or changed during project edit or restart");
            }
            require(project.additionalDirectories == directories &&
                    row["additionalDirectories"].toArray() == QJsonArray::fromStringList(directories),
                    "workspace list changed in memory or projects.json");
            require(row["id"] == project.id && row["name"] == project.name && row["path"] == project.path &&
                    row["outputDirectory"] == project.outputDirectory, "projects.json has different project settings");
            require(!QFileInfo::exists(expected) || (QFileInfo(expected).isDir() &&
                    !QDirIterator(expected, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories).hasNext()),
                    "configuring output created result files");
        }
    }
    void editInactiveProject(QTreeWidget* tree, bool cancel) {
        const auto before = projects_->Projects().first();
        const auto session = sessions_->ActiveSessionId(before.id);
        auto* selected = tree->currentItem();
        auto* row = tree->topLevelItem(0);
        auto* button = qobject_cast<QToolButton*>(tree->itemWidget(row, 1));
        require(button && button->menu(), "missing inactive project actions");
        auto* edit = button->menu()->findChild<QAction*>("editProject");
        require(edit && button->menu()->actions().contains(edit) && edit->isEnabled() && edit->isVisible() &&
                edit->text() == QStringLiteral("编辑项目…"), "missing edit project action");
        edit->trigger();
        QPointer<QDialog> form = control<QDialog>(window_, "editProjectDialog");
        auto* name = control<QLineEdit>(form, "editProjectName");
        auto* root = control<QLineEdit>(form, "editProjectRoot");
        auto* output = control<QLineEdit>(form, "editOutputDirectory");
        require(name->isVisible() && name->text() == before.name && root->isReadOnly() && root->isVisible() &&
                QDir::fromNativeSeparators(root->text()) == before.path &&
                QDir::fromNativeSeparators(output->text()) == before.outputDirectory,
                "wrong editor target or editable project root");
        auto* error = control<QLabel>(form, "outputDirectoryError");
        require(listedDirectories(form) == before.additionalDirectories, "project editor lost additional directories");
        addDirectory(form, cancel ? removable_ : local_);
        removeDirectory(form, 0);
        if (cancel) {
            name->setText("cancelled");
            output->setText(root_.filePath("not-a-directory/nested"));
            auto* open = control<QPushButton>(form, "openOutputDirectory");
            open->click();
            require(!open->isEnabled(), "opening a directory did not defer disk checks");
            output->setText(relative_);
            waitWhile([&] { return form && !open->isEnabled(); });
            require(form && !error->isVisible(), "stale directory check overwrote corrected input");
            output->setText(root_.filePath("not-a-directory/nested"));
            open->click();
            waitWhile([&] { return form && !open->isEnabled(); });
            require(form && form->isVisible() && error->isVisible() && !error->text().isEmpty(),
                    "invalid directory lacked feedback");
            output->setText(QDir::toNativeSeparators(QDir(external_).filePath(QStringLiteral("取消"))));
            auto* save = control<QPushButton>(form, "saveProject");
            auto* discard = control<QPushButton>(form, "cancelProjectEdit");
            save->click();
            require(form && form->property("projectSaving").toBool() && !save->isEnabled() && !name->isEnabled() &&
                    !output->isEnabled() && !control<QLineEdit>(form, "additionalDirectoryInput")->isEnabled() &&
                    !control<QListWidget>(form, "additionalDirectoryList")->isEnabled() && discard->isEnabled(),
                    "cannot cancel pending project validation or workspaces still editable");
            discard->click();
            require((!form || !form->isVisible()) && projects_->Projects().first().name == renamed_ &&
                    tree->currentItem() == selected, "cancel changed the project or selection");
            checkProjects(relative_, external_, local_);
            return;
        }
        const auto rejected = [&](const QString& reason) {
            saveForm(form, "saveProject");
            require(form && form->isVisible() && error->isVisible() && error->text().contains(reason) &&
                    projects_->Projects().first().name == before.name && row->text(0) == before.name,
                    "invalid edit changed the project or lacked feedback");
            checkProjects("reports", external_, removable_);
        };
        name->setText("   ");
        output->setText(relative_);
        rejected(QStringLiteral("项目名称"));
        name->setText("  " + renamed_ + "  ");
        require(!error->isVisible(), "stale name error after correction");
        addDirectory(form, before.path);
        rejected(QStringLiteral("已添加"));
        removeDirectory(form, 1);
        require(!error->isVisible(), "stale directory error after removal");
        output->setText("../outside");
        rejected(QStringLiteral("输出目录"));
        output->setText(relative_);
        require(!error->isVisible(), "stale output error after correction");
        require(form->grab().save(run_.filePath("project-edit.png")), "editor capture failed");
        saveForm(form, "saveProject");
        const auto after = projects_->Projects().first();
        require((!form || !form->isVisible()) && after.id == before.id && after.path == before.path && after.name == renamed_ &&
                sessions_->ActiveSessionId(before.id) == session && tree->currentItem() == selected,
                "project edit changed identity, selection or root");
        require(row->text(0) == renamed_ && button->toolTip().contains(renamed_) &&
                button->accessibleName().contains(renamed_), "project tree retained old name");
        auto* remove = button->menu()->findChild<QAction*>("removeProject");
        require(remove, "missing removal shortcut");
        remove->trigger();
        auto* confirm = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        require(confirm && confirm->text().contains(renamed_), "removal prompt retained old name");
        confirm->reject();
    }
    void verifyOutputs(QTreeWidget* tree, QTreeWidgetItem* engine) {
        const auto projects = projects_->Projects();
        auto* setup = dynamic_cast<IProjectSetup*>(projects_);
        require(setup, "missing project setup service");
        if (pass_ == "create") {
            checkProjects("Output", external_, removable_);
            QString error;
            require(setup->SetOutputDirectory(projects.first().id, "reports", error), qPrintable(error));
            editInactiveProject(tree, false);
            checkProjects(relative_, external_, local_);
            for (const auto& invalid : QStringList{root_.filePath("not-a-directory"), "../outside"}) {
                error.clear();
                require(!setup->SetOutputDirectory(projects.last().id, invalid, error) && !error.isEmpty(),
                        "accepted a file or escaping relative path as output directory");
                checkProjects(relative_, external_, local_);
            }
            QFile blocked(root_.filePath("not-a-directory"));
            require(blocked.open(QIODevice::ReadOnly) && blocked.readAll() == "Existing file, keep intact.",
                    "invalid output overwrote an existing file");
            return;
        }
        const bool reset = pass_ == "reset";
        checkProjects(relative_, reset ? "Output" : external_, local_);
        // The next save passes through the same queue, so a late commit after cancellation is observable.
        if (!reset) editInactiveProject(tree, true);
        auto* row = reset ? tree->topLevelItem(0) : engine;
        auto* button = qobject_cast<QToolButton*>(tree->itemWidget(row, 1));
        require(button && button->menu(), "missing project actions");
        auto* action = button->menu()->findChild<QAction*>("editProjectOutputDirectory");
        require(action && button->menu()->actions().contains(action) && action->isEnabled() && action->isVisible(),
                "missing output directory action");
        action->trigger();
        QPointer<QDialog> form = control<QDialog>(window_, "outputDirectoryDialog");
        require(!form->findChild<QLineEdit*>("additionalDirectoryInput"), "output shortcut edits project workspaces");
        auto* input = control<QLineEdit>(form, "editOutputDirectory");
        const auto expected = reset ? QDir(projects.first().path).filePath(relative_) : external_;
        require(input->isVisible() && QDir::fromNativeSeparators(input->text()) == expected,
                "project menu did not restore the custom output directory");
        if (reset) {
            // Editing the inactive project must neither select it nor persist a cancelled change.
            input->setText("cancelled");
            control<QPushButton>(form, "cancelOutputDirectory")->click();
        } else {
            input->setText(root_.filePath("not-a-directory/nested"));
            saveForm(form, "saveOutputDirectory");
            require(form && form->isVisible(), "invalid output closed the dialog");
            auto* error = control<QLabel>(form, "outputDirectoryError");
            require(error->isVisible() && !error->text().isEmpty(), "invalid edit lacked feedback");
            checkProjects(relative_, external_, local_);
            control<QPushButton>(form, "resetOutputDirectory")->click();
            require(input->text().isEmpty() && !error->isVisible(), "reset did not clear the invalid output");
            checkProjects(relative_, external_, local_);
            saveForm(form, "saveOutputDirectory");
        }
        require(!form || !form->isVisible(), "output edit dialog did not close");
        checkProjects(relative_, "Output", local_);
        require(projects_->Projects().first().name == renamed_, "cancelled validation committed a rename");
    }
    void verify(bool restore) {
        const auto projects = projects_->Projects();
        require(projects.size() == 2 && projects.first().name == (restore ? renamed_ : QStringLiteral("Empty")),
                "unexpected project count or lost edited name");
        const auto bare = sessions_->Sessions(projects.first().id);
        require(bare.size() == 1 && bare.first().parentSessionId.isEmpty(), "main-only project incorrect");
        const auto project = projects.last();
        require(project.name == "Engine Studio" && project.id == projects_->ActiveProjectId() &&
                projects_->ExecutionMode() == ProjectCollaborationMode::Serial, "incorrect active project");
        const auto ss = sessions_->Sessions(project.id);
        require(ss.size() == 3 && ss[0].parentSessionId.isEmpty() && sessions_->ActiveSessionId(project.id) == ss[0].id,
                "main session missing or wrong selection");
        require(ss[0].modelProfileId == "long" && ss[1].modelProfileId == "compact" && ss[2].modelProfileId.isEmpty(),
                "Project setup lost independent model selections");
        require(control<QLabel>(window_, "modelWindow")->text() == "1M" && !window_->findChild<QComboBox*>("contextBudget"),
                "Main session must show its model window read-only before first use");
        auto* tree = control<QTreeWidget>(window_, "sessionTree");
        auto* main = SessionTreeDriver::row(tree, ss[0].id);
        require(tree->currentItem() == main && main->parent()->text(0) == project.name &&
                main->parent()->isExpanded() && main->isExpanded(), "main session not selected or tree collapsed");
        const QStringList expectedNames{"Runtime","Editor"};
        const QList<QStringList> directories{{"Runtime","Shared/Api"},{"Editor","Shared/Api"}};
        const QStringList duties{QStringLiteral("维护运行时"),QStringLiteral("开发编辑器")};
        QStringList ids{projects.first().id, bare.first().id, project.id, ss[0].id};
        for (int i = 0; i < 2; ++i) {
            const auto& s = ss[i+1];
            require(s.parentSessionId == ss[0].id && s.name == expectedNames[i] &&
                    s.relativeDirectories == directories[i] && s.relativeDirectory == directories[i].first() &&
                    s.responsibility == duties[i], "persisted assignment mismatch");
            auto* node = SessionTreeDriver::row(tree, s.id);
            require(node->parent() == main && node->isExpanded() && node->childCount() > 0 &&
                    node->toolTip(0).contains(duties[i]), "tree missing child, agent or duty");
            const auto labelWidth = tree->columnWidth(0) - 3 * tree->indentation() - tree->iconSize().width() - 10;
            require(tree->fontMetrics().horizontalAdvance(s.name) <= labelWidth, "child session name truncated");
            ids.append(s.id);
        }
        QFile evidence(run_.filePath("identity"));
        if (restore) {
            require(evidence.open(QIODevice::ReadOnly) && evidence.readAll() == ids.join('\n').toUtf8(), "restart changed IDs");
        } else {
            require(evidence.open(QIODevice::WriteOnly) && evidence.write(ids.join('\n').toUtf8()) > 0, "identity write failed");
            require(window_->grab().save(run_.filePath("project-tree.png")), "tree capture failed");
        }
        verifyOutputs(tree, main->parent());
        const auto saved = projects_->Projects().last();
        for (const auto& directory : QStringList{secondary_, saved.outputDirectory}) {
            const auto drive = ProjectFileAccess::DriveBinding::forPath(directory);
            const auto identity = saved.driveIdentityFor(directory);
            const auto child = saved.driveIdentityFor(QDir(directory).filePath("report.md"));
            require(!identity.isNull() && drive.matches(identity) && !child.isNull() && child == identity,
                    "A configured directory or its document lost the drive binding");
        }
        if (run_.path() != root_.path()) {
            require(saved.driveIdentityFor(secondary_).isEmpty() && saved.driveIdentityFor(secondary_ + "-other").isNull(),
                    "Local directory binding was lost or applied to an unrelated sibling");
        }
        if (pass_ == "reset" && (run_.path() != root_.path() || !qEnvironmentVariableIsEmpty("AGENTAPP_TEST_MAPPED_OUTPUT")))
            require(QDir().rmdir(secondary_), "cannot remove empty workspace fixture");
        std::puts("Verified project setup, additional workspaces and independent output directories");
        step_ = 99;
        window_->close();
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (step_ == 99 || updating_) return;
        QScopedValueRollback<bool> guard(updating_, true);
        if (pass_ != "create") { verify(true); return; }
        switch (step_++) {
        case 0: {
            require(projects_->Projects().isEmpty(),"Navigation fixture must start without a project");
            auto* home = control<QPushButton>(window_,"workbenchHome");
            auto* board = control<QPushButton>(window_,"workbenchBoard");
            auto* page = control<QWidget>(window_,"boardPage");
            auto* stack = qobject_cast<QStackedWidget*>(page->parentWidget());
            require(stack && stack->currentWidget()->isAncestorOf(control<QWidget>(window_,"messageInput")),
                    "Expected the workbench before opening the board");
            checkNavigation(home,board,stack->currentWidget(),page);
            board->toggle();
            checkNavigation(control<QPushButton>(page,"mapTab"),control<QPushButton>(page,"ticketsTab"),
                            control<QWidget>(page,"relationshipMap"),control<QWidget>(page,"ticketLanes"));
            home->toggle();
            require(home->isChecked() && !board->isChecked() && stack->currentWidget()!=page,
                    "Returning from the board did not restore the workbench");
            open("Empty");
            addDirectory(dialog_, local_);
            dialog_->reject();
            require(projects_->Projects().isEmpty(), "cancel created a project");
            break;
        }
        case 1:
            open("Empty");
            control<QLineEdit>(dialog_, "additionalDirectoryInput")->setText(QDir::toNativeSeparators(removable_));
            submit();
            require(projects_->Projects().size() == 1 && (!dialog_ || !dialog_->isVisible()), "could not create main-only project");
            break;
        case 2:
            open("Empty");
            invalid(QStringLiteral("已经"));
            dialog_->reject();
            break;
        case 3: {
            open("Engine");
            control<QLineEdit>(dialog_, "setupName")->setText("Engine Studio");
            for (const auto& path : QStringList{"relative", root_.filePath("not-a-directory"), root_.filePath("missing")}) {
                addDirectory(dialog_, path);
                invalid(QStringLiteral("附加工作目录"));
                removeDirectory(dialog_, 0);
            }
            require(!QFileInfo::exists(root_.filePath("missing")), "additional directory was created during validation");
            addDirectory(dialog_, local_);
            addDirectory(dialog_, secondary_, true);
            addDirectory(dialog_, local_ + "/.");
            invalid(QStringLiteral("已添加"));
            removeDirectory(dialog_, 2);
            require(!dialog_->findChild<QRadioButton*>("setupParallel"), "project contains a global setting");
            auto* mainModel = control<QComboBox>(dialog_, "mainModelProfile");
            mainModel->setCurrentIndex(mainModel->findData("long"));
            runtime_ = add("Runtime", QStringLiteral("维护运行时"));
            auto* childModel = control<QComboBox>(runtime_, "childModelProfile");
            childModel->setCurrentIndex(childModel->findData("compact"));
            auto* disposable = add("Unused", "Unused");
            control<QPushButton>(disposable, "removeSetupChild")->click();
            editor_ = add("Editor", QStringLiteral("开发编辑器"));
            scopes(runtime_, {"Runtime","Shared/Api"});
            invalid(QStringLiteral("第 2 个"));
            break;
        }
        case 4:
            scopes(editor_, {"Editor","Shared/Api"});
            control<QLineEdit>(editor_, "childName")->setText("runtime");
            invalid(QStringLiteral("重复"));
            control<QLineEdit>(editor_, "childName")->setText("Editor");
            break;
        case 5:
            control<QLineEdit>(dialog_, "projectOutputDirectory")->setText(root_.filePath("not-a-directory"));
            invalid(QStringLiteral("输出目录"));
            control<QLineEdit>(dialog_, "projectOutputDirectory")->setText(QDir::toNativeSeparators(external_));
            require(dialog_->grab().save(run_.filePath("project-setup.png")), "form capture failed");
            submit();
            require(!dialog_ || !dialog_->isVisible(), "complete setup rejected");
            break;
        default: verify(false);
        }
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(ProjectSetupView)
