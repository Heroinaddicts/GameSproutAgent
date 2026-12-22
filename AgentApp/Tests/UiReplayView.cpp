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
#include <QFontDatabase>
#include <QFontMetrics>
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
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>
#include <cstdio>
#include <stdexcept>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace {
int currentPhase = 0;
void check(bool ok, const QString& why) {
    if (!ok) throw std::runtime_error(QStringLiteral("UiReplay phase %1: %2").arg(currentPhase).arg(why).toStdString());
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
    check(widget != nullptr,"missing click target");
    const auto name = widget->objectName().isEmpty() ?
        QString::fromLatin1(widget->metaObject()->className()) + " in " +
            (widget->parent() ? widget->parent()->objectName() : QString{}) : widget->objectName();
    check(widget->isVisible() && widget->isEnabled(),QStringLiteral("control %1 unavailable, visible=%2 enabled=%3")
        .arg(name).arg(widget->isVisible()).arg(widget->isEnabled()));
    if (point.isNull()) point = widget->rect().center();
    check(widget->rect().contains(point), "offscreen click on " + name);
    for (auto type : {QEvent::MouseButtonPress, QEvent::MouseButtonRelease}) {
        QMouseEvent event(type, QPointF(point), QPointF(widget->mapToGlobal(point)), Qt::LeftButton,
                          type == QEvent::MouseButtonPress ? Qt::LeftButton : Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(widget, &event);
    }
}

class UiReplayView final : public AgentApp::IAgentView {
    enum Phase { Start, Model, Ready, Spare, CheckList, ListReady, Project, Permission, Create, Creating, Compose,
                 Receipt, Thinking, Approve, SessionChoice, ConfirmSession, Ask, Answer, Form, Submit, MissingDiff, Diff, Decline, Result,
                 Plan, Running, QueueReceipt, FirstQueued, EditAgain, SelectQueued, KeepQueued, AskAgain, ConfirmGuide,
                 Steered, RecoverQueued, RecoverMessage, ProtectDraft, ReviewAgain, Restore, Dequeued, Stop, Interrupted,
                 Child, Inspect, InspectWide, InspectNarrow, OpenNarrow, Parent, Returning, Older, Narrow,
                 Search, SearchResults, Archived, ArchivesReady, Fork, ForkConfirm, ForkReady, ChooseOther,
                 Other, RemoveService, Reconnect, Confirm, Restored, Replace, Replaced, Rename, Renamed,
                 CancelRemoval, RemoveThread, ConfirmRemoval, Removed, CancelProject, RemoveProject,
                 ConfirmProject, SpareOnly, RenameSpare, SpareRenamed, DeleteSpare, Empty, Finished } phase_ = Start;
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
        check(item != nullptr,"no item for navigation menu");
        auto* tree = get<QTreeWidget>("sessionTree");
        tree->scrollToItem(item);
        const auto pos = tree->visualItemRect(item).center();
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
        installOffscreenFont();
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
        auto* sidebar = get<QWidget>("agentSidebar");
        auto* thinking = get<QTextBrowser>("agentThinking");
        const auto summary = thinking->toPlainText();
        switch (phase_) {
        case Start:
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
            check(!get<QDialog>("modelSettingsDialog")->isVisible(), "model settings rejected");
            phase_ = Ready;
            break;
        }
        case Ready:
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
            if (!create->isEnabled() || skill->count() < 2) return;
            check(tree->topLevelItemCount() == 2 && project(QStringLiteral("春禾手记")) == tree->currentItem(),
                  "project not selected");
            check(permission->currentData() == "workspace-write", "unexpected initial permission");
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
            tree->setCurrentItem(spare);
            context(spare);
            check(tree->currentItem() == original && !QApplication::activePopupWidget(),
                  "selection or menu escaped creating project");
            releaseReply("create");
            phase_ = Compose;
            break;
        }
        case Compose:
            if (!row("primary") || input->isReadOnly() || !skill->isEnabled() || !plan->isEnabled()) return;
            check(tree->currentItem() == row("primary") && get<QPushButton>("newProjectButton")->isEnabled() &&
                  get<QComboBox>("sessionModelProfile")->currentText().contains("fixture-model") &&
                  permission->currentData() == "workspace-write", "thread binding or navigation not restored");
            check(!plan->isChecked(),"unexpected initial plan mode");
            check(skill->currentText().contains(QStringLiteral("可选")) &&
                  skill->toolTip().contains(QStringLiteral("操作说明")), "unclear skill selector");
            skill->setCurrentIndex(1);
            input->setPlainText(QStringLiteral("请帮我整理本周的更新，写一份简短的发布说明。"));
            click(send);
            phase_ = Receipt;
            break;
        case Receipt:
            if (!root_.exists("receipt-pending") || !input->toPlainText().isEmpty()) return;
            check(!send->isEnabled() && !text.contains(QStringLiteral("请帮我整理")) && skill->currentIndex() == 0,
                  "successful native receipt without userMessage did not clear the submitted draft");
            releaseReply("receipt");
            phase_ = Thinking;
            break;
        case Thinking:
            if (!root_.exists("thinking-pending") || !summary.contains(QStringLiteral("正在核对"))) return;
            check(sidebar->isVisible() && sidebar->width() >= 330 && sidebar->width() <= 360 &&
                  thinking->isVisible() && sidebar->isAncestorOf(get<QTextBrowser>("agentActivities")) &&
                  !text.contains(QStringLiteral("正在核对")) && !text.contains("not-public-fixture") &&
                  !summary.contains("not-public-fixture"), "public summary leaked or sidebar width is incorrect");
            releaseReply("thinking");
            phase_ = Approve;
            break;
        case Approve:
            if (!get<QWidget>("requestPanel")->isVisible()) return;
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
            phase_ = Ask;
            break;
        }
        case Ask:
            if (!get<QWidget>("requestPanel")->isVisible() ||
                !get<QLabel>("requestTitle")->text().contains(QStringLiteral("回答"))) return;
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
            releaseReply("diff");
            phase_ = Diff;
            break;
        }
        case Diff: {
            const auto details = get<QTextBrowser>("requestDetails")->toPlainText();
            if (!get<QPushButton>("approveButton")->isVisible()) return;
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
            if (!row("worker") || !row("inspector") || stop->isVisible() || !text.contains(QStringLiteral("本周更新"))) return;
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
        case FirstQueued: {
            if (!queue->isVisible() || queue->currentData() != "queued-native" || !steer->isEnabled()) return;
            check(queue->currentText().contains(QStringLiteral("简短摘要")) && input->toPlainText().isEmpty() &&
                  !text.contains(QStringLiteral("简短摘要")),"queue did not reflect native submission");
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
            click(steer);
            phase_ = KeepQueued;
            break;
        case KeepQueued: {
            auto* prompt = get<QMessageBox>("confirmSkillSteer");
            check(prompt->text().contains(QStringLiteral("不会新加载")) &&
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
            phase_ = Steered;
            break;
        case Steered:
            if (!text.contains(QStringLiteral("请保留原有顺序。")) || !text.contains(QStringLiteral("再按影响范围分组")) ||
                queue->count() != 1 || !send->isEnabled()) return;
            check(queue->currentData() == "queued-native" && input->toPlainText() == draft_ &&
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
            select("worker");
            phase_ = Child;
            break;
        case Child:
            if (!text.contains(QStringLiteral("子线程已核对"))) return;
            check(!text.contains("c318be1") && summary.isEmpty() && input->isReadOnly() && input->toPlainText().isEmpty() &&
                  !send->isEnabled() && !permission->isEnabled() && tree->currentItem() == row("worker"),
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
            context(root);
            check(get<QMenu>("threadMenu")->isVisible(), "thread context menu did not open");
            phase_ = Returning;
            break;
        }
        case Returning: {
            if (!earlier->isVisible() || !text.contains(QStringLiteral("变更清单"))) return;
            if (!remove->isEnabled()) return;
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
            click(earlier);
            phase_ = Older;
            break;
        }
        case Older:
            if (earlier->isVisible() || !text.contains("c318be1")) return;
            check(text.count("c318be1") == 1 && text.count(QStringLiteral("变更清单")) == 1 &&
                  !text.contains(QStringLiteral("正在核对最近三次提交")) && summary.count(QStringLiteral("最近三次提交")) == 1 &&
                  summary.indexOf(QStringLiteral("最近三次提交")) < summary.indexOf(QStringLiteral("依赖关系")) &&
                  text.count(QStringLiteral("拟定计划")) == 1 && text.contains(QStringLiteral("再按影响范围分组")) &&
                  text.indexOf("c318be1") < text.indexOf(QStringLiteral("变更清单")) && input->toPlainText() == draft_,
                  "history order, deduplication or draft failed");
            window_->resize(800,600);
            phase_ = Narrow;
            break;
        case Narrow:
            check(window_->width() <= 800 && window_->height() <= 600, "workbench minimum too large");
            capture("narrow");
            context(project(QStringLiteral("春禾手记")));
            menuAction("searchHistoryAction");
            phase_ = Search;
            break;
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
            results->setCurrentRow(0);
            press("openHistoryButton");
            phase_ = Archived;
            break;
        }
        case Archived:
            check(tree->currentItem() == row("primary") && input->toPlainText() == draft_,
                  "search lost the selected thread or draft");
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
        case ForkReady: {
            if (!row("planning-fork") || !remove->isEnabled()) return;
            check(row("primary") && row("planning-fork")->parent() == row("primary")->parent() &&
                  tree->currentItem() == row("primary") && input->toPlainText() == draft_,
                  "native fork became a child or replaced the source thread");
            capture("fork");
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
            check(!send->isEnabled() && get<QComboBox>("sessionModelProfile")->currentIndex() < 0,
                  "missing service silently rebound");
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
        case SpareOnly: {
            if (tree->topLevelItemCount() != 1 || !remove->isEnabled()) return;
            check(tree->topLevelItem(0)->text(0) == "spare" && !row("other"), "wrong remaining project");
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
            phase_ = SpareRenamed;
            break;
        }
        case SpareRenamed:
            if (!project(QStringLiteral("备用项目")) || !remove->isEnabled()) return;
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
