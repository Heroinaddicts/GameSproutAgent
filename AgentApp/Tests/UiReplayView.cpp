#include "AgentLauncherApi.h"
#include <QAction>
#include <QAbstractButton>
#include <QApplication>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFontDatabase>
#include <QFontMetrics>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMainWindow>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTextBrowser>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>
#include <cstdio>
#include <stdexcept>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace {
void check(bool ok, const QString& why) {
    if (!ok) throw std::runtime_error(why.toStdString());
}

#ifdef Q_OS_WIN
void installOffscreenFont() {
    // Qt's offscreen backend has no desktop font collection. Keep this local
    // to the isolated test process and load only from the Windows font folder.
    wchar_t directory[MAX_PATH + 1];
    const auto size = GetWindowsDirectoryW(directory, MAX_PATH + 1);
    check(size > 0 && size <= MAX_PATH, "cannot locate system font directory");
    const QDir fonts(QString::fromWCharArray(directory, size) + "/Fonts");
    for (auto* file : {"msyh.ttc", "simhei.ttf", "simsun.ttc"}) {
        const auto id = QFontDatabase::addApplicationFont(fonts.filePath(file));
        if (id < 0) continue;
        for (const auto& family : QFontDatabase::applicationFontFamilies(id)) {
            QFont font(family);
            font.setPixelSize(14);
            const QFontMetrics metrics(font);
            if (!metrics.inFont(u'会') || !metrics.inFont(u'话') || !metrics.inFont(u'A')) continue;
            if (QString::fromLatin1(file) == "msyh.ttc")
                QFontDatabase::addApplicationFont(fonts.filePath("msyhbd.ttc"));
            QFontDatabase::addApplicationFont(fonts.filePath("consola.ttf"));
            QApplication::setFont(font);
            qApp->setStyleSheet(qApp->styleSheet() + QStringLiteral("\nQWidget { font-family:\"%1\"; }").arg(family));
            return;
        }
    }
    check(false, "no system font covers both Chinese and Latin");
}
#endif

