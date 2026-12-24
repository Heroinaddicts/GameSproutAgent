#include "AgentLauncherApi.h"
#include <QAction>
#include <QAbstractButton>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include "ReplayFont.h"
#include <QInputDialog>
#include <QKeyEvent>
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
#include <QTabWidget>
#include <QTabBar>
#include <QTextCursor>
#include <QTextDocument>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>
#include <cstdio>
#include <stdexcept>
#include <type_traits>

namespace {
int currentPhase = 0;
void check(bool ok, const QString& why) {
    if (!ok) throw std::runtime_error(QStringLiteral("UiReplay phase %1: %2").arg(currentPhase).arg(why).toStdString());
}

void pointer(QWidget* widget,QEvent::Type type,const QPoint& point) {
    QMouseEvent event(type, QPointF(point), QPointF(widget->mapToGlobal(point)), Qt::LeftButton,
                      type == QEvent::MouseButtonPress ? Qt::LeftButton : Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(widget, &event);
}

void click(QWidget* widget, QPoint point = {}) {
    check(widget != nullptr,"missing click target");
    const auto name = widget->objectName().isEmpty() ?
        QString::fromLatin1(widget->metaObject()->className()) + " in " +
            (widget->parent() ? widget->parent()->objectName() : QString{}) : widget->objectName();
    check(widget->isVisible() && widget->isEnabled(),QStringLiteral("control %1 unavailable, visible=%2 enabled=%3")
        .arg(name + " / " + widget->window()->objectName()).arg(widget->isVisible()).arg(widget->isEnabled()));
    if (point.isNull()) point = widget->rect().center();
    check(widget->rect().contains(point), "offscreen click on " + name);
    pointer(widget,QEvent::MouseButtonPress,point);
    pointer(widget,QEvent::MouseButtonRelease,point);
}

class UiReplayView final : public AgentApp::IAgentView {
    enum Phase { Start, Model, Ready, Spare, CheckList, ListReady, NewPreview, PreviewReady, Project, Permission, Create, Creating,
                 ExplicitProfile, DefaultProfile, McpStarting, McpFailed, McpRecheck, McpPartial, McpReady, InventoryHere, InventoryHidden, InventoryAll,
                 InventorySkill, InventoryPreview, OpenTools, CreateGoal, EditGoal, DropBudget, PauseGoal,
                 ResumeGoal, ClearGoal, BoardHome, BoardThreads, BoardReplies, BoardPost, BoardOffset, BoardPart, BoardTotal, BoardSearch,
                 BoardMore, ShowHooks, CancelHook, TrustHook, TrustSaved, SwitchBoard, LateBoard, Compose, EditModel, ModelPending, ModelConfirmed,
                 SubmissionPending, SubmissionReconnect, SubmissionRestored, SubmissionReview, SubmissionRecovered,
                 Receipt, Thinking, HiddenThinking, RestoredThinking, AuthRecovery, AutomaticReview, HoldRequest, Approve, SessionChoice, ConfirmSession,
                 OptionalQuestion, Ask, Answer, Form, Submit, MissingDiff, HoldDiff, Diff, Decline, Result,
                 Plan, Running, QueueReceipt, FirstQueued, DirectNarrow, DirectPending, DirectAccepted,
                 KeepDraft, AskDirect, ConfirmDirect, SkillDirected, DirectFailed, DirectReview, QueueSkill,
                 DirectDisconnect, DirectReconnect, BrowseQueue, CancelResume, ExplicitResume, DirectResumed, ReviewUnconfirmed, RecoveredDirect,
                 EditAgain, SelectQueued, QueueRoundTrip, ReplacedGuide, ReplacedEdit, DeniedEdit, ReopenQueue, StaleOrder, ChangeText, SavedEdit, RevertedEdit,
                 MovedUp, MovedDown, KeepQueued, AskAgain, ConfirmGuide,
                 AwaitReceipt, Steered, RecoverQueued, RecoverMessage, ProtectDraft, ReviewAgain, Restore, Dequeued, Stop, Interrupted,
                 ColdRecovery, ColdChild, ColdReturn, ColdReview, ColdRestored, Damaged, DamagedChild, DamagedReturn, Isolated,
                 StopFirst, SendAfterStop, WaitForStart, ReplacedHead, RestoredHead, StartedQueue, HoldStop, Advanced, StopVerified,
                 Child, Inspect, InspectWide, InspectNarrow, OpenNarrow, Parent, OtherUnread, OtherRead,
                 Returning, Deferred, LoadingOutput, Older, Narrow,
                 MarkedUnread, MarkedRead, LateCatalog, OpenSkills, AwaitSkills, UnavailableSkill, EnabledSkill, OpenProfiles,
                 Profiles, OpenTerminals, CustomReady, Terminals, TerminateOne, CleanTerminals, EmptyTerminals, OpenSearch, Search,
                 SearchResults, PartialBody, MoreBody, SearchBody, Located, MarkdownResults, MarkdownLocation,
                 Archived, ArchivesReady, Fork, ForkConfirm, ForkReady,
                 ConfirmAccess, ChangingAccess, AccessGranted, ChooseOther, Other, RemoveService,
                 Reconnect, Confirm, Restored, RestoringAccess, ResumeAway, ResumeBack, AccessRestored, RevokeAccess, ReturnOther,
                 Replace, Replaced, Rename, Renamed,
                 CancelRemoval, RemoveThread, ConfirmRemoval, Removed, CancelProject, RemoveProject,
                 ConfirmProject, SpareOnly, HoldHooks, RenameSpare, SpareRenamed, ReopenedHooks, MissingRoot, DeleteSpare, Empty, Finished } phase_ = Start;
    QMainWindow* window_ = nullptr;
    QElapsedTimer elapsed_;
    QDir root_;
    const QString draft_ = QStringLiteral("稍后补上发布日期。");
    int beforePrepend_ = 0;
#ifdef Q_OS_MACOS
    const QString foreignTool_ = QStringLiteral("decode_signal_recording");
#else
    const QString foreignTool_ = QStringLiteral("inspect_plist");
#endif

    bool fullReplay() const {
        return !root_.exists("direct-interrupt") && !root_.exists("unknown-delete") &&
            !root_.exists("stop-case") && !root_.exists("submission-case");
    }
    template<class T> T* get(const char* name) const {
        auto* widget = window_->findChild<T*>(name);
        check(widget, QStringLiteral("missing widget ") + name);
        if constexpr (std::is_base_of_v<QWidget,T>) {
            // A cancelled dialog can still own children until DeferredDelete.
            // Resolve repeated names in the live window, including hidden tabs.
            if (widget->window() != window_ && !widget->window()->isVisible()) {
                for (auto* candidate : window_->findChildren<T*>(name))
                    if (candidate->window()->isVisible()) return candidate;
            }
        }
        return widget;
    }
    void press(const char* name) { click(get<QPushButton>(name)); }
    void holdButton(const char* name,bool keyboard) {
        auto* button=get<QPushButton>(name);
        check(button->isEnabled() && button->isVisible(),QStringLiteral("cannot press ") + name);
        if (keyboard) {
            button->setFocus();
            QKeyEvent event(QEvent::KeyPress,Qt::Key_Space,Qt::NoModifier);
            QApplication::sendEvent(button,&event);
        } else pointer(button,QEvent::MouseButtonPress,button->rect().center());
        check(button->isDown(),QStringLiteral("press was not held on ") + name);
    }
    void releaseCancelled(const char* name,bool keyboard) {
        auto* button=get<QPushButton>(name);
        check(!button->isDown(),QStringLiteral("stale activation on ") + name);
        if (keyboard) {
            QKeyEvent event(QEvent::KeyRelease,Qt::Key_Space,Qt::NoModifier);
            QApplication::sendEvent(button,&event);
        } else pointer(button,QEvent::MouseButtonRelease,button->rect().center());
    }
    void releaseReply(const QString& stage) {
        QFile marker(root_.filePath(stage + "-released"));
        check(marker.open(QIODevice::WriteOnly | QIODevice::NewOnly), "cannot acknowledge pending RPC");
    }
    void context(QTreeWidgetItem* item) {
        check(item != nullptr,"no item for navigation menu");
        auto* tree = get<QTreeWidget>("sessionTree");
        tree->scrollToItem(item);
        const auto pos = tree->visualItemRect(item).center();
        for (const auto type : {QEvent::MouseButtonPress,QEvent::MouseButtonRelease}) {
            QMouseEvent mouse(type, QPointF(pos), QPointF(tree->viewport()->mapToGlobal(pos)), Qt::RightButton,
                              type == QEvent::MouseButtonPress ? Qt::RightButton : Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(tree->viewport(),&mouse);
        }
        QContextMenuEvent menu(QContextMenuEvent::Mouse,pos,tree->viewport()->mapToGlobal(pos));
        QApplication::sendEvent(tree->viewport(),&menu);
    }
    void menuAction(const char* name) {
        auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
        auto* action = get<QAction>(name);
        check(menu && menu->isVisible() && menu->actions().contains(action) && action->isEnabled(),
              QStringLiteral("native menu action unavailable: ") + name);
        action->trigger();
        menu->close();
    }
    void projectAction(const char* name) {
        auto* item = get<QTreeWidget>("sessionTree")->currentItem();
        check(item, "no selected project");
        while (item->parent()) item = item->parent();
        context(item);
        menuAction(name);
    }
    void confirmTools(const char* name) {
        auto* box = get<QMessageBox>(name);
        check(box->defaultButton()==box->button(QMessageBox::Cancel),"unsafe tools confirmation");
        click(box->button(QMessageBox::Yes));
    }
    void toolsTab(int index) {
        auto* tabs = get<QTabWidget>("sessionToolsTabs");
        click(tabs->tabBar(),tabs->tabBar()->tabRect(index).center());
        check(tabs->currentIndex()==index,"session tools tab unavailable");
    }
    bool goalReady(const QString& title) const {
        return get<QPushButton>("goalRefresh")->isEnabled() &&
               get<QLabel>("goalState")->text().startsWith(QStringLiteral("目标 · ") + title);
    }
    bool boardReady(const QString& snippet) const {
        auto* list=get<QListWidget>("boardRows");
        return list->isEnabled() && list->currentItem() && list->currentItem()->text().contains(snippet);
    }
    void captureTools(const QString& name) {
        auto* dialog=get<QDialog>("sessionToolsDialog");
        check(dialog->isVisible() && dialog->width()<=800 && dialog->height()<=600 &&
              dialog->grab().save(root_.filePath(name + ".png")),"session tools capture failed");
    }
    void confirmNative() {
        auto* box = get<QMessageBox>("confirmNativeAction");
        check(box->defaultButton() == box->button(QMessageBox::Cancel),"unsafe native action default");
        click(box->button(QMessageBox::Yes));
    }
    void captureDialog(const QString& name) {
        auto* dialog = get<QDialog>("nativeCatalogDialog");
        check(dialog->width() <= 800 && dialog->height() <= 600 && dialog->isVisible() &&
              dialog->grab().save(root_.filePath(name + ".png")), "native catalog clipping or screenshot failure");
    }
    QTreeWidgetItem* row(const QString& id) const {
        for (QTreeWidgetItemIterator it(get<QTreeWidget>("sessionTree")); *it; ++it)
            if ((*it)->data(0, Qt::UserRole).toString() == id) return *it;
        return nullptr;
    }
    QTreeWidgetItem* project(const QString& name) const {
        auto* tree = get<QTreeWidget>("sessionTree");
        for (int i=0; i<tree->topLevelItemCount(); ++i)
            if (tree->topLevelItem(i)->text(0) == name) return tree->topLevelItem(i);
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
    void capture(const QString& name,bool navigation = true) {
#ifdef Q_OS_WIN
        const auto metrics = get<QTextBrowser>("messageHistory")->fontMetrics();
        check(metrics.inFont(u'项') && metrics.inFont(u'目') && metrics.inFont(u'G'), "missing UI glyphs");
#endif
        for (auto* key : {"sessionTree", "messageHistory", "messageInput", "sessionModelProfile",
                          "sessionSkill", "sessionPermission", "sendButton", "workbenchSettings"}) {
            auto* w = get<QWidget>(key);
            if (w == get<QTreeWidget>("sessionTree") && !navigation) {
                check(!w->isVisible() && get<QWidget>("agentSidebar")->isVisible(),"sidebar did not replace navigation");
                continue;
            }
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
        installOffscreenFont(check);
#endif
        return true;
    }
    void Update(AgentApp::AgentViewApi*) override {
        currentPhase = int(phase_);
        if (phase_ == Finished) return;
        check(elapsed_.elapsed() < 30000, QStringLiteral("workbench timed out at phase %1: %2").arg(int(phase_))
            .arg(window_ ? get<QLabel>("sessionStatus")->text() : QString{}));
        if (!window_) {
            for (auto* w : QApplication::topLevelWidgets())
                if (w->isVisible() && qobject_cast<QMainWindow*>(w)) window_ = qobject_cast<QMainWindow*>(w);
            if (!window_) return;
            window_->resize(1506,952);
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
        auto* erase = get<QAction>("deleteThreadAction");
        auto* remove = get<QAction>("removeProjectAction");
        auto* create = get<QAction>("newThreadAction");
        auto* plan = get<QCheckBox>("planMode");
        auto* queue = get<QComboBox>("queuedMessages");
        auto* steer = get<QPushButton>("steerQueuedButton");
        auto* startQueued = get<QPushButton>("startQueuedButton");
        auto* immediate = get<QPushButton>("steerNowButton");
        auto* recover = get<QPushButton>("queueRecoveryButton");
        auto* mcp = get<QLabel>("reaMcpStatus");
        auto* sidebar = get<QWidget>("agentSidebar");
        auto* thinking = get<QTextBrowser>("agentThinking");
        const auto summary = thinking->toPlainText();
        switch (phase_) {
        case Start:
            if (root_.exists("damaged-record")) {
                phase_ = Damaged;
                break;
            }
            if (root_.exists("cold-recovery")) {
                phase_ = ColdRecovery;
                break;
            }
            // Settings can be opened offline, but a native save requires client/ready.
            // Navigation is enabled after that connection has returned its project list.
            if (!get<QPushButton>("newProjectButton")->isEnabled()) return;
            check(!send->isEnabled() && tree->topLevelItemCount() == 0, "not an isolated empty project list");
            for (auto* name : {"newThreadButton","newThreadWithModelButton","renameProjectButton",
                               "removeProjectButton","renameThreadButton","deleteThreadButton"})
                check(!window_->findChild<QPushButton*>(name),QStringLiteral("obsolete sidebar control: ") + name);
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
            check(get<QDialog>("modelSettingsDialog")->isVisible(), "model dialog closed before native readback");
            check(!get<QPushButton>("modelSave")->isEnabled(), "native model save not accepted or unlocked early");
            check(get<QLabel>("modelError")->text().contains(QStringLiteral("核对")), "missing native model save progress");
            phase_ = Ready;
            break;
        }
        case Ready:
            if (auto* dialog=window_->findChild<QDialog*>("modelSettingsDialog"); dialog && dialog->isVisible()) {
                check(!dialog->isEnabled(),"model save rejected by native catalog");
                return;
            }
            if (!get<QPushButton>("newProjectButton")->isEnabled()) return;
            press("newProjectButton");
            phase_ = Spare;
            break;
        case Spare:
            get<QLineEdit>("projectRoot")->setText(root_.filePath("spare"));
            press("createProjectButton");
            phase_ = CheckList;
            break;
        case CheckList:
            if (!root_.exists("list-pending") || tree->topLevelItemCount() != 1) return;
            context(tree->topLevelItem(0));
            check(get<QMenu>("projectMenu")->isVisible() && !remove->isEnabled() &&
                  get<QMenu>("projectMenu")->actions().first() == create &&
                  get<QMenu>("projectMenu")->actions().last() == remove &&
                  !get<QMenu>("projectMenu")->actions().contains(erase), "incorrect menu for pending project");
            releaseReply("list");
            phase_ = ListReady;
            break;
        case ListReady:
            if (!remove->isEnabled()) return;
            check(get<QMenu>("projectMenu")->isVisible(), "project menu lost during list update");
            check(skill->currentText().contains(QStringLiteral("暂无")) &&
                  skill->toolTip().contains(QStringLiteral("操作说明")), "no empty skill explanation");
            get<QMenu>("projectMenu")->close();
            if (fullReplay()) {
                press("reaAnalysisButton");
                check(!get<QPushButton>("reaInsertButton")->isEnabled() && !mcp->isVisible() &&
                      get<QLabel>("reaGuideStatus")->text().contains(QStringLiteral("未选会话")),
                      "a project-only preview offers a thread action");
                press("reaInventoryButton");
                check(get<QComboBox>("reaView")->currentData() == "inventory" && !get<QLabel>("reaError")->isVisible(),
                      "project preview rejected directory selection before dispatch");
                check(!get<QPushButton>("reaPreviewButton")->isEnabled(),
                      get<QTextBrowser>("reaPreviewResult")->toPlainText().isEmpty()
                          ? "project preview never entered the running state"
                          : "local service returned synchronously before cancellation");
                press("reaCancelPreviewButton");
                check(get<QTextBrowser>("reaPreviewResult")->toPlainText().contains(QStringLiteral("已取消")) &&
                      get<QPushButton>("reaPreviewButton")->isEnabled(), "preview did not honor cancellation");
                // Close while a second request is still in flight.
                press("reaInventoryButton");
                check(get<QPushButton>("reaCancelPreviewButton")->isVisible() && !get<QPushButton>("reaPreviewButton")->isEnabled(),
                      "second project preview not pending at close");
                press("reaCancelButton");
                phase_ = NewPreview;
                break;
            }
            press("newProjectButton");
            phase_ = Project;
            break;
        case NewPreview:
            press("reaAnalysisButton");
            check(get<QTextBrowser>("reaPreviewResult")->toPlainText().isEmpty(), "preview crossed windows");
            press("reaCatalogButton");
            phase_ = PreviewReady;
            break;
        case PreviewReady: {
            if (!get<QPushButton>("reaPreviewButton")->isEnabled()) return;
            const auto* output = get<QTextBrowser>("reaPreviewResult");
            const auto html = output->toHtml();
            check(get<QComboBox>("reaView")->currentData() == "catalog", "project preview left the catalog");
            check(!html.contains("rea-official:"), "late inventory reply replaced the catalog");
            check(!output->toPlainText().isEmpty(), "local catalog completed with an empty result");
            check(html.contains("rea-view:overview"), "local catalog missing overview link; verify the deployed REA runtime");
            check(input->toPlainText().isEmpty(), "project-only preview changed the draft");
            check(!get<QPushButton>("reaInsertButton")->isEnabled(), "project-only preview enabled insertion");
            check(get<QDialog>("reaAnalysisDialog")->grab().save(root_.filePath("rea-local.png")),
                  "project-only preview screenshot failed");
            press("reaCancelButton");
            press("newProjectButton");
            phase_ = Project;
            break;
        }
        case Project:
            get<QLineEdit>("projectRoot")->setText(root_.filePath("project"));
            get<QLineEdit>("projectName")->setText(QStringLiteral("春禾手记"));
            press("createProjectButton");
            phase_ = Permission;
            break;
        case Permission: {
            if (!create->isEnabled() || skill->count() < 2) return;
            check(tree->topLevelItemCount() == 2 && project(QStringLiteral("春禾手记")) == tree->currentItem(),
                  "project not selected");
            check(permission->currentData() == "workspace-write", "unexpected initial permission");
            auto* profiles = get<QComboBox>("sessionModelProfile");
            check(profiles->currentIndex() >= 0 && profiles->currentData().toString().isEmpty() &&
                  profiles->currentText().contains("fixture-model"), "default service was not resolved independently");
            const int explicitIndex = profiles->findText(QStringLiteral("离线示例 · fixture-model"));
            check(explicitIndex >= 0 && !profiles->itemData(explicitIndex).toString().isEmpty(),
                  "default cannot be selected by explicit identity");
            profiles->setCurrentIndex(explicitIndex);
            phase_ = ExplicitProfile;
            break;
        }
        case ExplicitProfile: {
            auto* profiles = get<QComboBox>("sessionModelProfile");
            check(!profiles->currentData().toString().isEmpty(), "explicit profile reverted to following default");
            profiles->setCurrentIndex(profiles->findData(QString{}));
            phase_ = DefaultProfile;
            break;
        }
        case DefaultProfile:
            check(get<QComboBox>("sessionModelProfile")->currentText().startsWith(QStringLiteral("跟随默认")),
                  "default provider selection became an explicit profile");
            permission->setCurrentIndex(permission->findData("danger-full-access"));
            phase_ = Create;
            break;
        case Create:
            cancel("confirmFullAccess");
            check(permission->currentData() == "workspace-write", "cancel changed permission");
            projectAction("newThreadAction");
            phase_ = Creating;
            break;
        case Creating: {
            if (!root_.exists("create-pending")) return;
            auto* original = project(QStringLiteral("春禾手记"));
            auto* spare = project("spare");
            check(spare && original && tree->currentItem() == original && !get<QPushButton>("newProjectButton")->isEnabled() &&
                  !remove->isEnabled() && !create->isEnabled(), "navigation open during thread/start");
            check(!permission->isEnabled() && permission->currentIndex() < 0 &&
                  permission->placeholderText().contains(QStringLiteral("核对")), "thread/start showed unconfirmed permissions");
            tree->setCurrentItem(spare);
            context(spare);
            check(tree->currentItem() == original && !QApplication::activePopupWidget(),
                  "selection or menu escaped creating project");
            releaseReply("create");
            phase_ = McpStarting;
            break;
        }
        case McpStarting:
            if (!root_.exists("guide-start-pending") || !mcp->isVisible() ||
                !mcp->text().contains(QStringLiteral("核对中"))) return;
            releaseReply("guide-start");
            phase_ = McpFailed;
            break;
        case McpFailed:
            if (!root_.exists("guide-failed-pending") || !mcp->text().contains(QStringLiteral("不可用"))) return;
            check(mcp->toolTip().contains(QStringLiteral("重新连接")) && !mcp->toolTip().contains("hidden-peer-diagnostic") &&
                  !mcp->toolTip().contains("rea_inspect") &&
                  get<QPushButton>("reaAnalysisButton")->isEnabled(),
                  "MCP failure disabled local preview, exposed diagnostics or accepted a stale tool list");
            press("reaAnalysisButton");
            check(get<QLabel>("reaGuideStatus")->text() == mcp->text() && get<QPushButton>("reaPreviewButton")->isEnabled(),
                  "local preview unavailable during MCP failure");
            releaseReply("guide-failed");
            phase_ = McpRecheck;
            break;
        case McpRecheck:
            if (!root_.exists("guide-recheck-pending") || !mcp->text().contains(QStringLiteral("核对中"))) return;
            releaseReply("guide-recheck");
            phase_ = McpPartial;
            break;
        case McpPartial:
            if (!root_.exists("guide-partial-pending") || !mcp->text().contains(QStringLiteral("不可用"))) return;
            check(get<QLabel>("reaGuideStatus")->text() == mcp->text() &&
                  !mcp->toolTip().contains("search_guidance") && !mcp->toolTip().contains("rea_inspect") &&
                  get<QPushButton>("reaPreviewButton")->isEnabled(), "incomplete MCP catalog advertised ready tools");
            releaseReply("guide-partial");
            phase_ = McpReady;
            break;
        case McpReady:
            if (!mcp->text().contains(QStringLiteral("已就绪"))) return;
            check(get<QLabel>("reaGuideStatus")->text() == mcp->text() && mcp->toolTip().contains("search_guidance") &&
                  mcp->toolTip().contains("rea_inspect") && get<QLabel>("reaGuideStatus")->toolTip() == mcp->toolTip() &&
                  mcp->toolTip().contains("read_guidance_section") && mcp->toolTip().contains("guided_workflows"),
                  "open dialog did not reflect the registered native tools");
            if (fullReplay()) {
                press("reaInventoryButton");
                phase_ = InventoryHere;
                break;
            }
            get<QDialog>("reaAnalysisDialog")->reject();
            phase_ = Compose;
            break;
        case InventoryHere: {
            auto* result = get<QTextBrowser>("reaPreviewResult");
            if (!result->toPlainText().contains(QStringLiteral("当前平台"))) return;
            check(!get<QCheckBox>("reaAvailableOnly")->isChecked() && !get<QCheckBox>("reaAllPlatforms")->isChecked() &&
                  result->toPlainText().contains(QStringLiteral("已隐藏")) &&
                  get<QComboBox>("reaView")->findData(foreignTool_) < 0, "wrong default inventory platform scope");
            get<QLineEdit>("reaQuery")->setText(foreignTool_);
            phase_ = InventoryHidden;
            break;
        }
        case InventoryHidden: {
            auto* result = get<QTextBrowser>("reaPreviewResult");
            if (!result->toPlainText().contains(QStringLiteral("未找到匹配的官方工具"))) return;
            auto* all = get<QCheckBox>("reaAllPlatforms");
            click(all,QPoint(8,all->height()/2));
            phase_ = InventoryAll;
            break;
        }
        case InventoryAll: {
            auto* result = get<QTextBrowser>("reaPreviewResult");
            if (!result->toPlainText().contains(foreignTool_)) return;
            check(result->toPlainText().contains(QStringLiteral("平台受限")) &&
                  !result->toHtml().contains("rea-official:"+foreignTool_), "other platform tool has preview action");
            check(get<QDialog>("reaAnalysisDialog")->grab().save(root_.filePath("inventory.png")),
                  "inventory screenshot failed");
            get<QLineEdit>("reaQuery")->setText("inspect_sqlite_database");
            phase_ = InventorySkill;
            break;
        }
        case InventorySkill: {
            auto* result = get<QTextBrowser>("reaPreviewResult");
            if (!result->toPlainText().contains("inspect_sqlite_database")) return;
#ifdef Q_OS_WIN
            check(result->toPlainText().contains(QStringLiteral("通过技能")) &&
                  result->toPlainText().contains("asset-engineering"), "missing engineering skill route");
#else
            check(result->toPlainText().contains(QStringLiteral("仅资料")), "missing index-only route");
#endif
            check(!result->toHtml().contains("rea-official:inspect_sqlite_database") &&
                  get<QComboBox>("reaView")->findData("inspect_sqlite_database") < 0,
                  "skill-only entry exposed as local preview");
            get<QLineEdit>("reaQuery")->setText("inspect_managed_members");
            auto* local = get<QCheckBox>("reaAvailableOnly");
            click(local,QPoint(8,local->height()/2));
            phase_ = InventoryPreview;
            break;
        }
        case InventoryPreview: {
            auto* result = get<QTextBrowser>("reaPreviewResult");
            if (!result->toPlainText().contains("inspect_managed_members")) return;
            check(get<QCheckBox>("reaAvailableOnly")->isChecked() && !get<QCheckBox>("reaAllPlatforms")->isChecked() &&
                  result->toHtml().contains("rea-official:inspect_managed_members"), "preview filter lacks local action");
            get<QDialog>("reaAnalysisDialog")->reject();
            phase_ = OpenTools;
            break;
        }
        case OpenTools:
            if (!get<QPushButton>("sessionToolsButton")->isEnabled()) return;
            check(input->toPlainText().isEmpty(),"unexpected draft before collaboration");
            press("sessionToolsButton");
            phase_ = CreateGoal;
            break;
        case CreateGoal: {
            auto* goal = get<QPlainTextEdit>("goalObjective");
            if (goal->isReadOnly()) return;
            check(get<QLabel>("goalState")->text().contains(QStringLiteral("未设置")), "missing empty goal");
            goal->setPlainText(QStringLiteral("核对本周发布清单"));
            get<QComboBox>("goalBudgetMode")->setCurrentIndex(1);
            get<QLineEdit>("goalBudget")->setText("12000");
            press("goalSave");
            confirmTools("confirmGoalAction");
            phase_ = EditGoal;
            break;
        }
        case EditGoal:
            if (!goalReady(QStringLiteral("进行中"))) return;
            check(get<QLabel>("goalState")->text().contains(QStringLiteral("无活动回合")) &&
                  get<QLabel>("goalUsage")->text().contains("12000") && get<QLabel>("goalUsage")->text().contains("320"),
                  "goal usage or turn conflated");
            captureTools("goal");
            get<QPlainTextEdit>("goalObjective")->setPlainText(QStringLiteral("核对本周发布清单与文档"));
            press("goalSave");
            confirmTools("confirmGoalAction");
            phase_ = DropBudget;
            break;
        case DropBudget:
            if (!goalReady(QStringLiteral("进行中")) || get<QPushButton>("goalSave")->isEnabled()) return;
            check(get<QLabel>("goalUsage")->text().contains("12000"),"edit lost native budget");
            get<QComboBox>("goalBudgetMode")->setCurrentIndex(2);
            press("goalSave");
            confirmTools("confirmGoalAction");
            phase_ = PauseGoal;
            break;
        case PauseGoal:
            if (!goalReady(QStringLiteral("进行中")) || !get<QLabel>("goalUsage")->text().contains(QStringLiteral("未设上限"))) return;
            press("goalToggle");
            phase_ = ResumeGoal;
            break;
        case ResumeGoal:
            if (!goalReady(QStringLiteral("已暂停"))) return;
            press("goalToggle");
            confirmTools("confirmGoalAction");
            phase_ = ClearGoal;
            break;
        case ClearGoal:
            if (!goalReady(QStringLiteral("进行中"))) return;
            press("goalClear");
            confirmTools("confirmGoalAction");
            phase_ = BoardHome;
            break;
        case BoardHome:
            if (!goalReady(QStringLiteral("未设置")) || !root_.exists("goals-checked")) return;
            toolsTab(1);
            phase_ = BoardThreads;
            break;
        case BoardThreads:
            if (!boardReady("release")) return;
            press("boardOpen");
            phase_ = BoardReplies;
            break;
        case BoardReplies:
            if (!boardReady(QStringLiteral("条回复"))) return;
            press("boardOpen");
            phase_ = BoardPost;
            break;
        case BoardPost:
            if (!boardReady(QStringLiteral("核对"))) return;
            check(get<QPushButton>("boardOpen")->text() == QStringLiteral("读取全文"), "wrong board navigation");
            press("boardOpen");
            phase_ = BoardOffset;
            break;
        case BoardOffset:
            if (!get<QPushButton>("boardOpen")->isEnabled()) return;
            check(get<QLabel>("boardStatus")->text().contains(QStringLiteral("未能核对")) &&
                  get<QPlainTextEdit>("boardBody")->toPlainText() == QStringLiteral("📌 核对") &&
                  !get<QPushButton>("boardNextPart")->isVisible(), "invalid scalar offset marked as complete");
            releaseReply("board-offset");
            press("boardOpen");
            phase_ = BoardPart;
            break;
        case BoardPart:
            if (!get<QPushButton>("boardNextPart")->isVisible()) return;
            press("boardNextPart");
            phase_ = BoardTotal;
            break;
        case BoardTotal:
            if (!get<QPushButton>("boardOpen")->isEnabled()) return;
            check(get<QLabel>("boardStatus")->text().contains(QStringLiteral("未能核对")) &&
                  get<QPlainTextEdit>("boardBody")->toPlainText() == QStringLiteral("📌 核对") &&
                  get<QPushButton>("boardNextPart")->isEnabled(), "changed post length corrupted a verified chunk");
            releaseReply("board-total");
            press("boardNextPart");
            phase_ = BoardSearch;
            break;
        case BoardSearch:
            if (!get<QLabel>("boardStatus")->text().contains(QStringLiteral("已读取全文"))) return;
            check(get<QPlainTextEdit>("boardBody")->toPlainText() == QStringLiteral("📌 核对 <b>发布说明</b>。"),
                  "raw Unicode post was altered, duplicated or truncated");
            captureTools("message-board");
            get<QLineEdit>("boardQuery")->setText(QStringLiteral("发布"));
            press("boardSearch");
            phase_ = BoardMore;
            break;
        case BoardMore:
            if (!get<QPushButton>("boardMore")->isEnabled()) return;
            press("boardMore");
            phase_ = ShowHooks;
            break;
        case ShowHooks:
            if (!boardReady(QStringLiteral("发布已核对"))) return;
            check(get<QListWidget>("boardRows")->count() == 2 && !get<QPushButton>("boardMore")->isEnabled(),
                  "board cursor or search hit missing");
            toolsTab(2);
            phase_ = CancelHook;
            break;
        case CancelHook: {
            auto* list = get<QListWidget>("hookList");
            auto* runs = get<QListWidget>("hookRuns");
            if (!list->count() || !runs->count() || !runs->item(0)->text().contains(QStringLiteral("已退回"))) return;
            check(list->count()==1 && list->item(0)->text().contains(QStringLiteral("已变更")) &&
                  list->item(0)->text().contains(QString(12, QChar('a'))) &&
                  !list->item(0)->text().contains("hidden-hook") && runs->count()==1 &&
                  !runs->item(0)->text().contains("hidden-hook"), "hook trust or status leaked details");
            captureTools("hooks");
            press("trustHook");
            cancel("confirmTrustHook");
            phase_ = TrustHook;
            break;
        }
        case TrustHook:
            check(!root_.exists("hook-trusted"),"hook trusted without confirmation");
            press("trustHook");
            check(!get<QMessageBox>("confirmTrustHook")->text().contains("fixture-private-key") &&
                  !get<QMessageBox>("confirmTrustHook")->text().contains("hidden-hook") &&
                  !get<QMessageBox>("confirmTrustHook")->text().contains("hooks.json") &&
                  get<QMessageBox>("confirmTrustHook")->text().contains("sha256:" + QString(64,QChar('a'))) &&
                  get<QMessageBox>("confirmTrustHook")->text().contains(QStringLiteral("模型沙箱之外")) &&
                  get<QMessageBox>("confirmTrustHook")->defaultButton() == get<QMessageBox>("confirmTrustHook")->button(QMessageBox::Cancel),
                  "hook confirmation needs safe identity, complete version, warning and default cancellation");
            releaseReply("hook-confirmed");
            confirmTools("confirmTrustHook");
            phase_ = TrustSaved;
            break;
        case TrustSaved: {
            auto* list = get<QListWidget>("hookList");
            if (!list->count() || !list->item(0)->text().contains(QStringLiteral("已信任"))) return;
            check(!get<QPushButton>("trustHook")->isEnabled() && input->toPlainText().isEmpty() &&
                  !text.contains(QStringLiteral("发布已核对")) && !text.contains("hidden-hook"),
                  "native tools crossed into chat or repeated trust");
            press("closeSessionTools");
            phase_ = Compose;
            break;
        }
        case Compose:
            if (!row("primary") || input->isReadOnly() || !skill->isEnabled() || !plan->isEnabled()) return;
            check(tree->currentItem() == row("primary") && get<QPushButton>("newProjectButton")->isEnabled() &&
                  get<QComboBox>("sessionModelProfile")->currentText().contains("fixture-model") &&
                  permission->currentData() == "workspace-write", "thread binding or navigation not restored");
            check(!plan->isChecked() && !immediate->isVisible(),"unexpected initial plan mode or live steering");
            check(get<QLabel>("sessionReviewer")->isVisible() &&
                  get<QLabel>("sessionReviewer")->text() == QStringLiteral("由你审批"),"missing native approvals reviewer");
            check(skill->currentText().contains(QStringLiteral("可选")) &&
                  skill->toolTip().contains(QStringLiteral("操作说明")), "unclear skill selector");
            skill->setCurrentIndex(1);
            input->setPlainText(QStringLiteral("请帮我整理本周的更新，写一份简短的发布说明。"));
            if (root_.exists("stop-case")) {
                press("workbenchSettings");
                phase_ = EditModel;
                break;
            }
            click(send);
            phase_ = root_.exists("submission-case") ? SubmissionPending : Receipt;
            break;
        case EditModel:
            check(get<QLineEdit>("modelId")->text() == "fixture-model", "wrong profile before same-service edit");
            get<QLineEdit>("modelId")->setText("fixture-model-v2");
            press("modelSave");
            phase_ = ModelPending;
            break;
        case ModelPending:
            if (!root_.exists("model-change-pending") || permission->isEnabled()) return;
            check(!send->isEnabled() && !plan->isEnabled() && !input->toPlainText().isEmpty(),
                  "model update allowed sending before effective settings confirmation");
            releaseReply("model-change");
            phase_ = ModelConfirmed;
            break;
        case ModelConfirmed:
            if (!send->isEnabled() || !permission->isEnabled()) return;
            check(get<QComboBox>("sessionModelProfile")->currentText().contains("fixture-model-v2") &&
                  permission->currentData() == "workspace-write" && tree->currentItem() == row("primary") &&
                  skill->currentIndex() == 1, "model update replaced the thread, permission or skill");
            click(send);
            phase_ = Receipt;
            break;
        case SubmissionPending:
            if (!text.contains(QStringLiteral("请帮我整理"))) return;
            check(!send->isEnabled() && !immediate->isEnabled() && skill->currentIndex() == 1 &&
                  input->toPlainText().contains(QStringLiteral("请帮我整理")),
                  "another client's identical message consumed a pending draft");
            press("reconnectButton");
            phase_ = SubmissionReconnect;
            break;
        case SubmissionReconnect:
            click(get<QMessageBox>("confirmReconnect")->button(QMessageBox::Yes));
            phase_ = SubmissionRestored;
            break;
        case SubmissionRestored:
            if (!root_.exists("direct-history") || !text.contains(QStringLiteral("变更清单")) ||
                permission->currentIndex() < 0 || skill->count() < 2 || input->isReadOnly()) return;
            check(input->toPlainText().isEmpty() && skill->currentIndex() == 0 && !send->isEnabled(),
                  "submission was duplicated into the composer");
            if (root_.exists("direct-recorded")) {
                check(!recover->isVisible() && text.count(QStringLiteral("请帮我整理")) == 1,
                      "native message identity did not clear pending submission");
                phase_ = SubmissionRecovered;
            } else {
                check(recover->isVisible() && !text.contains(QStringLiteral("请帮我整理")) &&
                      !plan->isEnabled() && !permission->isEnabled(), "unconfirmed submission lost its review action");
                click(recover);
                phase_ = SubmissionReview;
            }
            break;
        case SubmissionReview:
            check(get<QDialog>("queueRecoveryDialog")->windowTitle().contains(QStringLiteral("消息发送")) &&
                  get<QPlainTextEdit>("queuedRecoveryText")->toPlainText().contains(QStringLiteral("请帮我整理")) &&
                  get<QLabel>("queuedRecoverySkill")->text().startsWith("$summary"),
                  "submission review lost the original message or skill");
            press("restoreQueuedButton");
            phase_ = SubmissionRecovered;
            break;
        case SubmissionRecovered:
            if (recover->isVisible() || !permission->isEnabled()) return;
            if (!root_.exists("direct-recorded"))
                check(input->toPlainText().contains(QStringLiteral("请帮我整理")) && skill->currentIndex() == 1 &&
                      send->isEnabled() && !text.contains(QStringLiteral("请帮我整理")), "restoration was not draft only");
            phase_ = Finished;
            std::puts("ui-replay-submission");
            std::fflush(stdout);
            QCoreApplication::quit();
            break;
        case Receipt:
            if (!root_.exists("receipt-pending") || !input->toPlainText().isEmpty()) return;
            check(!send->isEnabled() && !text.contains(QStringLiteral("请帮我整理")) && skill->currentIndex() == 0,
                  "successful native receipt without userMessage did not clear the submitted draft");
            releaseReply("receipt");
            phase_ = root_.exists("stop-case") ? StopFirst : Thinking;
            break;
        case StopFirst:
            if (!stop->isEnabled() || !text.contains(QStringLiteral("请帮我整理"))) return;
            click(stop);
            phase_ = SendAfterStop;
            break;
        case SendAfterStop:
            if (stop->isVisible() || !text.contains(QStringLiteral("中断"))) return;
            input->setPlainText(QStringLiteral("从待发队首开始。"));
            if (!send->isEnabled()) return;
            click(send);
            phase_ = WaitForStart;
            break;
        case WaitForStart:
            if (!startQueued->isVisible() || !startQueued->isEnabled() || queue->currentData() != "wait-1") return;
            check(!immediate->isVisible() && !steer->isVisible() && input->toPlainText().isEmpty() &&
                  !permission->isEnabled() && !plan->isEnabled() && !text.contains(QStringLiteral("从待发队首开始。")),
                  "stopped queue auto-started or enabled unsafe settings changes");
            capture("start-queued");
            holdButton("startQueuedButton",false);
            releaseReply("held-start");
            phase_ = ReplacedHead;
            break;
        case ReplacedHead:
            if (!startQueued->isEnabled() || !queue->currentText().contains(QStringLiteral("队首临时变更"))) return;
            releaseCancelled("startQueuedButton",false);
            holdButton("removeQueuedButton",true);
            releaseReply("held-remove");
            phase_ = RestoredHead;
            break;
        case RestoredHead:
            if (!startQueued->isEnabled() || !queue->currentText().contains(QStringLiteral("从待发队首开始"))) return;
            releaseCancelled("removeQueuedButton",true);
            releaseReply("allow-start");
            click(startQueued);
            phase_ = StartedQueue;
            break;
        case StartedQueue:
            if (!stop->isEnabled() || queue->isVisible() || !text.contains(QStringLiteral("从待发队首开始。"))) return;
            check(text.count(QStringLiteral("从待发队首开始。")) == 1 && !startQueued->isVisible(),
                  "explicit start duplicated the pending input");
            input->setPlainText(QStringLiteral("请整理第三轮。"));
            if (!send->isEnabled()) return;
            click(send);
            phase_ = HoldStop;
            break;
        case HoldStop:
            if (!root_.exists("advance-pending") || !input->toPlainText().isEmpty()) return;
            pointer(stop,QEvent::MouseButtonPress,stop->rect().center());
            check(stop->isDown(),"stop press not held during native queue transition");
            releaseReply("advance");
            phase_ = Advanced;
            break;
        case Advanced:
            if (!text.contains(QStringLiteral("请整理第三轮。")) || !stop->isEnabled() || queue->isVisible()) return;
            pointer(stop,QEvent::MouseButtonRelease,stop->rect().center());
            input->setPlainText(QStringLiteral("请保留到下一轮。"));
            if (!send->isEnabled()) return;
            click(send);
            phase_ = StopVerified;
            break;
        case StopVerified:
            if (!root_.exists("stale-stop-protected") || queue->currentData() != "wait-3") return;
            check(stop->isVisible() && !startQueued->isVisible() && text.count(QStringLiteral("请整理第三轮。")) == 1,
                  "old stop interrupted the next native turn");
            phase_ = Finished;
            std::puts("ui-replay-queue");
            std::fflush(stdout);
            QCoreApplication::quit();
            break;
        case Thinking:
            if (!root_.exists("thinking-pending") || !summary.contains(QStringLiteral("正在核对"))) return;
            check(get<QLabel>("sessionModelReroute")->isVisible() &&
                  get<QLabel>("sessionModelReroute")->text().contains("actual-model") &&
                  get<QComboBox>("sessionModelProfile")->currentText().contains("fixture-model"),
                  "native rerouting hidden or selected model replaced");
            check(sidebar->isVisible() && sidebar->width() >= 330 && sidebar->width() <= 360 &&
                  thinking->isVisible() && sidebar->isAncestorOf(get<QTextBrowser>("agentActivities")) &&
                  !text.contains(QStringLiteral("正在核对")) && !text.contains("not-public-fixture") &&
                  !summary.contains("not-public-fixture"), "public summary leaked or sidebar width is incorrect");
            press("toggleAgentSidebar");
            check(!sidebar->isVisible(), "thinking sidebar did not collapse");
            releaseReply("thinking");
            phase_ = HiddenThinking;
            break;
        case HiddenThinking:
            if (!root_.exists("auth-recovery-pending") ||
                !get<QLabel>("sessionStatus")->text().contains(QStringLiteral("鉴权"))) return;
            check(!thinking->isVisible() && !text.contains("not-public-fixture"),"hidden reasoning leaked");
            press("toggleAgentSidebar");
            phase_ = RestoredThinking;
            break;
        case RestoredThinking:
            if (!thinking->isVisible() || !summary.contains(QStringLiteral("按用户可见变化整理"))) return;
            check(summary.count(QStringLiteral("正在核对最近三次提交"))==1 && !summary.contains("not-public-fixture"),
                  "public summary duplicated or private text disclosed on expand");
            phase_ = AuthRecovery;
            break;
        case AuthRecovery:
            if (!get<QLabel>("sessionStatus")->text().contains(QStringLiteral("鉴权"))) return;
            check(get<QLabel>("agentActivityState")->text().contains(QStringLiteral("鉴权")), "authentication hidden");
            releaseReply("auth-recovery");
            phase_ = AutomaticReview;
            break;
        case AutomaticReview:
            if (!get<QLabel>("sessionStatus")->text().contains(QStringLiteral("自动审核"))) return;
            check(!get<QWidget>("requestPanel")->isVisible(),"automatic review requested a manual response");
            releaseReply("auto-review");
            phase_ = HoldRequest;
            break;
        case HoldRequest:
            if (!get<QWidget>("requestPanel")->isVisible() ||
                !get<QTextBrowser>("requestDetails")->toPlainText().contains("git status")) return;
            holdButton("approveButton",false);
            releaseReply("approve-held");
            phase_ = Approve;
            break;
        case Approve:
            if (!get<QWidget>("requestPanel")->isVisible() ||
                !get<QTextBrowser>("requestDetails")->toPlainText().contains("git log -3")) return;
            releaseCancelled("approveButton",false);
            check(actions.contains("git status --short") && actions.contains(QStringLiteral("检查工作区变化")) &&
                  actions.contains(QStringLiteral("已整理最近三次提交")) && !erase->isEnabled(),
                  "missing plan, visible progress or concurrent operation");
            check(input->toPlainText().isEmpty() && summary.contains(QStringLiteral("正在核对最近三次提交")) &&
                  !text.contains(QStringLiteral("正在核对最近三次提交")) &&
                  get<QTextBrowser>("requestDetails")->toPlainText().contains("git log -3"), "missing approval context");
            capture("approval");
            check(get<QAction>("cancelTurnAction") && !window_->findChild<QAction*>("approveSessionAction"),
                  "unoffered session decision");
            press("approveButton");
            phase_ = SessionChoice;
            break;
        case SessionChoice: {
            auto* menu = get<QPushButton>("approvalOptions")->menu();
            if (!menu || !menu->findChild<QAction*>("approveSessionAction")) return;
            check(!get<QPushButton>("approveButton")->isVisible(),"one-time grant offered despite native restriction");
            menu->findChild<QAction*>("approveSessionAction")->trigger();
            phase_ = ConfirmSession;
            break;
        }
        case ConfirmSession: {
            auto* box = get<QMessageBox>("confirmSessionApproval");
            check(box->defaultButton() == box->button(QMessageBox::Cancel),"session grant not opt-in");
            click(box->button(QMessageBox::Yes));
            phase_ = OptionalQuestion;
            break;
        }
        case OptionalQuestion: {
            if (!get<QLabel>("requestTitle")->text().contains(QStringLiteral("不阻塞"))) return;
            check(get<QLabel>("sessionStatus")->text().contains(QStringLiteral("可选问题")), "optional question blocked the turn");
            holdButton("approveButton",true);
            releaseReply("answer-held");
            phase_ = Ask;
            break;
        }
        case Ask:
            if (!get<QWidget>("requestPanel")->isVisible() ||
                !get<QTextBrowser>("requestDetails")->toPlainText().contains(QStringLiteral("发布说明的风格"))) return;
            releaseCancelled("approveButton",true);
            check(!window_->findChild<QDialog*>("userInputDialog") &&
                  get<QLabel>("sessionStatus")->text().contains(QStringLiteral("等待你的回答")),"replacement question opened automatically");
            press("approveButton");
            phase_ = Answer;
            break;
        case Answer:
            check(get<QComboBox>("questionAnswer")->currentIndex() < 0,"preselected user answer");
            get<QComboBox>("questionAnswer")->setCurrentIndex(0);
            press("submitAnswers");
            phase_ = Form;
            break;
        case Form:
            if (!get<QWidget>("requestPanel")->isVisible() ||
                !get<QLabel>("requestTitle")->text().contains(QStringLiteral("外部服务"))) return;
            check(get<QTextBrowser>("requestDetails")->toPlainText().contains(QStringLiteral("示例服务")),"missing service");
            press("approveButton");
            phase_ = Submit;
            break;
        case Submit:
            get<QLineEdit>("elicitationField")->setText("4");
            press("submitElicitationButton");
            check(get<QDialog>("elicitationDialog")->isVisible(),"invalid service answer submitted");
            get<QLineEdit>("elicitationField")->setText("2");
            press("submitElicitationButton");
            phase_ = MissingDiff;
            break;
        case MissingDiff: {
            if (!root_.exists("diff-pending") || !get<QWidget>("requestPanel")->isVisible() ||
                !get<QLabel>("requestTitle")->text().contains(QStringLiteral("修改文件"))) return;
            const auto details = get<QTextBrowser>("requestDetails")->toPlainText();
            check(details.contains(QStringLiteral("暂不能授权")) && !details.contains("unrelated") &&
                  !get<QPushButton>("approveButton")->isVisible() && get<QPushButton>("declineButton")->isEnabled(),
                  "missing patch allowed approval or borrowed a different item's diff");
            holdButton("declineButton",false);
            releaseReply("diff");
            phase_ = HoldDiff;
            break;
        }
        case HoldDiff: {
            if (!get<QTextBrowser>("requestDetails")->toPlainText().contains(QStringLiteral("待重新核对"))) return;
            releaseCancelled("declineButton",false);
            holdButton("approveButton",true);
            releaseReply("replace-diff");
            phase_ = Diff;
            break;
        }
        case Diff: {
            const auto details = get<QTextBrowser>("requestDetails")->toPlainText();
            if (!get<QPushButton>("approveButton")->isVisible() || !details.contains(QStringLiteral("初稿"))) return;
            releaseCancelled("approveButton",true);
            check(details.contains(QStringLiteral("docs/发布说明.md")) && details.contains(QStringLiteral("-草稿")) &&
                  details.contains(QStringLiteral("+发布说明 <b>初稿</b>")) && !details.contains("unrelated"),
                  "file approval omitted or mixed native changes");
            capture("file-approval");
            press("approveButton");
            phase_ = Decline;
            break;
        }
        case Decline:
            if (!get<QWidget>("requestPanel")->isVisible() ||
                !get<QLabel>("requestTitle")->text().contains(QStringLiteral("本轮权限"))) return;
            check(get<QTextBrowser>("requestDetails")->toPlainText().contains("network"), "missing permission scope");
            press("declineButton");
            phase_ = Result;
            break;
        case Result:
            if (!row("worker") || !row("inspector") || stop->isVisible() || !plan->isEnabled() ||
                !text.contains(QStringLiteral("本周更新"))) return;
            check(row("primary") && row("primary")->parent() == project(QStringLiteral("春禾手记")) &&
                  row("primary")->childCount() == 1 && row("inspector")->parent() == row("worker") &&
                  !erase->isEnabled() && get<QLabel>("agentActivityState")->text() == QStringLiteral("本会话空闲 · 1 个 Agent 运行中") &&
                  !actions.contains("git status --short"), "incorrect native hierarchy or stale operations");
            check(row("worker")->parent() == row("primary") && text.contains("c318be1") &&
                  get<QLabel>("contextUsage")->text().contains("912") && skill->currentIndex() == 0,
                  "missing child, command receipt, usage or skill reset");
            check(!remove->isEnabled(), "active child allowed project removal");
            capture("workbench");
            click(plan,QPoint(8,plan->height()/2));
            phase_ = Plan;
            break;
        case Plan:
            if (!plan->isChecked() || !plan->isEnabled()) return;
            check(get<QLabel>("sessionReviewer")->text() == QStringLiteral("自动审核"),
                  "effective automatic reviewer was misrepresented");
            input->setPlainText(QStringLiteral("再整理一份面向开发者的变更清单。"));
            click(send);
            phase_ = Running;
            break;
        case Running:
            if (!stop->isVisible() || !text.contains(QStringLiteral("变更清单")) ||
                !text.contains(QStringLiteral("先梳理接口与行为变化"))) return;
            check(plan->isChecked() && text.contains(QStringLiteral("拟定计划")) &&
                  actions.contains(QStringLiteral("先梳理接口与行为变化")) && !actions.contains(QStringLiteral("检查工作区变化")),
                  "plan stream appeared as a normal execution step");
            check(!get<QLabel>("sessionModelReroute")->isVisible(),"late reroute crossed turns");
            check(!window_->findChild<QPushButton*>("steerButton") && !window_->findChild<QPushButton*>("enqueueButton") &&
                  !plan->isEnabled() && skill->isEnabled() && summary.contains(QStringLiteral("依赖关系")) &&
                  !text.contains(QStringLiteral("依赖关系")),"unexpected busy controls or mixed reasoning");
            input->setPlainText(QStringLiteral("下一轮请生成简短摘要。"));
            if (!send->isEnabled()) return;
            click(send);
            phase_ = QueueReceipt;
            break;
        case QueueReceipt:
            if (!root_.exists("queue-pending") || !input->toPlainText().isEmpty()) return;
            check(!queue->isVisible() && !send->isEnabled(),
                  "client synthesized a queue entry or left a duplicate input");
            releaseReply("queue");
            phase_ = FirstQueued;
            break;
        case FirstQueued:
            if (!queue->isVisible() || queue->currentData() != "queued-native" || !steer->isEnabled()) return;
            check(queue->currentText().contains(QStringLiteral("简短摘要")) && input->toPlainText().isEmpty() &&
                  !text.contains(QStringLiteral("简短摘要")),"queue did not reflect native submission");
            check(immediate->isVisible() && !immediate->isEnabled(),"empty draft allowed immediate steering");
            input->setPlainText(QStringLiteral("当前回合请列出验证范围。"));
            window_->resize(800,600);
            phase_ = DirectNarrow;
            break;
        case DirectNarrow:
            check(window_->width() <= 800 && window_->height() <= 600 &&
                  immediate->text() == QStringLiteral("立即引导") && immediate->isEnabled() &&
                  immediate->width() >= immediate->fontMetrics().horizontalAdvance(immediate->text()) &&
                  send->isEnabled() && steer->isEnabled() && steer->text() == QStringLiteral("引导"),
                  "immediate and queued controls collided in narrow window");
            capture("immediate-narrow");
            click(immediate);
            phase_ = DirectPending;
            break;
        case DirectPending:
            if (!root_.exists("immediate-pending")) return;
            check(!immediate->isEnabled() && !send->isEnabled() &&
                  input->toPlainText() == QStringLiteral("当前回合请列出验证范围。") &&
                  !text.contains(QStringLiteral("当前回合请列出验证范围。")), "steer duplicated or echoed before receipt");
            input->setPlainText(draft_);
            releaseReply("immediate");
            phase_ = DirectAccepted;
            break;
        case DirectAccepted:
            if (!text.contains(QStringLiteral("当前回合请列出验证范围。")) || !immediate->isEnabled()) return;
            check(input->toPlainText() == draft_ && queue->count() == 1 && queue->currentData() == "queued-native" &&
                  text.count(QStringLiteral("当前回合请列出验证范围。")) == 1,
                  "direct steering touched queue, erased later edit or duplicated text");
            window_->resize(1506,952);
            input->setPlainText(QStringLiteral("请标记待核对项。"));
            skill->setCurrentIndex(1);
            click(immediate);
            phase_ = KeepDraft;
            break;
        case KeepDraft: {
            auto* box = get<QMessageBox>("confirmSteerNowSkill");
            check(box->text().contains(QStringLiteral("不会新加载所选技能的说明")) &&
                  box->button(QMessageBox::Cancel)->text() == QStringLiteral("保留草稿"),"missing direct skill warning");
            cancel("confirmSteerNowSkill");
            phase_ = AskDirect;
            break;
        }
        case AskDirect:
            check(input->toPlainText() == QStringLiteral("请标记待核对项。") && skill->currentIndex() == 1 &&
                  queue->count() == 1 && !text.contains(QStringLiteral("请标记待核对项。")), "cancel submitted the draft");
            click(immediate);
            phase_ = ConfirmDirect;
            break;
        case ConfirmDirect:
            click(get<QMessageBox>("confirmSteerNowSkill")->button(QMessageBox::Yes));
            phase_ = root_.exists("direct-interrupt") ? DirectDisconnect : SkillDirected;
            break;
        case DirectDisconnect:
            if (!root_.exists("direct-received")) return;
            check(!immediate->isEnabled() && input->toPlainText() == QStringLiteral("请标记待核对项。") &&
                  skill->currentIndex() == 1, "pending steer discarded the draft before acknowledgement");
            if (root_.exists("direct-edited")) {
                input->setPlainText(draft_);
                skill->setCurrentIndex(0);
            }
            press("reconnectButton");
            phase_ = DirectReconnect;
            break;
        case DirectReconnect:
            click(get<QMessageBox>("confirmReconnect")->button(QMessageBox::Yes));
            phase_ = BrowseQueue;
            break;
        case BrowseQueue:
            if (!root_.exists("direct-history") || !text.contains(QStringLiteral("变更清单")) ||
                queue->currentData() != "queued-native") return;
            check(!send->isEnabled() && !immediate->isVisible() && !root_.exists("explicit-resumed"),
                  "reconnect with a pending queue started work without consent");
            check(!mcp->toolTip().contains("rea_inspect") && !mcp->text().contains(QStringLiteral("已就绪")),
                  "disconnected thread retained the former MCP registration before resume");
            press("sessionToolsButton");
            phase_ = CancelResume;
            break;
        case CancelResume:
            if (!get<QPushButton>("resumeThread")->isVisible()) return;
            check(!get<QLabel>("goalResumeReason")->text().isEmpty(),"missing read-only resume reason");
            press("resumeThread");
            cancel("confirmGoalAction");
            phase_ = ExplicitResume;
            break;
        case ExplicitResume:
            check(!root_.exists("explicit-resumed"),"cancel resumed a pending queue");
            press("resumeThread");
            releaseReply("explicit-resume");
            confirmTools("confirmGoalAction");
            press("closeSessionTools");
            phase_ = DirectResumed;
            break;
        case DirectResumed: {
            if (!root_.exists("direct-history") || permission->currentIndex() < 0 || skill->count() < 2 ||
                !text.contains(QStringLiteral("变更清单")) || queue->currentData() != "queued-native") return;
            const bool recorded = root_.exists("direct-recorded"), edited = root_.exists("direct-edited");
            check(text.count(QStringLiteral("请标记待核对项。")) == int(recorded) &&
                  recover->isVisible() == !recorded && skill->currentIndex() == 0 &&
                  input->toPlainText() == (edited ? draft_ : QString{}) && send->isEnabled() == edited &&
                  !permission->isEnabled() && !plan->isEnabled() && !immediate->isVisible(),
                  "direct recovery duplicated an input, lost an edit or hid an unknown result");
            if (!recorded) {
                click(recover);
                phase_ = ReviewUnconfirmed;
            } else {
                if (!edited) {
                    QKeyEvent key(QEvent::KeyPress,Qt::Key_Return,Qt::ControlModifier);
                    QApplication::sendEvent(input,&key);
                }
                phase_ = RecoveredDirect;
            }
            break;
        }
        case ReviewUnconfirmed:
            check(get<QLabel>("queueRecoveryReason")->text().contains(QStringLiteral("立即引导结果未确认")) &&
                  get<QPlainTextEdit>("queuedRecoveryText")->toPlainText() == QStringLiteral("请标记待核对项。") &&
                  get<QLabel>("queuedRecoverySkill")->text().startsWith("$summary"),
                  "missing original text or skill after unconfirmed direct input");
            press("restoreQueuedButton");
            phase_ = RecoveredDirect;
            break;
        case RecoveredDirect:
            if (recover->isVisible()) return;
            if (!root_.exists("direct-recorded"))
                check(input->toPlainText() == QStringLiteral("请标记待核对项。") && skill->currentIndex() == 1 &&
                      !text.contains(QStringLiteral("请标记待核对项。")), "manual recovery did not restore the draft only");
            phase_ = Finished;
            std::puts("ui-replay-reconnected");
            std::fflush(stdout);
            QCoreApplication::quit();
            break;
        case SkillDirected:
            if (!text.contains(QStringLiteral("请标记待核对项。")) || !steer->isEnabled()) return;
            check(input->toPlainText().isEmpty() && skill->currentIndex() == 0 && !recover->isVisible() &&
                  queue->currentData() == "queued-native", "direct skill acceptance did not clear exactly the old draft");
            input->setPlainText(QStringLiteral("只列出工作概要。"));
            click(immediate);
            phase_ = DirectFailed;
            break;
        case DirectFailed:
            if (!root_.exists("immediate-declined") || !recover->isVisible()) return;
            check(!immediate->isEnabled() && input->toPlainText() == QStringLiteral("只列出工作概要。") &&
                  !text.contains(QStringLiteral("只列出工作概要。")) && queue->count() == 1,
                  "failed immediate steering lost the draft, dispatched it or enabled duplicate steering");
            click(recover);
            phase_ = DirectReview;
            break;
        case DirectReview: {
            const auto reason = get<QLabel>("queueRecoveryReason")->text();
            check(reason.contains(QStringLiteral("立即引导")) && !reason.contains(QStringLiteral("撤回")) &&
                  !reason.contains("private-direct-rejection") && !get<QPushButton>("restoreQueuedButton")->isEnabled() &&
                  get<QPlainTextEdit>("queuedRecoveryText")->toPlainText() == QStringLiteral("只列出工作概要。"),
                  "direct refusal leaked a diagnostic or was mislabeled as a queue operation");
            press("dismissRecoveryButton");
            phase_ = QueueSkill;
            break;
        }
        case QueueSkill: {
            if (recover->isVisible() || !steer->isEnabled()) return;
            skill->setCurrentIndex(1);
            input->setPlainText(QStringLiteral("请保留原有顺序。"));
            check(send->isEnabled(),"busy thread cannot queue a skill");
            QKeyEvent event(QEvent::KeyPress,Qt::Key_Return,Qt::ControlModifier);
            QApplication::sendEvent(input,&event);
            phase_ = EditAgain;
            break;
        }
        case EditAgain:
            if (!root_.exists("edit-pending")) return;
            input->clear();
            input->setPlainText(QStringLiteral("请保留原有顺序。"));
            releaseReply("edit");
            phase_ = SelectQueued;
            break;
        case SelectQueued:
            if (queue->count() != 2 || !steer->isEnabled()) return;
            check(input->toPlainText() == QStringLiteral("请保留原有顺序。") && skill->currentIndex() == 1 &&
                  queue->currentData() == "queued-native","queue receipt cleared new text or changed selection");
            skill->setCurrentIndex(0);
            input->setPlainText(draft_);
            queue->setCurrentIndex(1);
            check(queue->currentData() == "to-steer" && queue->currentText().contains("$summary"),
                  "second queued item lost its skill");
            capture("queue");
            if (root_.exists("unknown-delete")) {
                click(steer);
                phase_ = KeepQueued;
                break;
            }
            holdButton("steerQueuedButton",false);
            releaseReply("queue-aba");
            phase_ = QueueRoundTrip;
            break;
        case QueueRoundTrip:
            if (!root_.exists("held-guide-pending") || !steer->isEnabled() || queue->currentData()!="to-steer") return;
            check(queue->currentText().contains(QStringLiteral("请保留原有顺序")), "queue replayed obsolete item");
            releaseCancelled("steerQueuedButton",false);
            check(!window_->findChild<QMessageBox*>("confirmSkillSteer"),"reverted queue activated an old press");
            holdButton("steerQueuedButton",false);
            releaseReply("held-guide");
            phase_ = ReplacedGuide;
            break;
        case ReplacedGuide:
            if (!steer->isEnabled() || !queue->currentText().contains(QStringLiteral("待发内容已变"))) return;
            releaseCancelled("steerQueuedButton",false);
            check(!window_->findChild<QMessageBox*>("confirmSkillSteer"),"stale queue item prompted a steer");
            holdButton("manageQueuedButton",true);
            releaseReply("held-edit");
            phase_ = ReplacedEdit;
            break;
        case ReplacedEdit:
            if (!steer->isEnabled() || !queue->currentText().contains(QStringLiteral("请保留原有顺序"))) return;
            releaseCancelled("manageQueuedButton",true);
            check(!window_->findChild<QDialog*>("queuedMessageDialog"),"stale queue item opened editor");
            press("manageQueuedButton");
            check(get<QLabel>("queuedEditorSkills")->text().contains("$summary"),"queue editor omitted skill");
            get<QPlainTextEdit>("queuedEditor")->setPlainText(QStringLiteral("不要保存"));
            check(!get<QPushButton>("moveQueuedUp")->isEnabled(),"reorder could discard unsaved text");
            press("saveQueuedEdit");
            phase_ = DeniedEdit;
            break;
        case DeniedEdit:
            if (get<QLabel>("queuedEditStatus")->text().contains(QStringLiteral("正在更新"))) return;
            check(!get<QLabel>("queuedEditStatus")->text().contains("private-queue-refusal") &&
                  !get<QLabel>("queuedEditStatus")->text().isEmpty() &&
                  !get<QPushButton>("saveQueuedEdit")->isEnabled() &&
                  get<QPlainTextEdit>("queuedEditor")->toPlainText() == QStringLiteral("不要保存") &&
                  queue->currentData() == "to-steer" && !queue->currentText().contains(QStringLiteral("不要保存")) &&
                  input->toPlainText() == draft_, "rejected edit lost draft or changed queue");
            press("cancelQueuedEdit");
            phase_ = ReopenQueue;
            break;
        case ReopenQueue:
            if (!root_.exists("stale-order-pending") || window_->findChild<QDialog*>("queuedMessageDialog") ||
                !steer->isEnabled() || !get<QPushButton>("manageQueuedButton")->isEnabled()) return;
            press("manageQueuedButton");
            check(get<QPushButton>("moveQueuedUp")->isEnabled(),"native queue could not initially move");
            releaseReply("stale-order");
            phase_ = StaleOrder;
            break;
        case StaleOrder:
            if (!get<QLabel>("queuedEditStatus")->text().contains(QStringLiteral("队列已变化"))) return;
            check(!get<QPushButton>("moveQueuedUp")->isEnabled() && !get<QPushButton>("saveQueuedEdit")->isEnabled() &&
                  get<QPlainTextEdit>("queuedEditor")->isReadOnly() && queue->currentData() == "to-steer" &&
                  input->toPlainText() == draft_,"opaque input change left stale edit or reorder enabled");
            press("cancelQueuedEdit");
            phase_ = ChangeText;
            break;
        case ChangeText:
            if (window_->findChild<QDialog*>("queuedMessageDialog") || !steer->isEnabled() ||
                !get<QPushButton>("manageQueuedButton")->isEnabled()) return;
            press("manageQueuedButton");
            get<QPlainTextEdit>("queuedEditor")->setPlainText(QStringLiteral("请保留原有顺序。\n补一份变更记录。"));
            press("saveQueuedEdit");
            phase_ = SavedEdit;
            break;
        case SavedEdit:
            if (window_->findChild<QDialog*>("queuedMessageDialog") || !steer->isEnabled() ||
                !queue->currentText().contains(QStringLiteral("变更记录"))) return;
            check(queue->currentText().contains("$summary") && queue->currentData() == "to-steer" &&
                  input->toPlainText() == draft_, "editing queue corrupted message identity, skills or draft");
            press("manageQueuedButton");
            get<QPlainTextEdit>("queuedEditor")->setPlainText(QStringLiteral("请保留原有顺序。"));
            press("saveQueuedEdit");
            phase_ = RevertedEdit;
            break;
        case RevertedEdit:
            if (window_->findChild<QDialog*>("queuedMessageDialog") || !steer->isEnabled() ||
                queue->currentText().contains(QStringLiteral("变更记录"))) return;
            press("manageQueuedButton");
            press("moveQueuedUp");
            phase_ = MovedUp;
            break;
        case MovedUp:
            if (window_->findChild<QDialog*>("queuedMessageDialog") || !steer->isEnabled() ||
                queue->itemData(0) != "to-steer") return;
            check(queue->currentData() == "to-steer" && queue->itemData(1) == "queued-native",
                  "queue selection followed index instead of identity");
            press("manageQueuedButton");
            check(!get<QPushButton>("moveQueuedUp")->isEnabled(),"first item could move up");
            press("moveQueuedDown");
            phase_ = MovedDown;
            break;
        case MovedDown:
            if (window_->findChild<QDialog*>("queuedMessageDialog") || !steer->isEnabled() ||
                queue->itemData(1) != "to-steer") return;
            check(queue->currentData() == "to-steer" && input->toPlainText() == draft_ &&
                  queue->itemData(0) == "queued-native", "native reorder lost selection, head or draft");
            click(steer);
            phase_ = KeepQueued;
            break;
        case KeepQueued: {
            auto* prompt = get<QMessageBox>("confirmSkillSteer");
            check(prompt->text().contains(QStringLiteral("不会新加载所选技能的说明")) &&
                  prompt->button(QMessageBox::Cancel)->text() == QStringLiteral("保持排队"),
                  "missing skill limitation or wrong default");
            cancel("confirmSkillSteer");
            phase_ = AskAgain;
            break;
        }
        case AskAgain:
            check(queue->count() == 2 && queue->currentData() == "to-steer" &&
                  input->toPlainText() == draft_ && !root_.exists("transfer-started"),
                  "keeping the skill queued deleted input");
            click(steer);
            phase_ = ConfirmGuide;
            break;
        case ConfirmGuide:
            click(get<QMessageBox>("confirmSkillSteer")->button(QMessageBox::Yes));
            phase_ = AwaitReceipt;
            break;
        case AwaitReceipt:
            if (!root_.exists("steer-receipt-pending") ||
                !get<QLabel>("sessionStatus")->text().contains(QStringLiteral("等待原生消息回执"))) return;
            check(!steer->isEnabled() && !recover->isVisible() && input->toPlainText() == draft_ &&
                  !text.contains(QStringLiteral("请保留原有顺序。")),
                  "accepted steer was offered for recovery or echoed before the native receipt");
            releaseReply("steer-receipt");
            phase_ = Steered;
            break;
        case Steered:
            if (!text.contains(QStringLiteral("请保留原有顺序。")) || !text.contains(QStringLiteral("再按影响范围分组")) ||
                queue->count() != 1 || !send->isEnabled()) return;
            check(!recover->isVisible() && !get<QLabel>("sessionStatus")->text().contains(QStringLiteral("等待原生消息回执")) &&
                  queue->currentData() == "queued-native" && input->toPlainText() == draft_ &&
                  text.count(QStringLiteral("先梳理接口与行为变化")) == 1 && root_.exists("transfer-started"),
                  "steering deleted the head, cleared the draft or duplicated the plan");
            input->setPlainText(QStringLiteral("请检查文档格式。"));
            click(send);
            phase_ = RecoverQueued;
            break;
        case RecoverQueued:
            if (queue->count() != 2 || !steer->isEnabled()) return;
            queue->setCurrentIndex(1);
            check(queue->currentData() == "to-recover" && input->toPlainText().isEmpty(),"missing text-only entry");
            input->setPlainText(draft_);
            click(steer);
            check(!window_->findChild<QMessageBox*>("confirmSkillSteer"),"text-only steer prompted");
            phase_ = RecoverMessage;
            break;
        case RecoverMessage:
            if (!get<QPushButton>("queueRecoveryButton")->isVisible() || queue->count() != 1) return;
            check(input->toPlainText() == draft_ && !text.contains(QStringLiteral("请检查文档格式。")),
                  "failed transfer replaced a draft or inserted a user message");
            press("queueRecoveryButton");
            phase_ = ProtectDraft;
            break;
        case ProtectDraft:
            check(!get<QPushButton>("restoreQueuedButton")->isEnabled() &&
                  get<QPlainTextEdit>("queuedRecoveryText")->toPlainText() == QStringLiteral("请检查文档格式。"),
                  "recovery lost content or enabled overwriting a draft");
            if (root_.exists("unknown-delete")) {
                check(root_.exists("lost-reply") && get<QLabel>("queueRecoveryReason")->text().contains(QStringLiteral("撤回结果未确认")),
                      "unknown withdrawal reported as confirmed");
                press("closeRecoveryButton");
                phase_ = Finished;
                std::puts("ui-replay-pending");
                std::fflush(stdout);
                QCoreApplication::quit();
                break;
            }
            check(get<QLabel>("queueRecoveryReason")->text().contains(QStringLiteral("已撤回")),
                  "confirmed withdrawal not distinguished from unknown");
            press("closeRecoveryButton");
            input->clear();
            phase_ = ReviewAgain;
            break;
        case ReviewAgain:
            press("queueRecoveryButton");
            phase_ = Restore;
            break;
        case Restore:
            press("restoreQueuedButton");
            phase_ = Dequeued;
            break;
        case Dequeued:
            if (get<QPushButton>("queueRecoveryButton")->isVisible()) return;
            check(input->toPlainText() == QStringLiteral("请检查文档格式。") && queue->currentData() == "queued-native",
                  "explicit recovery did not restore the unsent text");
            press("removeQueuedButton");
            phase_ = Stop;
            break;
        case Damaged:
            if (!row("worker") || !row("primary") || tree->currentItem() != row("primary") ||
                !text.contains(QStringLiteral("变更清单"))) return;
            check(get<QLabel>("sessionStatus")->text().contains(QStringLiteral("损坏")) &&
                  !recover->isVisible() && !immediate->isEnabled(),"damaged recovery hidden or offered for automatic reuse");
            input->setPlainText(draft_);
            check(!send->isEnabled(),"damaged recovery allowed duplicate input");
            press("reviewRecoveryIssue");
            check(!get<QPushButton>("isolateRecovery")->isEnabled() &&
                  get<QLabel>("recoveryIssueInfo")->text().contains(QStringLiteral("损坏")), "unsafe isolation default");
            press("cancelRecoveryIsolation");
            select("worker");
            phase_ = DamagedChild;
            break;
        case DamagedChild:
            if (!text.contains(QStringLiteral("子线程已核对"))) return;
            check(!get<QLabel>("sessionStatus")->text().contains(QStringLiteral("损坏")) &&
                  !plan->isVisible(),"parent warning or plan mode escaped into agent");
            select("primary");
            phase_ = DamagedReturn;
            break;
        case DamagedReturn: {
            if (!text.contains(QStringLiteral("变更清单")) || permission->currentIndex() < 0) return;
            check(!send->isEnabled() && input->toPlainText() == draft_ &&
                  get<QLabel>("sessionStatus")->text().contains(QStringLiteral("损坏")), "reopening bypassed recovery warning");
            press("reviewRecoveryIssue");
            auto* historyCheck = get<QCheckBox>("recoveryHistoryChecked");
            auto* queueCheck = get<QCheckBox>("recoveryQueueChecked");
            click(historyCheck,QPoint(8,historyCheck->height()/2));
            check(!get<QPushButton>("isolateRecovery")->isEnabled(),"isolation skipped the queue check");
            click(queueCheck,QPoint(8,queueCheck->height()/2));
            check(get<QDialog>("recoveryIssueDialog")->grab().save(root_.filePath("isolate-recovery.png")),
                  "recovery screenshot failed");
            press("isolateRecovery");
            phase_ = Isolated;
            break;
        }
        case Isolated:
            if (get<QPushButton>("reviewRecoveryIssue")->isVisible() || !send->isEnabled()) return;
            check(input->toPlainText() == draft_ && !recover->isVisible(),"isolation consumed draft or restored corrupt input");
            phase_ = Finished;
            std::puts("ui-replay-damaged");
            std::fflush(stdout);
            QCoreApplication::quit();
            break;
        case ColdRecovery:
            if (!row("worker") || !row("primary") || tree->currentItem() != row("primary") ||
                !recover->isVisible() || !mcp->text().contains(QStringLiteral("已就绪")) ||
                !text.contains(QStringLiteral("变更清单")) || permission->currentIndex() < 0) return;
            check(plan->isChecked() && input->toPlainText().isEmpty() && !text.contains(QStringLiteral("请检查文档格式。")) &&
                  !permission->isEnabled() && !plan->isEnabled() && !erase->isEnabled() && !remove->isEnabled(),
                  "restart discarded recovery, allowed a settings change or auto-inserted an input");
            select("worker");
            phase_ = ColdChild;
            break;
        case ColdChild:
            if (!text.contains(QStringLiteral("子线程已核对"))) return;
            check(!recover->isVisible() && mcp->text().contains(QStringLiteral("未核对")) &&
                  !mcp->toolTip().contains("rea_inspect") && !mcp->toolTip().contains("search_guidance"), "recovery or MCP tools escaped their thread");
            select("primary");
            phase_ = ColdReturn;
            break;
        case ColdReturn:
            if (!recover->isVisible() || permission->currentIndex() < 0 || !mcp->text().contains(QStringLiteral("已就绪"))) return;
            check(!permission->isEnabled() && !plan->isEnabled(), "pending input allowed changing effective policy");
            press("queueRecoveryButton");
            phase_ = ColdReview;
            break;
        case ColdReview:
            check(get<QLabel>("queueRecoveryReason")->text().contains(QStringLiteral("撤回结果未确认")) &&
                  get<QPlainTextEdit>("queuedRecoveryText")->toPlainText() == QStringLiteral("请检查文档格式。"),
                  "restart changed the uncertain input");
            press("restoreQueuedButton");
            phase_ = ColdRestored;
            break;
        case ColdRestored:
            if (recover->isVisible()) return;
            check(input->toPlainText() == QStringLiteral("请检查文档格式。") && send->isEnabled() &&
                  !text.contains(QStringLiteral("请检查文档格式。")), "explicit recovery was not draft only");
            phase_ = Finished;
            std::puts("ui-replay-restored");
            std::fflush(stdout);
            QCoreApplication::quit();
            break;
        case Stop:
            if (queue->isVisible()) return;
            press("reconnectButton");
            cancel("confirmReconnect");
            click(stop);
            phase_ = Interrupted;
            break;
        case Interrupted:
            if (stop->isVisible() || !text.contains(QStringLiteral("中断"))) return;
            check(!remove->isEnabled() &&
                  !get<QWidget>("requestPanel")->isVisible(), "child approval leaked or allowed project removal");
            input->setPlainText(draft_);
            press("sessionToolsButton");
            toolsTab(1);
            phase_ = SwitchBoard;
            break;
        case SwitchBoard:
            if (!boardReady("release")) return;
            get<QLineEdit>("boardQuery")->setText(QStringLiteral("切换"));
            press("boardSearch");
            phase_ = LateBoard;
            break;
        case LateBoard:
            if (!root_.exists("board-switch-pending")) return;
            select("worker");
            releaseReply("board-switch");
            phase_ = Child;
            break;
        case Child:
            if (!text.contains(QStringLiteral("子线程已核对"))) return;
            check(!get<QPushButton>("sessionToolsButton")->isVisible() && !text.contains("late-board-content") &&
                  !window_->findChild<QDialog*>("sessionToolsDialog"),"late message board crossed into child");
            check(!plan->isVisible() && !get<QLabel>("sessionModelReroute")->isVisible() &&
                  !get<QLabel>("sessionReviewer")->isVisible(), "live settings leaked into agent view");
            check(root_.exists("guide-worker-queried") && mcp->text() == QStringLiteral("REA MCP 未注册") &&
                  !mcp->toolTip().contains("guided_workflows") && !mcp->toolTip().contains("rea_inspect") && !mcp->toolTip().contains("search_guidance") &&
                  !mcp->toolTip().contains("read_guidance_section"),
                  "child inherited parent's MCP status");
            check(!immediate->isVisible() && !text.contains("c318be1") && summary.isEmpty() && input->isReadOnly() && input->toPlainText().isEmpty() &&
                  !send->isEnabled() && !permission->isEnabled() && permission->currentIndex() < 0 &&
                  tree->currentItem() == row("worker"),
                  "child exposed parent content or actions");
            check(get<QTextBrowser>("requestDetails")->toPlainText().contains(QStringLiteral("子线程申请")),
                  "missing child approval");
            check(!get<QPushButton>("approveButton")->isVisible(),"child borrowed the parent's file approval");
            context(row("worker"));
            check(!QApplication::activePopupWidget(), "read-only Agent offered a management menu");
            press("declineButton");
            select("inspector");
            phase_ = Inspect;
            break;
        case Inspect:
            if (!actions.contains("docs/editor/") || !actions.contains("selection_history_controller.cpp") ||
                !actions.contains(QStringLiteral("已定位到光标跳动"))) return;
            check(root_.exists("guide-inspector-queried") && mcp->text() == QStringLiteral("REA MCP 已取消") &&
                  !mcp->toolTip().contains("rea_inspect") && !mcp->toolTip().contains("search_guidance"), "nested agent lost its independent MCP status");
            check(tree->currentItem() == row("inspector") && input->isReadOnly() && !erase->isEnabled() &&
                  !actions.contains("git status --short") && !summary.contains(QStringLiteral("依赖关系")) &&
                  summary.contains(QStringLiteral("对比编辑器改动")) && !text.contains(QStringLiteral("对比编辑器改动")),
                  "activity or public summary crossed threads");
            window_->resize(1506,952);
            phase_ = InspectWide;
            break;
        case InspectWide:
            capture("activities");
            window_->resize(800,600);
            phase_ = InspectNarrow;
            break;
        case InspectNarrow:
            check(window_->width() <= 800 && window_->height() <= 600, "long command expanded workbench");
            check(!sidebar->isVisible(),"activities should collapse in a narrow window");
            check(get<QTextBrowser>("messageHistory")->width() > 400, "collapsed sidebar left unused space");
            capture("activities-narrow");
            press("toggleAgentSidebar");
            phase_ = OpenNarrow;
            break;
        case OpenNarrow:
            check(window_->width() <= 800 && window_->height() <= 600 && thinking->isVisible() &&
                  thinking->width() > 180 && get<QTextBrowser>("messageHistory")->width() > 260,
                  "narrow sidebar covered chat or expanded window");
            capture("thinking-narrow",false);
            press("toggleAgentSidebar");
            phase_ = Parent;
            break;
        case Parent: {
            check(tree->isVisible() && !sidebar->isVisible(),"closing narrow sidebar lost navigation");
            auto* root = row("primary");
            check(root && tree->currentItem() != root, "context menu needs a different thread");
            releaseReply("noncurrent");
            context(root);
            check(get<QMenu>("threadMenu")->isVisible(), "thread context menu did not open");
            get<QMenu>("threadMenu")->close();
            check(tree->currentItem() == row("inspector") && !get<QAction>("compactThreadAction")->isEnabled() &&
                  !get<QAction>("backgroundTerminalsAction")->isEnabled(), "cancel selected or exposed another session");
            context(row("primary"));
            menuAction("markThreadReadAction");
            phase_ = OtherUnread;
            break;
        }
        case OtherUnread:
            if (!row("primary") || row("primary")->text(1) != QStringLiteral("未读")) return;
            check(tree->currentItem() == row("inspector") && input->isReadOnly(), "mark unread stole current thread");
            context(row("primary"));
            menuAction("markThreadReadAction");
            phase_ = OtherRead;
            break;
        case OtherRead:
            if (!row("primary") || !row("primary")->text(1).isEmpty()) return;
            check(tree->currentItem() == row("inspector") && input->isReadOnly(), "mark read stole current thread");
            releaseReply("select-parent");
            select("primary");
            phase_ = Returning;
            break;
        case Returning: {
            if (!earlier->isVisible() || !text.contains(QStringLiteral("变更清单"))) return;
            if (!remove->isEnabled()) return;
            check(plan->isChecked(),"reopening the original native thread lost active plan mode");
            check(mcp->text() == QStringLiteral("REA MCP 已就绪") && mcp->toolTip().contains("guided_workflows") &&
                  mcp->toolTip().contains("rea_inspect"),
                  "parent did not recover its MCP inventory after child navigation");
            context(row("primary"));
            auto* menu = get<QMenu>("threadMenu");
            check(menu->isVisible() && get<QAction>("renameThreadAction")->isEnabled() &&
                  erase->isEnabled() && menu->actions().last() == erase &&
                  !menu->actions().contains(create) && !menu->actions().contains(remove),
                  "wrong or stale thread menu after switching");
            check(menu->findChild<QAction*>("compactThreadAction") && menu->findChild<QAction*>("forkThreadAction") &&
                  menu->findChild<QAction*>("archiveThreadAction"),"incomplete native history menu");
            menuAction("compactThreadAction");
            cancel("compactThreadDialog");
            check(remove->isEnabled(), "resolved child still blocks removal");
            check(get<QLabel>("agentActivityState")->text() == QStringLiteral("空闲"), "stale descendant activity");
            check(!text.contains("c318be1") && input->toPlainText() == draft_, "history or draft crossed threads");
            check(summary.contains(QStringLiteral("依赖关系")) && !summary.contains(QStringLiteral("最近三次提交")),
                  "private or earlier history appeared on the current page");
            check(!sidebar->isVisible() && !summary.contains(QStringLiteral("对比编辑器改动")),
                  "hidden sidebar retained the other thread's summary");
            press("toggleAgentSidebar");
            const auto current = thinking->toPlainText();
            check(thinking->isVisible() && current==summary && current.count(QStringLiteral("依赖关系"))==1 &&
                  !current.contains(QStringLiteral("最近三次提交")) && !current.contains(QStringLiteral("对比编辑器改动")) &&
                  !current.contains("not-public-fixture"),
                  "opening current summary changed its content");
            press("toggleAgentSidebar");
            check(tree->isVisible() && !sidebar->isVisible(),"closing current summary lost navigation");
            auto* history = get<QTextBrowser>("messageHistory");
            const auto selected = history->document()->find(QStringLiteral("面向开发者的变更清单"));
            check(!selected.isNull(), "cannot select a recent message");
            history->setTextCursor(selected);
            beforePrepend_ = selected.selectionStart();
            click(earlier);
            phase_ = Deferred;
            break;
        }
        case Deferred: {
            if (earlier->isVisible() || !text.contains(QStringLiteral("查看完整结果"))) return;
            check(!text.contains("c318be1") && !root_.exists("output-requested"),"tool output was not deferred");
            auto* history = get<QTextBrowser>("messageHistory");
            check(history->textCursor().selectedText()==QStringLiteral("面向开发者的变更清单") &&
                  history->textCursor().selectionStart()>beforePrepend_,
                  "prepending history changed the selected words or their message");
            auto cursor = history->document()->find(QStringLiteral("查看完整结果"));
            check(!cursor.isNull() && cursor.charFormat().anchorHref().startsWith("tooloutput:"),
                  "missing per-item output link");
            cursor.setPosition(cursor.selectionStart()+2);
            history->setTextCursor(cursor);
            history->ensureCursorVisible();
            releaseReply("allow-output");
            click(history->viewport(),history->cursorRect(cursor).center());
            phase_ = LoadingOutput;
            break;
        }
        case LoadingOutput:
            if (!root_.exists("output-pending") || !text.contains(QStringLiteral("正在读取结果"))) return;
            check(!text.contains("c318be1") && input->toPlainText() == draft_, "pending output changed the draft or leaked text");
            releaseReply("output");
            phase_ = Older;
            break;
        case Older: {
            if (earlier->isVisible() || !text.contains("c318be1")) return;
            check(text.count("c318be1") == 1 && text.count(QStringLiteral("变更清单")) == 1 &&
                  !text.contains(QStringLiteral("正在核对最近三次提交")) && summary.count(QStringLiteral("最近三次提交")) == 1 &&
                  summary.indexOf(QStringLiteral("最近三次提交")) < summary.indexOf(QStringLiteral("依赖关系")) &&
                  text.count(QStringLiteral("拟定计划")) == 1 && text.contains(QStringLiteral("再按影响范围分组")) &&
                  text.indexOf("c318be1") < text.indexOf(QStringLiteral("变更清单")) && input->toPlainText() == draft_,
                  "history order, deduplication or draft failed");
            check(!sidebar->isVisible(),"history loading unexpectedly opened the sidebar");
            press("toggleAgentSidebar");
            const auto expanded = thinking->toPlainText();
            check(thinking->isVisible() && expanded==summary && expanded.count(QStringLiteral("依赖关系"))==1 &&
                  !expanded.contains(QStringLiteral("对比编辑器改动")) && !expanded.contains("not-public-fixture"),
                  "opening prepended summary changed its content");
            press("toggleAgentSidebar");
            check(tree->isVisible() && !sidebar->isVisible(),"closing expanded history lost navigation");
            window_->resize(800,600);
            phase_ = Narrow;
            break;
        }
        case Narrow:
            check(window_->width() <= 800 && window_->height() <= 600, "workbench minimum too large");
            capture("narrow");
            context(row("primary"));
            check(get<QAction>("markThreadReadAction")->text() == QStringLiteral("标为未读"),
                  "wrong native reading state");
            menuAction("markThreadReadAction");
            phase_ = MarkedUnread;
            break;
        case MarkedUnread:
            if (!row("primary") || row("primary")->text(1) != QStringLiteral("未读") || !remove->isEnabled()) return;
            context(row("primary"));
            check(get<QAction>("markThreadReadAction")->text() == QStringLiteral("标为已读") &&
                  row("primary")->font(0).bold(), "unread thread not marked");
            menuAction("markThreadReadAction");
            phase_ = MarkedRead;
            break;
        case MarkedRead:
            if (!root_.exists("read-marked") || row("primary")->text(1) == QStringLiteral("未读") || !remove->isEnabled()) return;
            projectAction("permissionProfilesAction");
            phase_ = LateCatalog;
            break;
        case LateCatalog:
            if (!root_.exists("catalog-late-pending")) return;
            check(!get<QPushButton>("applyNativeCatalog")->isEnabled(), "unconfirmed catalog allowed writes");
            press("closeNativeCatalog");
            phase_ = OpenSkills;
            break;
        case OpenSkills:
            if (window_->findChild<QDialog*>("nativeCatalogDialog")) return;
            projectAction("manageSkillsAction");
            releaseReply("catalog-late");
            phase_ = AwaitSkills;
            break;
        case AwaitSkills: {
            auto* list = get<QListWidget>("nativeCatalogList");
            if (!list->isEnabled()) return;
            check(list->count() == 1 && list->currentItem()->text().contains("$summary") &&
                  get<QPushButton>("applyNativeCatalog")->text().contains(QStringLiteral("停用")),
                  "late permission list replaced native skill catalog");
            captureDialog("skills");
            press("applyNativeCatalog");
            cancel("confirmNativeAction");
            check(!root_.exists("disable-skill"),"cancel saved skill settings");
            phase_ = UnavailableSkill;
            break;
        }
        case UnavailableSkill:
            if (window_->findChild<QMessageBox*>("confirmNativeAction")) return;
            press("applyNativeCatalog");
            confirmNative();
            phase_ = EnabledSkill;
            break;
        case EnabledSkill:
            if (skill->count() != 1 || !root_.exists("disable-skill") ||
                !get<QPushButton>("applyNativeCatalog")->isEnabled()) return;
            check(!skill->isEnabled() && get<QPushButton>("applyNativeCatalog")->text().contains(QStringLiteral("启用")),
                  "disabled skill still selectable");
            press("applyNativeCatalog");
            confirmNative();
            phase_ = OpenProfiles;
            break;
        case OpenProfiles:
            if (skill->count() != 2 || !root_.exists("enable-skill") ||
                !get<QPushButton>("applyNativeCatalog")->isEnabled()) return;
            press("closeNativeCatalog");
            phase_ = Profiles;
            break;
        case Profiles:
            if (window_->findChild<QDialog*>("nativeCatalogDialog")) return;
            projectAction("permissionProfilesAction");
            phase_ = OpenTerminals;
            break;
        case OpenTerminals: {
            auto* list = get<QListWidget>("nativeCatalogList");
            if (!list->isEnabled()) return;
            auto* apply = get<QPushButton>("applyNativeCatalog");
            check(list->count()==4 && apply->isEnabled() && list->item(0)->text().contains("build-review"),
                  "allowed native profile unavailable");
            list->setCurrentRow(1);
            check(!apply->isEnabled(), "disallowed profile offered");
            list->setCurrentRow(3);
            check(apply->isEnabled() && permission->currentData() == "workspace-write",
                  "reading native profiles changed access or hid read-only profile");
            list->setCurrentRow(0);
            captureDialog("profiles");
            press("applyNativeCatalog");
            auto* box = get<QMessageBox>("confirmPermissionProfile");
            check(box->defaultButton() == box->button(QMessageBox::Cancel) &&
                  box->informativeText().contains(QStringLiteral("联网")) &&
                  permission->currentData() == "workspace-write", "named profile applied before explicit confirmation");
            click(box->button(QMessageBox::Yes));
            phase_ = CustomReady;
            break;
        }
        case CustomReady: {
            if (permission->currentData() != "profile:build-review" || !permission->isEnabled()) return;
            const auto review = get<QLabel>("sessionReviewer")->text();
            check(review.contains(QStringLiteral("由你审批")) && review.contains(QStringLiteral("可联网")),
                  "custom permission hid effective sandbox or reviewer");
            permission->setCurrentIndex(permission->findData("workspace-write"));
            phase_ = Terminals;
            break;
        }
        case Terminals:
            if (window_->findChild<QDialog*>("nativeCatalogDialog") || permission->currentData() != "workspace-write" ||
                !permission->isEnabled()) return;
            context(row("primary"));
            menuAction("backgroundTerminalsAction");
            phase_ = TerminateOne;
            break;
        case TerminateOne: {
            auto* list = get<QListWidget>("nativeCatalogList");
            if (!list->isEnabled()) return;
            check(list->count() == 2, "terminal inventory incomplete");
            list->setCurrentRow(1);
            check(get<QPlainTextEdit>("nativeCatalogDetail")->toPlainText().contains(QStringLiteral("整理静态资源")),
                  "wrong native terminal selected");
            captureDialog("terminals");
            press("applyNativeCatalog");
            check(get<QMessageBox>("confirmNativeAction")->text().contains("terminal-2"),"wrong terminal confirmation");
            cancel("confirmNativeAction");
            phase_ = CleanTerminals;
            break;
        }
        case CleanTerminals:
            if (window_->findChild<QMessageBox*>("confirmNativeAction")) return;
            check(!root_.exists("terminal-ended"),"cancel ended terminal");
            press("applyNativeCatalog");
            confirmNative();
            phase_ = EmptyTerminals;
            break;
        case EmptyTerminals: {
            auto* list = get<QListWidget>("nativeCatalogList");
            if (!list->isEnabled() || !root_.exists("terminal-ended")) return;
            if (!root_.exists("terminals-cleaned")) {
                check(list->count()==1 && list->item(0)->text().contains("terminal-1"),"end targeted the wrong terminal");
                press("cleanTerminalsButton");
                confirmNative();
                break;
            }
            check(!list->count() && !get<QPushButton>("cleanTerminalsButton")->isEnabled() &&
                  !get<QPushButton>("applyNativeCatalog")->isEnabled(), "empty terminals still actionable");
            press("closeNativeCatalog");
            phase_ = OpenSearch;
            break;
        }
        case OpenSearch: {
            if (window_->findChild<QDialog*>("nativeCatalogDialog")) return;
            context(project(QStringLiteral("春禾手记")));
            menuAction("searchHistoryAction");
            phase_ = Search;
            break;
        }
        case Search:
            get<QLineEdit>("historySearchText")->setText(QStringLiteral("发布说明"));
            press("historySearchButton");
            phase_ = SearchResults;
            break;
        case SearchResults: {
            auto* results = get<QListWidget>("historyResults");
            if (results->count() == 0) return;
            check(results->count() == 1 && results->item(0)->data(Qt::UserRole) == "primary",
                  "unexpected search identity");
            get<QComboBox>("historySearchScope")->setCurrentIndex(1);
            check(!results->count() && !get<QPushButton>("openHistoryButton")->isEnabled(),
                  "title results survived switching to body search");
            get<QLineEdit>("historySearchText")->setText(QStringLiteral("变更条目"));
            press("historySearchButton");
            phase_ = PartialBody;
            break;
        }
        case PartialBody: {
            if (!get<QLineEdit>("historySearchText")->isEnabled()) return;
            auto* results = get<QListWidget>("historyResults");
            check(results->count() == 100 && results->item(0)->text().contains(QStringLiteral("变更条目 1。")) &&
                  get<QLabel>("historyStatus")->text().contains(QStringLiteral("部分")) &&
                  get<QPushButton>("moreHistoryResults")->isVisible(), "missing continuation for partial matches");
            results->setCurrentRow(0);
            press("moreHistoryResults");
            phase_ = MoreBody;
            break;
        }
        case MoreBody: {
            if (!get<QLineEdit>("historySearchText")->isEnabled()) return;
            auto* results = get<QListWidget>("historyResults");
            check(results->count() == 101 && results->currentRow() == 0 &&
                  results->item(100)->text().contains(QStringLiteral("变更条目 101。")) &&
                  !get<QPushButton>("moreHistoryResults")->isVisible(), "lost native search cursor, selection or first page");
            get<QLineEdit>("historySearchText")->setText(QStringLiteral("标签筛选"));
            check(!results->count() && !get<QPushButton>("moreHistoryResults")->isVisible(),
                  "new search retained old matches or cursor");
            press("historySearchButton");
            phase_ = SearchBody;
            break;
        }
        case SearchBody: {
            auto* results = get<QListWidget>("historyResults");
            if (!get<QLineEdit>("historySearchText")->isEnabled()) return;
            check(results->count() == 1 && results->item(0)->data(Qt::UserRole) == "primary" &&
                  results->item(0)->text().contains(QStringLiteral("新增标签筛选")), "native search omitted snippet");
            results->setCurrentRow(0);
            press("openHistoryButton");
            phase_ = Located;
            break;
        }
        case Located:
            if (window_->findChild<QDialog*>("projectHistoryDialog")) return;
            check(get<QTextBrowser>("messageHistory")->textCursor().selectedText() == QStringLiteral("标签筛选"),
                  "search did not select the precise match in the selected session");
            check(tree->currentItem() == row("primary") && input->toPlainText() == draft_,
                  "search lost the selected thread or draft");
            context(project(QStringLiteral("春禾手记")));
            menuAction("searchHistoryAction");
            get<QComboBox>("historySearchScope")->setCurrentIndex(1);
            get<QLineEdit>("historySearchText")->setText(QStringLiteral("请检查权限"));
            press("historySearchButton");
            phase_ = MarkdownResults;
            break;
        case MarkdownResults:
            if (!get<QLineEdit>("historySearchText")->isEnabled()) return;
            check(get<QListWidget>("historyResults")->count() == 1, "missing normalized search result");
            get<QListWidget>("historyResults")->setCurrentRow(0);
            press("openHistoryButton");
            phase_ = MarkdownLocation;
            break;
        case MarkdownLocation: {
            if (window_->findChild<QDialog*>("projectHistoryDialog")) return;
            auto* snippet = get<QPlainTextEdit>("searchHitSnippet");
            check(snippet->textCursor().selectedText() == QStringLiteral("请检查权限") &&
                  get<QPlainTextEdit>("searchHitMessage")->toPlainText().count(QStringLiteral("请**检查**权限")) == 2 &&
                  tree->currentItem() == row("primary") && input->toPlainText() == draft_,
                  "native UTF-16 match lost, guessed, or substituted for original Markdown");
            check(get<QDialog>("searchHitDialog")->grab().save(root_.filePath("search-hit.png")),
                  "search hit screenshot failed");
            press("closeSearchHit");
            phase_ = Archived;
            break;
        }
        case Archived:
            if (window_->findChild<QDialog*>("searchHitDialog")) return;
            context(project(QStringLiteral("春禾手记")));
            menuAction("archivedThreadsAction");
            phase_ = ArchivesReady;
            break;
        case ArchivesReady:
            if (!get<QLabel>("historyStatus")->text().contains(QStringLiteral("没有已归档"))) return;
            check(!get<QPushButton>("openHistoryButton")->isEnabled(),"empty archive offered restore");
            press("closeHistoryButton");
            phase_ = Fork;
            break;
        case Fork:
            if (!remove->isEnabled()) return;
            context(row("primary"));
            menuAction("forkThreadAction");
            phase_ = ForkConfirm;
            break;
        case ForkConfirm:
            click(get<QMessageBox>("forkThreadDialog")->button(QMessageBox::Yes));
            phase_ = ForkReady;
            break;
        case ForkReady:
            if (!row("planning-fork") || !remove->isEnabled()) return;
            check(row("primary") && row("planning-fork")->parent() == row("primary")->parent() &&
                  tree->currentItem() == row("primary") && input->toPlainText() == draft_,
                  "native fork became a child or replaced the source thread");
            capture("fork");
            check(permission->isEnabled() && permission->currentData() == "workspace-write", "unexpected access before change");
            permission->setCurrentIndex(permission->findData("danger-full-access"));
            phase_ = ConfirmAccess;
            break;
        case ConfirmAccess: {
            auto* box = get<QMessageBox>("confirmFullAccess");
            check(box->defaultButton() == box->button(QMessageBox::Cancel) &&
                  permission->currentData() == "workspace-write" && !root_.exists("access-pending"),
                  "full access applied before confirmation");
            click(box->button(QMessageBox::Yes));
            phase_ = ChangingAccess;
            break;
        }
        case ChangingAccess:
            if (!root_.exists("access-pending")) return;
            check(!permission->isEnabled() && permission->currentIndex() < 0 &&
                  permission->placeholderText().contains(QStringLiteral("核对")) && !send->isEnabled(),
                  "settings update showed unconfirmed access");
            check(!tree->isEnabled() && !create->isEnabled() && !remove->isEnabled() &&
                  !get<QPushButton>("newProjectButton")->isEnabled() && get<QPushButton>("reconnectButton")->isEnabled(),
                  "permission confirmation allowed navigation or blocked reconnect");
            tree->setCurrentItem(row("planning-fork"));
            tree->setCurrentItem(project("spare"));
            check(tree->currentItem() == row("primary"), "pending permission change lost its thread");
            releaseReply("access");
            phase_ = AccessGranted;
            break;
        case AccessGranted: {
            if (!permission->isEnabled()) return;
            check(!get<QLabel>("sessionReviewer")->isVisible() &&
                  tree->isEnabled() && get<QPushButton>("newProjectButton")->isEnabled() &&
                  permission->currentData() == "danger-full-access" && input->toPlainText() == draft_,
                  "confirmed full access not shown on the original thread");
            auto* models = get<QComboBox>("sessionModelProfile");
            const int other = models->findText("fixture-other",Qt::MatchContains);
            check(models->isEnabled() && other >= 0, "second service unavailable in composer");
            models->setCurrentIndex(other);
            phase_ = ChooseOther;
            break;
        }
        case ChooseOther: {
            auto* models = get<QComboBox>("newThreadModel");
            check(models->currentText().contains("fixture-other"), "composer selection not carried to new thread");
            check(get<QComboBox>("sessionModelProfile")->currentText().contains("fixture-model") &&
                  input->toPlainText() == draft_, "choosing a new service mutated existing thread");
            if (!get<QPushButton>("createThreadButton")->isEnabled()) return;
            press("createThreadButton");
            phase_ = Other;
            break;
        }
        case Other:
            if (!row("other") || tree->currentItem() != row("other") || !permission->isEnabled()) return;
            check(row("primary") && input->toPlainText().isEmpty() &&
                  permission->currentData() == "workspace-write" &&
                  get<QComboBox>("sessionModelProfile")->currentText().contains("fixture-other"),
                  "new thread inherited access or did not bind the chosen service");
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
            if (window_->findChild<QDialog*>("modelSettingsDialog")) return;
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
                check(!remove->isEnabled(), "unverified agents allowed removal");
                releaseReply("branch");
            }
            if (!text.contains(QStringLiteral("第二会话的历史记录"))) return;
            if (!row("worker") || row("worker")->text(0) != QStringLiteral("复核发布说明")) return;
            check(row("primary") && row("inspector") && row("worker")->parent() == row("primary") &&
                  row("inspector")->parent() == row("worker") && row("primary")->childCount() == 1 &&
                  row("worker")->childCount() == 1 && project(QStringLiteral("春禾手记")) &&
                  project(QStringLiteral("春禾手记"))->childCount() == 3 && row("planning-fork") &&
                  row("planning-fork")->parent() == row("primary")->parent() &&
                  tree->currentItem() == row("other"), "paged descendant refresh lost hierarchy or selection");
            check(!send->isEnabled() && get<QComboBox>("sessionModelProfile")->currentIndex() < 0 &&
                  !permission->isEnabled() && permission->currentIndex() < 0 && !mcp->toolTip().contains("rea_inspect"),
                  "missing service showed a live binding or retained the previous MCP tool list");
            select("primary");
            phase_ = RestoringAccess;
            break;
        case ResumeAway:
            if (tree->currentItem() != row("other") || !text.contains(QStringLiteral("第二会话的历史记录"))) return;
            check(!send->isEnabled() && !permission->isEnabled() && !mcp->toolTip().contains("rea_inspect") &&
                  input->toPlainText() != draft_, "pending access or draft leaked to another thread");
            select("primary");
            phase_ = ResumeBack;
            break;
        case RestoringAccess:
        case ResumeBack:
            if (!root_.exists(phase_ == RestoringAccess ? "resume-waiting" : "resume-access-pending") ||
                tree->currentItem() != row("primary") || input->toPlainText() != draft_) return;
            check(tree->isEnabled() && !permission->isEnabled() && permission->currentIndex() < 0 &&
                  permission->placeholderText().contains(QStringLiteral("核对")) && !send->isEnabled(),
                  "thread/resume showed a default or unconfirmed permission");
            check(!mcp->toolTip().contains("rea_inspect"), "pending resume showed a stale tool list");
            if (phase_ == RestoringAccess) {
                select("other");
                phase_ = ResumeAway;
                break;
            }
            releaseReply("resume-access");
            phase_ = AccessRestored;
            break;
        case AccessRestored:
            if (!permission->isEnabled() || !mcp->text().contains(QStringLiteral("已就绪"))) return;
            check(plan->isChecked() && permission->currentData() == "danger-full-access" && send->isEnabled() &&
                  tree->currentItem() == row("primary") && input->toPlainText() == draft_,
                  "native full access lost after reconnect");
            check(mcp->toolTip().contains("rea_inspect"), "reconnected thread did not reload the native MCP catalog");
            permission->setCurrentIndex(permission->findData("workspace-write"));
            phase_ = RevokeAccess;
            break;
        case RevokeAccess:
            if (!permission->isEnabled()) return;
            check(permission->currentData() == "workspace-write", "revoked access stayed active");
            select("other");
            phase_ = ReturnOther;
            break;
        case ReturnOther:
            if (!text.contains(QStringLiteral("第二会话的历史记录")) || !erase->isEnabled()) return;
            check(tree->currentItem() == row("other") && !permission->isEnabled() &&
                  permission->currentIndex() < 0 && !send->isEnabled(), "access crossed threads");
            check(get<QAction>("archiveThreadAction")->isEnabled() &&
                  !get<QAction>("forkThreadAction")->isEnabled() && !get<QAction>("compactThreadAction")->isEnabled(),
                  "deleted service retained fork or compact privileges, or lost independent archive access");
            projectAction("newThreadAction");
            phase_ = Replace;
            break;
        case Replace:
            check(get<QComboBox>("newThreadModel")->currentText().contains("fixture-model"),
                  "deleted service blocked new thread");
            if (!get<QPushButton>("createThreadButton")->isEnabled()) return;
            press("createThreadButton");
            phase_ = Replaced;
            break;
        case Replaced:
            if (!row("replacement") || tree->currentItem() != row("replacement")) return;
            check(row("other") && row("primary") && text.isEmpty() &&
                  get<QComboBox>("sessionModelProfile")->currentText().contains("fixture-model"),
                  "replacement reused the old thread");
            check(row("replacement")->text(0) == QStringLiteral("新会话"), "raw thread id shown as title");
            context(row("replacement"));
            menuAction("renameThreadAction");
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
            context(row("replacement"));
            menuAction("deleteThreadAction");
            phase_ = CancelRemoval;
            break;
        case CancelRemoval:
            check(get<QMessageBox>("deleteThreadDialog")->text().contains(QStringLiteral("版本复核")), "wrong deletion target");
            cancel("deleteThreadDialog");
            phase_ = RemoveThread;
            break;
        case RemoveThread:
            check(row("replacement") && !root_.exists("deleted"), "cancel deleted the thread");
            context(row("replacement"));
            menuAction("deleteThreadAction");
            phase_ = ConfirmRemoval;
            break;
        case ConfirmRemoval:
            click(get<QMessageBox>("deleteThreadDialog")->button(QMessageBox::Yes));
            phase_ = Removed;
            break;
        case Removed:
            if (row("replacement")) return;
            check(row("primary") && row("other") && root_.exists("deleted"), "wrong native thread deleted");
            if (!remove->isEnabled()) return;
            projectAction("removeProjectAction");
            phase_ = CancelProject;
            break;
        case CancelProject:
            check(get<QMessageBox>("removeProjectDialog")->text().contains(QStringLiteral("春禾手记")), "wrong project");
            cancel("removeProjectDialog");
            phase_ = RemoveProject;
            break;
        case RemoveProject:
            check(tree->topLevelItemCount() == 2 && row("other"), "cancel removed project");
            projectAction("removeProjectAction");
            phase_ = ConfirmProject;
            break;
        case ConfirmProject:
            click(get<QMessageBox>("removeProjectDialog")->button(QMessageBox::Yes));
            phase_ = SpareOnly;
            break;
        case SpareOnly:
            if (tree->topLevelItemCount() != 1 || !remove->isEnabled()) return;
            check(tree->topLevelItem(0)->text(0) == "spare" && !row("other"), "wrong remaining project");
            press("sessionToolsButton");
            phase_ = HoldHooks;
            break;
        case HoldHooks: {
            if (!root_.exists("hooks-rename-pending")) return;
            check(!get<QPushButton>("refreshHooks")->isEnabled(), "project hooks must be pending");
            tree->setFocus();
            QKeyEvent key(QEvent::KeyPress,Qt::Key_F10,Qt::ShiftModifier);
            QApplication::sendEvent(tree,&key);
            menuAction("renameProjectAction");
            phase_ = RenameSpare;
            break;
        }
        case RenameSpare: {
            auto* dialog = get<QInputDialog>("renameProjectDialog");
            check(dialog->textValue() == "spare", "keyboard menu targeted the wrong project");
            dialog->setTextValue(QStringLiteral("备用项目"));
            dialog->accept();
            const auto* tools = window_->findChild<QDialog*>("sessionToolsDialog");
            check((!tools || !tools->isVisible()) && !get<QPushButton>("sessionToolsButton")->isEnabled(),
                  "project rename left stale tools open");
            releaseReply("hooks-rename");
            phase_ = SpareRenamed;
            break;
        }
        case SpareRenamed:
            if (!project(QStringLiteral("备用项目")) || !remove->isEnabled()) return;
            press("sessionToolsButton");
            phase_ = ReopenedHooks;
            break;
        case ReopenedHooks:
            if (!root_.exists("hooks-reopened") || !get<QPushButton>("refreshHooks")->isEnabled()) return;
            check(get<QLabel>("hooksStatus")->text().contains(QStringLiteral("当前项目")) &&
                  !get<QListWidget>("hookList")->count(), "hooks did not recover after project rename");
            press("closeSessionTools");
            check(root_.rename("spare","retired-spare"),"could not detach isolated fixture directory");
            press("refreshThreadsButton");
            phase_ = MissingRoot;
            break;
        case MissingRoot:
            if (!remove->isEnabled() || !get<QLabel>("sessionStatus")->text().contains(QStringLiteral("目录不可用"))) return;
            check(!create->isEnabled() && !get<QAction>("renameProjectAction")->isEnabled() &&
                  !get<QAction>("searchHistoryAction")->isEnabled() && !get<QAction>("archivedThreadsAction")->isEnabled() &&
                  !get<QPushButton>("reaAnalysisButton")->isEnabled() && !send->isEnabled() && !permission->isEnabled(),
                  "unavailable project enabled actions other than removal");
            projectAction("removeProjectAction");
            phase_ = DeleteSpare;
            break;
        case DeleteSpare:
            check(get<QMessageBox>("removeProjectDialog")->text().contains(QStringLiteral("备用项目")), "wrong final project");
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