void click(QWidget* widget, QPoint point = {}) {
    check(widget && widget->isVisible() && widget->isEnabled(), "control unavailable");
    if (point.isNull()) point = widget->rect().center();
    check(widget->rect().contains(point), "offscreen click");
    for (auto type : {QEvent::MouseButtonPress, QEvent::MouseButtonRelease}) {
        QMouseEvent event(type, QPointF(point), QPointF(widget->mapToGlobal(point)), Qt::LeftButton,
                          type == QEvent::MouseButtonPress ? Qt::LeftButton : Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(widget, &event);
    }
}

class UiReplayView final : public AgentApp::IAgentView {
    enum Phase { Start, Model, Spare, CheckList, ListReady, Project, Permission, Create, Creating, Compose, Approve, Decline, Result,
                 Running, Stop, Interrupted, Child, Inspect, InspectWide, Parent, Returning, Older, Narrow, ChooseOther,
                 Other, RemoveService, Reconnect, Confirm, Restored, Replace, Replaced, Rename, Renamed,
                 CancelRemoval, RemoveThread, ConfirmRemoval, Removed, CancelProject, RemoveProject,
                 ConfirmProject, SpareOnly, DeleteSpare, Empty, Finished } phase_ = Start;
    QMainWindow* window_ = nullptr;
    QElapsedTimer elapsed_;
    QDir root_;
    const QString draft_ = QStringLiteral("稍后补上发布日期。");

    template<class T> T* get(const char* name) const {
        auto* widget = window_->findChild<T*>(name);
        check(widget, QStringLiteral("missing widget ") + name);
        return widget;
    }
    void press(const char* name) { click(get<QPushButton>(name)); }
    void releaseReply(const QString& stage) {
        QFile marker(root_.filePath(stage + "-released"));
        check(marker.open(QIODevice::WriteOnly | QIODevice::NewOnly), "cannot acknowledge pending RPC");
    }
    void context(QTreeWidgetItem* item) {
        auto* tree = get<QTreeWidget>("sessionTree");
        tree->scrollToItem(item);
        const auto pos = tree->visualItemRect(item).center();
        QContextMenuEvent menu(QContextMenuEvent::Mouse,pos,tree->viewport()->mapToGlobal(pos));
        QApplication::sendEvent(tree->viewport(),&menu);
    }
    QTreeWidgetItem* row(const QString& id) const {
        for (QTreeWidgetItemIterator it(get<QTreeWidget>("sessionTree")); *it; ++it)
            if ((*it)->data(0, Qt::UserRole).toString() == id) return *it;
        return nullptr;
    }
    void select(const QString& id) {
        auto* tree = get<QTreeWidget>("sessionTree");
        auto* item = row(id);
        check(item, "thread missing");
        tree->scrollToItem(item);
        const auto rect = tree->visualItemRect(item);
        check(rect.isValid(), "hidden thread");
        click(tree->viewport(), rect.center());
    }
    void capture(const QString& name) {
#ifdef Q_OS_WIN
        const auto metrics = get<QTextBrowser>("messageHistory")->fontMetrics();
        check(metrics.inFont(u'项') && metrics.inFont(u'目') && metrics.inFont(u'G'), "missing UI glyphs");
#endif
        for (auto* key : {"sessionTree", "messageHistory", "messageInput", "sessionModelProfile",
                          "sessionSkill", "sessionPermission", "sendButton", "workbenchSettings"}) {
            auto* w = get<QWidget>(key);
            check(w->isVisible() && w->width() > 20 && w->height() > 10 &&
                  window_->rect().contains(QRect(w->mapTo(window_, QPoint()), w->size())),
                  QStringLiteral("clipped widget ") + key);
        }
        check(window_->grab().save(root_.filePath(name + ".png")), "screenshot failed");
    }
    void cancel(const char* key) {
        auto* box = get<QMessageBox>(key);
        check(box->defaultButton() == box->button(QMessageBox::Cancel), "unsafe default");
        click(box->button(QMessageBox::Cancel));
    }

public:
    bool Initialize(AgentApp::AgentViewApi*) override { return true; }
    bool Launch(AgentApp::AgentViewApi*) override {
        root_ = QDir(qEnvironmentVariable("AGENT_FIXTURE_ROOT"));
        elapsed_.start();
        if (!root_.isAbsolute() || !root_.exists("project") || QGuiApplication::platformName() != "offscreen")
            return false;
#ifdef Q_OS_WIN
        installOffscreenFont();
#endif
        return true;
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (phase_ == Finished) return;
        check(elapsed_.elapsed() < 30000, QStringLiteral("workbench timed out at phase %1: %2").arg(int(phase_))
            .arg(window_ ? get<QLabel>("sessionStatus")->text() : QString{}));
        if (!window_) {
            for (auto* w : QApplication::topLevelWidgets())
                if (w->isVisible() && qobject_cast<QMainWindow*>(w)) window_ = qobject_cast<QMainWindow*>(w);
            if (!window_) return;
            window_->resize(1180,760);
            return;
        }
        auto* tree = get<QTreeWidget>("sessionTree");
        auto* input = get<QPlainTextEdit>("messageInput");
        auto* send = get<QPushButton>("sendButton");
        auto* stop = get<QPushButton>("interruptButton");
        auto* skill = get<QComboBox>("sessionSkill");
        auto* permission = get<QComboBox>("sessionPermission");
        auto* earlier = get<QPushButton>("loadEarlierButton");
        const auto text = get<QTextBrowser>("messageHistory")->toPlainText();
        const auto actions = get<QTextBrowser>("agentActivities")->toPlainText();
        auto* erase = get<QPushButton>("deleteThreadButton");
        switch (phase_) {
        case Start:
            check(!send->isEnabled() && tree->topLevelItemCount() == 0, "not an isolated empty project list");
            press("workbenchSettings");
            phase_ = Model;
            break;
        case Model: {
            press("modelAdd");
            get<QLineEdit>("modelProfileName")->setText(QStringLiteral("离线示例"));
            auto* url = get<QLineEdit>("modelBaseUrl");
            url->setText("http://127.0.0.1:9/first");
            get<QLineEdit>("modelId")->setText("fixture-model");
            auto* key = get<QLineEdit>("modelApiKey");
            key->setText("fixture-only");
            url->setText("http://127.0.0.1:9/chosen");
            check(key->echoMode() == QLineEdit::Password && key->text().isEmpty(), "service change retained key");
            if (get<QPushButton>("modelMakeDefault")->isEnabled()) press("modelMakeDefault");
            press("modelAdd");
            get<QLineEdit>("modelProfileName")->setText(QStringLiteral("独立服务"));
            url->setText("http://127.0.0.1:9/other");
            get<QLineEdit>("modelId")->setText("fixture-other");
            press("modelSave");
            check(!get<QDialog>("modelSettingsDialog")->isVisible(), "model settings rejected");
            press("newProjectButton");
            phase_ = Spare;
            break;
        }
        case Spare:
            get<QLineEdit>("projectRoot")->setText(root_.filePath("spare"));
            press("createProjectButton");
            phase_ = CheckList;
            break;
        case CheckList:
            if (!root_.exists("list-pending") || tree->topLevelItemCount() != 1) return;
            check(!get<QPushButton>("removeProjectButton")->isEnabled(), "unverified project could be removed");
            context(tree->topLevelItem(0));
            check(!get<QAction>("removeProjectButtonAction")->isEnabled(), "menu bypassed pending list");
            releaseReply("list");
            phase_ = ListReady;
            break;
        case ListReady:
            if (!get<QPushButton>("removeProjectButton")->isEnabled()) return;
            check(get<QAction>("removeProjectButtonAction")->isEnabled(), "menu remained blocked after list");
            get<QMenu>("navigationMenu")->close();
            press("newProjectButton");
            phase_ = Project;
            break;
        case Project:
            get<QLineEdit>("projectRoot")->setText(root_.filePath("project"));
            get<QLineEdit>("projectName")->setText(QStringLiteral("春禾手记"));
            press("createProjectButton");
            phase_ = Permission;
            break;
        case Permission:
            if (!get<QPushButton>("newThreadButton")->isEnabled() || skill->count() < 2) return;
            check(tree->topLevelItemCount() == 2 && tree->topLevelItem(1)->text(0) == QStringLiteral("春禾手记"),
                  "project not selected");
            check(permission->currentData() == "workspace-write", "unexpected initial permission");
            permission->setCurrentIndex(permission->findData("danger-full-access"));
            phase_ = Create;
            break;
        case Create:
            cancel("confirmFullAccess");
            check(permission->currentData() == "workspace-write", "cancel changed permission");
            press("newThreadButton");
            phase_ = Creating;
            break;
        case Creating: {
            if (!root_.exists("create-pending")) return;
            auto* original = tree->topLevelItem(1);
            auto* spare = tree->topLevelItem(0);
            check(tree->currentItem() == original && !get<QPushButton>("newProjectButton")->isEnabled() &&
                  !get<QPushButton>("removeProjectButton")->isEnabled() &&
                  !get<QPushButton>("newThreadButton")->isEnabled(), "navigation open during thread/start");
            tree->setCurrentItem(spare);
            context(spare);
            check(tree->currentItem() == original && !QApplication::activePopupWidget(),
                  "selection or menu escaped creating project");
            releaseReply("create");
            phase_ = Compose;
            break;
        }
        case Compose:
            if (!row("primary") || input->isReadOnly() || !skill->isEnabled()) return;
            check(tree->currentItem() == row("primary") && get<QPushButton>("newProjectButton")->isEnabled() &&
                  get<QComboBox>("sessionModelProfile")->currentText().contains("fixture-model") &&
                  permission->currentData() == "workspace-write", "thread binding or navigation not restored");
            skill->setCurrentIndex(1);
            input->setPlainText(QStringLiteral("请帮我整理本周的更新，写一份简短的发布说明。"));
            click(send);
            phase_ = Approve;
            break;
        case Approve:
            if (!get<QWidget>("requestPanel")->isVisible()) return;
            check(actions.contains("git status --short") && actions.contains(QStringLiteral("检查工作区变化")) &&
                  actions.contains(QStringLiteral("已整理最近三次提交")) && !erase->isEnabled(),
                  "missing plan, visible progress or concurrent operation");
            check(input->toPlainText().isEmpty() && text.contains(QStringLiteral("正在核对最近三次提交")) &&
                  get<QTextBrowser>("requestDetails")->toPlainText().contains("git log -3"), "missing approval context");
            capture("approval");
            press("approveButton");
            phase_ = Decline;
            break;
        case Decline:
            if (!get<QWidget>("requestPanel")->isVisible() ||
                !get<QLabel>("requestTitle")->text().contains(QStringLiteral("本轮权限"))) return;
            check(get<QTextBrowser>("requestDetails")->toPlainText().contains("network"), "missing permission scope");
            press("declineButton");
            phase_ = Result;
            break;
        case Result:
            if (!row("worker") || !row("inspector") || stop->isVisible() || !text.contains(QStringLiteral("本周更新"))) return;
            check(row("primary") && row("primary")->parent() == tree->topLevelItem(1) &&
                  row("primary")->childCount() == 1 && row("inspector")->parent() == row("worker") &&
                  !erase->isEnabled() && get<QLabel>("agentActivityState")->text() == QStringLiteral("本会话空闲 · 1 个 Agent 运行中") &&
                  !actions.contains("git status --short"), "incorrect native hierarchy or stale operations");
            check(row("worker")->parent() == row("primary") && text.contains("c318be1") &&
                  get<QLabel>("contextUsage")->text().contains("912") && skill->currentIndex() == 0,
                  "missing child, command receipt, usage or skill reset");
            check(!get<QPushButton>("removeProjectButton")->isEnabled(), "active child allowed project removal");
            capture("workbench");
            input->setPlainText(QStringLiteral("再整理一份面向开发者的变更清单。"));
            click(send);
            phase_ = Running;
            break;
        case Running:
            if (!stop->isVisible() || !text.contains(QStringLiteral("变更清单"))) return;
            press("reconnectButton");
            phase_ = Stop;
            break;
        case Stop:
            cancel("confirmReconnect");
            click(stop);
            phase_ = Interrupted;
            break;
        case Interrupted:
            if (stop->isVisible() || !text.contains(QStringLiteral("中断"))) return;
            check(!get<QPushButton>("removeProjectButton")->isEnabled() &&
                  !get<QWidget>("requestPanel")->isVisible(), "child approval leaked or allowed project removal");
            input->setPlainText(draft_);
            select("worker");
            phase_ = Child;
            break;
        case Child:
            if (!text.contains(QStringLiteral("子线程已核对"))) return;
            check(!text.contains("c318be1") && input->isReadOnly() && input->toPlainText().isEmpty() &&
                  !send->isEnabled() && !permission->isEnabled() && tree->currentItem() == row("worker"),
                  "child exposed parent content or actions");
            check(get<QTextBrowser>("requestDetails")->toPlainText().contains(QStringLiteral("子线程申请")),
                  "missing child approval");
            press("declineButton");
            select("inspector");
            phase_ = Inspect;
            break;
        case Inspect:
            if (!actions.contains("docs/editor/") || !actions.contains("selection_history_controller.cpp") ||
                !actions.contains(QStringLiteral("已定位到光标跳动"))) return;
            check(tree->currentItem() == row("inspector") && input->isReadOnly() && !erase->isEnabled() &&
                  !actions.contains("git status --short"), "activity crossed threads");
            window_->resize(1500,880);
            phase_ = InspectWide;
            break;
        case InspectWide:
            capture("activities");
            window_->resize(800,600);
            phase_ = Parent;
            break;
        case Parent: {
            check(window_->width() <= 800 && window_->height() <= 600, "long command expanded workbench");
            capture("activities-narrow");
            auto* root = row("primary");
            check(root && tree->currentItem() != root, "context menu needs a different thread");
            context(root);
            check(get<QMenu>("navigationMenu")->isVisible(), "thread context menu did not open");
            phase_ = Returning;
            break;
        }
        case Returning: {
            if (!earlier->isVisible() || !text.contains(QStringLiteral("变更清单"))) return;
            auto* menu = get<QMenu>("navigationMenu");
            check(menu->isVisible() && get<QAction>("renameThreadButtonAction")->isEnabled() &&
                  get<QAction>("deleteThreadButtonAction")->isEnabled(), "stale disabled menu after switching");
            menu->close();
            check(get<QPushButton>("removeProjectButton")->isEnabled(), "resolved child still blocks removal");
            check(get<QLabel>("agentActivityState")->text() == QStringLiteral("空闲"), "stale descendant activity");
            check(!text.contains("c318be1") && input->toPlainText() == draft_, "history or draft crossed threads");
            click(earlier);
            phase_ = Older;
            break;
        }
        case Older:
            if (earlier->isVisible() || !text.contains("c318be1")) return;
            check(text.count("c318be1") == 1 && text.count(QStringLiteral("变更清单")) == 1 &&
                  text.indexOf("c318be1") < text.indexOf(QStringLiteral("变更清单")) && input->toPlainText() == draft_,
                  "history order, deduplication or draft failed");
            window_->resize(800,600);
            phase_ = Narrow;
            break;
        case Narrow:
            check(window_->width() <= 800 && window_->height() <= 600, "workbench minimum too large");
            capture("narrow");
            press("newThreadWithModelButton");
            phase_ = ChooseOther;
            break;
        case ChooseOther: {
            auto* models = get<QComboBox>("newThreadModel");
            const int index = models->findText("fixture-other",Qt::MatchContains);
            check(index >= 0, "second service unavailable");
            models->setCurrentIndex(index);
            check(get<QComboBox>("sessionModelProfile")->currentText().contains("fixture-model") &&
                  input->toPlainText() == draft_, "choosing a new service mutated existing thread");
            press("createThreadButton");
            phase_ = Other;
            break;
        }
        case Other:
            if (!row("other") || tree->currentItem() != row("other")) return;
            check(row("primary") && input->toPlainText().isEmpty() &&
                  get<QComboBox>("sessionModelProfile")->currentText().contains("fixture-other"),
                  "new thread did not bind the chosen service");
            press("workbenchSettings");
            phase_ = RemoveService;
            break;
        case RemoveService: {
            auto* profiles = get<QListWidget>("modelProfileList");
            auto matches = profiles->findItems("fixture-other",Qt::MatchContains);
            check(matches.size() == 1, "second service not persisted");
            profiles->setCurrentItem(matches.first());
            press("modelRemove");
            press("modelSave");
            phase_ = Reconnect;
            break;
        }
        case Reconnect:
            if (get<QComboBox>("sessionModelProfile")->currentIndex() >= 0) return;
            press("reconnectButton");
            phase_ = Confirm;
            break;
        case Confirm:
            click(get<QMessageBox>("confirmReconnect")->button(QMessageBox::Yes));
            phase_ = Restored;
            break;
        case Restored:
            if (root_.exists("branch-pending") && !root_.exists("branch-released")) {
                check(!get<QPushButton>("removeProjectButton")->isEnabled(), "unverified agents allowed removal");
                releaseReply("branch");
            }
            if (!text.contains(QStringLiteral("第二会话的历史记录"))) return;
            if (!row("worker") || row("worker")->text(0) != QStringLiteral("复核发布说明")) return;
            check(row("primary") && row("inspector") && row("worker")->parent() == row("primary") &&
                  row("inspector")->parent() == row("worker") && row("primary")->childCount() == 1 &&
                  row("worker")->childCount() == 1 && tree->topLevelItem(1)->childCount() == 2 &&
                  tree->currentItem() == row("other"), "paged descendant refresh lost hierarchy or selection");
            check(!send->isEnabled() && get<QComboBox>("sessionModelProfile")->currentIndex() < 0,
                  "missing service silently rebound");
            press("newThreadButton");
            phase_ = Replace;
            break;
        case Replace:
            check(get<QComboBox>("newThreadModel")->currentText().contains("fixture-model"),
                  "deleted service blocked new thread");
            press("createThreadButton");
            phase_ = Replaced;
            break;
        case Replaced:
            if (!row("replacement") || tree->currentItem() != row("replacement")) return;
            check(row("other") && row("primary") && text.isEmpty() &&
                  get<QComboBox>("sessionModelProfile")->currentText().contains("fixture-model"),
                  "replacement reused the old thread");
            check(row("replacement")->text(0) == QStringLiteral("新会话"), "raw thread id shown as title");
            press("renameThreadButton");
            phase_ = Rename;
            break;
        case Rename: {
            auto* dialog = get<QInputDialog>("renameThreadDialog");
            dialog->setTextValue(QStringLiteral("版本复核"));
            dialog->accept();
            phase_ = Renamed;
            break;
        }
        case Renamed:
            if (!row("replacement") || row("replacement")->text(0) != QStringLiteral("版本复核") || !erase->isEnabled()) return;
            click(erase);
            phase_ = CancelRemoval;
            break;
        case CancelRemoval:
            check(get<QMessageBox>("deleteThreadDialog")->text().contains(QStringLiteral("版本复核")), "wrong deletion target");
            cancel("deleteThreadDialog");
            phase_ = RemoveThread;
            break;
        case RemoveThread:
            check(row("replacement") && !root_.exists("deleted"), "cancel deleted the thread");
            click(erase);
            phase_ = ConfirmRemoval;
            break;
        case ConfirmRemoval:
            click(get<QMessageBox>("deleteThreadDialog")->button(QMessageBox::Yes));
            phase_ = Removed;
            break;
        case Removed:
            if (row("replacement")) return;
            check(row("primary") && row("other") && root_.exists("deleted"), "wrong native thread deleted");
            press("removeProjectButton");
            phase_ = CancelProject;
            break;
        case CancelProject:
            check(get<QMessageBox>("removeProjectDialog")->text().contains(QStringLiteral("春禾手记")), "wrong project");
            cancel("removeProjectDialog");
            phase_ = RemoveProject;
            break;
        case RemoveProject:
            check(tree->topLevelItemCount() == 2 && row("other"), "cancel removed project");
            press("removeProjectButton");
            phase_ = ConfirmProject;
            break;
        case ConfirmProject:
            click(get<QMessageBox>("removeProjectDialog")->button(QMessageBox::Yes));
            phase_ = SpareOnly;
            break;
        case SpareOnly:
            if (tree->topLevelItemCount() != 1 || !get<QPushButton>("removeProjectButton")->isEnabled()) return;
            check(tree->topLevelItem(0)->text(0) == "spare" && !row("other"), "wrong remaining project");
            press("removeProjectButton");
            phase_ = DeleteSpare;
            break;
        case DeleteSpare:
            check(get<QMessageBox>("removeProjectDialog")->text().contains("spare"), "wrong final project");
            click(get<QMessageBox>("removeProjectDialog")->button(QMessageBox::Yes));
            phase_ = Empty;
            break;
        case Empty:
            if (tree->topLevelItemCount()) return;
            check(!send->isEnabled() && text.isEmpty() && root_.exists("project/SKILL.md"), "workspace deletion affected files");
            phase_ = Finished;
            std::puts("ui-replay-complete");
            std::fflush(stdout);
            QCoreApplication::quit();
            break;
        case Finished:
            break;
        }
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(UiReplayView)
