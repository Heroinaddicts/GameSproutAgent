#include "HierarchyUI.h"
#include "IProjectModule.h"
#include "IDispatchWorkspace.h"
#include "ISessionModule.h"
#include "ProjectToolPresentation.h"
#include "CommandPresentation.h"
#include "AgentPresentation.h"
#include "IAgentInspectorUI.h"
#include "ICollaborationUI.h"
#include "CollaborationPresentation.h"
#include "SessionDirectoryPresentation.h"

#include <QDockWidget>
#include <QDir>
#include <QFileDialog>
#include <QHash>
#include <QHeaderView>
#include <QSignalBlocker>
#include <QShortcut>

namespace {
constexpr int KindRole = Qt::UserRole + 1;
constexpr int TaskRole = Qt::UserRole + 2;
constexpr int RequestRole = Qt::UserRole + 3;
constexpr int DirectoryRole = Qt::UserRole + 4;
constexpr int ActiveTurnRole = Qt::UserRole + 5;
constexpr int RecentActionRole = Qt::UserRole + 6;
constexpr int ShownRevisionRole = Qt::UserRole + 8;
constexpr int CommandDetailRole = Qt::UserRole + 7;
qint64 requestAt(const QTreeWidgetItem* row, int column) {
    const auto number = row->data(0, RequestRole).toLongLong();
    return number || column != 2 ? number : row->data(2, RequestRole).toLongLong();
}
void ShowActivity(QTreeWidgetItem* item, const AgentConversation& state) {
    QString status;
    if (!state.error.isEmpty()) status = QStringLiteral("有错误");
    else if (state.busy) {
        status = item->data(1, Qt::UserRole).toString();
        if (status.isEmpty()) status = QStringLiteral("进行中");
    }
    item->setText(1, status.isEmpty() ? item->data(1, DirectoryRole).toString() : status);
    item->setToolTip(1, status.isEmpty() ? item->toolTip(0)
        : (state.error.isEmpty() ? status.toHtmlEscaped() : state.error.toHtmlEscaped()));
}
}

bool HierarchyUI::Initialize(AgentApp::AgentViewApi* api) {
    if (!AgentGetModule(api, projects_, ProjectModule) || !AgentGetModule(api, sessions_, SessionModule)
        || !AgentGetModule(api, tools_, ToolRunModule) || !AgentGetModule(api, approvals_, ApprovalModule)
        || !AgentGetModule(api, runs_, AgentRunModule) || !AgentGetModule(api, tasks_, AgentTaskModule)
        || !AgentGetView(api, inspector_, AgentInspectorUI) || !AgentGetModule(api, collaboration_, CollaborationModule)
        || !AgentGetView(api, collaborationUI_, CollaborationUI)) return false;
    panel_ = new QWidget;
    ui_.setupUi(panel_);
    ui_.sessionTree->header()->setStretchLastSection(false);
    ui_.sessionTree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    ui_.sessionTree->header()->setSectionResizeMode(1, QHeaderView::Fixed);
    ui_.sessionTree->header()->setSectionResizeMode(2, QHeaderView::Fixed);
    ui_.sessionTree->setColumnHidden(2, true);
    ui_.sessionTree->setIndentation(13);
    ui_.hierarchyError->hide();
    dock_ = api->AddDock("HierarchyUI", panel_, AgentApp::AgentDockArea::Left);
    if (!dock_) return false;
    assignmentDialog_ = new QDialog(panel_);
    assignment_.setupUi(assignmentDialog_);
    QObject::connect(ui_.createSessionButton, &QPushButton::clicked, panel_, [this] { EditAssignment({}); });
    QObject::connect(ui_.editSessionButton, &QPushButton::clicked, panel_, [this] {
        EditAssignment(sessions_->ActiveSessionId(displayedProject_));
    });
    QObject::connect(assignment_.cancelSessionButton, &QPushButton::clicked, assignmentDialog_, &QDialog::reject);
    QObject::connect(assignment_.saveSessionButton, &QPushButton::clicked, panel_, [this] { SaveAssignment(false); });
    QObject::connect(assignment_.addAnotherSessionButton, &QPushButton::clicked, panel_, [this] { SaveAssignment(true); });
    QObject::connect(assignment_.browseSessionDirectory, &QPushButton::clicked, panel_, [this] {
        const auto chosen = BrowseDirectory(assignment_.sessionDirectoryEdit->text());
        if (!chosen.isEmpty()) assignment_.sessionDirectoryEdit->setText(chosen);
    });
    QObject::connect(assignment_.browseAdditionalDirectory, &QPushButton::clicked, panel_, [this] {
        const auto chosen = BrowseDirectory(assignment_.additionalDirectoryEdit->text());
        if (!chosen.isEmpty()) AddDirectory(chosen);
    });
    const auto addTypedDirectory = [this] {
        AddDirectory(assignment_.additionalDirectoryEdit->text());
        assignment_.additionalDirectoryEdit->clear();
        assignment_.additionalDirectoryEdit->setFocus();
    };
    QObject::connect(assignment_.addSessionDirectoryButton, &QPushButton::clicked, panel_, addTypedDirectory);
    for (const auto key : {Qt::Key_Return, Qt::Key_Enter}) {
        auto* shortcut = new QShortcut(QKeySequence(key), assignment_.additionalDirectoryEdit);
        shortcut->setContext(Qt::WidgetShortcut);
        QObject::connect(shortcut, &QShortcut::activated, panel_, addTypedDirectory);
    }
    assignment_.addSessionDirectoryButton->setEnabled(false);
    QObject::connect(assignment_.additionalDirectoryEdit, &QLineEdit::textChanged, panel_, [this](const QString& text) {
        assignment_.addSessionDirectoryButton->setEnabled(!text.trimmed().isEmpty());
    });
    assignment_.removeSessionDirectoryButton->setEnabled(false);
    assignment_.makeDefaultDirectoryButton->setEnabled(false);
    QObject::connect(assignment_.sessionDirectoryList, &QListWidget::currentRowChanged, panel_, [this](int row) {
        assignment_.removeSessionDirectoryButton->setEnabled(row >= 0);
        assignment_.makeDefaultDirectoryButton->setEnabled(row >= 0);
    });
    QObject::connect(assignment_.removeSessionDirectoryButton, &QPushButton::clicked, panel_, [this] {
        auto* list = assignment_.sessionDirectoryList;
        delete list->takeItem(list->currentRow());
    });
    QObject::connect(assignment_.makeDefaultDirectoryButton, &QPushButton::clicked, panel_, [this] {
        auto* list = assignment_.sessionDirectoryList;
        const auto previous = RelativeDirectory(assignment_.sessionDirectoryEdit->text());
        auto* promoted = list->takeItem(list->currentRow());
        if (!promoted) return;
        assignment_.sessionDirectoryEdit->setText(promoted->text());
        delete promoted;
        if (!previous.isEmpty()) {
            list->insertItem(0, previous);
            list->setCurrentRow(0);
        }
    });
    QObject::connect(ui_.openCollaboration, &QPushButton::clicked, panel_, [this] { collaborationUI_->Show(); });
    QObject::connect(ui_.sessionTree, &QTreeWidget::currentItemChanged, panel_, [this](QTreeWidgetItem* item) {
        if (!item || !item->parent()) return;
        const QString sessionId = item->data(0, Qt::UserRole).toString();
        const auto request = requestAt(item, ui_.sessionTree->currentColumn());
        const bool agent = item->data(0, KindRole).isValid();
        const auto taskId = item->data(0, TaskRole).toString();
        QString error;
        if (!sessions_->SelectSession(displayedProject_, sessionId, error)) RefreshTree();
        else if (request) collaborationUI_->Inspect(sessionId, request);
        else if (agent) inspector_->Inspect(sessionId, taskId);
        else {
            if (auto* session = sessionRows_.value(sessionId)) session->setExpanded(true);
            inspector_->Inspect(sessionId, {}, false);
        }
        SetError(error);
    });
    QObject::connect(ui_.sessionTree, &QTreeWidget::itemClicked, panel_, [this](QTreeWidgetItem* item, int column) {
        if (!item) return;
        const auto request = requestAt(item, column);
        if (request) collaborationUI_->Inspect(item->data(0, Qt::UserRole).toString(), request);
        else if (item->data(0, KindRole).isValid())
            inspector_->Inspect(item->data(0, Qt::UserRole).toString(), item->data(0, TaskRole).toString());
    });
    return true;
}

bool HierarchyUI::Launch(AgentApp::AgentViewApi*) {
    toolSubscription_ = tools_->Subscribe([this](const QString& id) { ActivityChanged(id); });
    approvalSubscription_ = approvals_->Subscribe([this](const QString& id) { ActivityChanged(id); });
    taskSubscription_ = tasks_->Subscribe([this](const QString& id) { ActivityChanged(id); });
    runSubscription_ = runs_->Subscribe([this](const QString& id) { ActivityChanged(id); });
    collaborationSubscription_ = collaboration_->Subscribe([this](const QString& projectId, qint64) {
        if (projectId == displayedProject_) RefreshCollaborations();
    });
    projectSubscription_ = projects_->Subscribe([this] { RefreshTree(); });
    sessionSubscription_ = sessions_->Subscribe([this](const QString& id) {
        if (id.isEmpty()) RefreshTree();
        else RefreshActivity(id);
    });
    RefreshTree();
    return projectSubscription_ && sessionSubscription_ && toolSubscription_ && approvalSubscription_ && runSubscription_ && taskSubscription_ && collaborationSubscription_;
}

void HierarchyUI::RefreshTree() {
    QSignalBlocker guard(ui_.sessionTree);
    const auto projectId = projects_->ActiveProjectId();
    if (displayedProject_ != projectId) {
        assignmentDialog_->reject();
        sessionRows_.clear();
        workBySession_.clear();
        ui_.sessionTree->clear();
        projectPath_.clear();
        SetError({});
        displayedProject_ = projectId;
    }
    const auto list = sessions_->Sessions(projectId);
    const auto active = sessions_->ActiveSessionId(projectId);
    ui_.createSessionButton->setEnabled(!list.isEmpty());
    ui_.editSessionButton->setEnabled(false);
    ui_.openCollaboration->setEnabled(!active.isEmpty());
    if (projectId.isEmpty()) ui_.sessionTree->setColumnHidden(2, true);
    if (projectId.isEmpty()) return;
    auto* root = ui_.sessionTree->topLevelItem(0);
    if (!root) {
        for (const auto& project : projects_->Projects()) {
            if (project.id != projectId) continue;
            projectPath_ = project.path;
            root = new QTreeWidgetItem(ui_.sessionTree, {project.name});
            root->setToolTip(0, project.path);
            root->setFlags(root->flags() & ~Qt::ItemIsSelectable);
            root->setExpanded(true);
            break;
        }
    }
    if (!root) return;
    for (const auto& session : list) {
        const bool projectMain = session.parentSessionId.isEmpty();
        auto* parent = projectMain ? root : sessionRows_.value(session.parentSessionId);
        if (!parent) continue;
        auto* item = sessionRows_.value(session.id);
        if (!item) {
            item = new QTreeWidgetItem(parent);
            sessionRows_.insert(session.id, item);
            parent->setExpanded(true);
            item->setExpanded(projectMain);
            auto font = item->font(0);
            font.setBold(projectMain);
            item->setFont(0, font);
        }
        item->setText(0, session.name);
        item->setData(0, Qt::UserRole, session.id);
        item->setData(1, DirectoryRole, SessionDirectoryPresentation::summary(session));
        const auto tooltip = QStringLiteral("%1\n职责：%2\n%3")
            .arg(session.name, session.responsibility, SessionDirectoryPresentation::details(session, projectPath_));
        item->setToolTip(0, tooltip.toHtmlEscaped().replace('\n', QStringLiteral("<br>")));
        const auto conversation = sessions_->Conversation(session.id);
        workBySession_.insert(session.id, sessions_->CollaborationWork(session.id));
        RefreshToolActivity(item, session.id, conversation);
        ShowActivity(item, conversation);
        RefreshAgents(item, session.id);
        if (session.id == active) {
            ui_.editSessionButton->setEnabled(!projectMain && !conversation.busy);
            const auto* selected = ui_.sessionTree->currentItem();
            if (!selected || selected->data(0, Qt::UserRole).toString() != active) {
                ui_.sessionTree->setCurrentItem(item);
                item->setExpanded(true);
            }
        }
    }
    RefreshCollaborations();
}

void HierarchyUI::RefreshCollaborations() {
    QSignalBlocker guard(ui_.sessionTree);
    auto* root = ui_.sessionTree->topLevelItem(0);
    if (!root) return;
    QHash<QString,QString> names;
    for (const auto& session : sessions_->Sessions(displayedProject_)) names.insert(session.id, session.name);
    bool any = false;
    for (auto it = sessionRows_.cbegin(); it != sessionRows_.cend(); ++it) {
        auto* session = it.value();
        const auto& id = it.key();
        const auto records = collaboration_->Requests(displayedProject_, id);
        any |= !records.isEmpty();
        QStringList lines;
        QString summary;
        qint64 primary = 0;
        int best = -1;
        for (int j = 0; j < records.size(); ++j) {
            const auto& r = records[j];
            const bool unread = CollaborationPresentation::unread(r,id);
            const bool outgoing = r.requesterId == id;
            const auto label = QStringLiteral("%1 #%2 %3 %4").arg(CollaborationPresentation::direction(r,id)).arg(r.number)
                .arg(outgoing ? QStringLiteral("→") : QStringLiteral("←"), names.value(outgoing ? r.responderId : r.requesterId));
            const auto& owner = r.status == "delivered" ? r.requesterId : r.responderId;
            const auto state = CollaborationPresentation::requestState(r, workBySession_.value(owner));
            // Keep the main Agent first, followed by requests and any subordinate sessions.
            auto* node = session->child(j + 1);
            if (!node || !node->data(0, RequestRole).isValid()) {
                node = new QTreeWidgetItem;
                session->insertChild(j + 1, node);
            }
            node->setText(0, label + " · " + r.title);
            node->setText(1, state);
            const auto* workspaces = dynamic_cast<const IDispatchWorkspace*>(collaboration_);
            if (workspaces) {
                const bool direct = workspaces->UsesProjectDirectory(displayedProject_,r.number);
                node->setText(2,direct ? QStringLiteral("真实项目") : QStringLiteral("隔离副本"));
                node->setToolTip(2,direct ? QDir::toNativeSeparators(projectPath_) : QStringLiteral("此工单使用独立工作区"));
            }
            if (!outgoing && (r.status=="accepted" || r.status=="returned")
                && node->data(0,ShownRevisionRole).toInt()!=r.revision) {
                session->setExpanded(true);
                node->setData(0,ShownRevisionRole,r.revision);
            }
            node->setToolTip(0, (label + " · " + r.title).toHtmlEscaped());
            node->setToolTip(1, state.toHtmlEscaped());
            node->setData(0, KindRole, "collaboration");
            node->setData(0, Qt::UserRole, id);
            node->setData(0, RequestRole, r.number);
            auto font = node->font(0);
            font.setBold(unread);
            node->setFont(0, font);
            lines << (label + " · " + state + " · " + r.title).toHtmlEscaped();
            const int priority = (r.status == "signed" || r.status == "withdrawn" ? 0 : 2) + (unread ? 1 : 0);
            if (priority > best || (priority == best && r.number > primary)) {
                best = priority;
                primary = r.number;
                summary = QStringLiteral("#%1 %2 %3\n%4 · %5").arg(r.number)
                    .arg(outgoing ? QStringLiteral("→") : QStringLiteral("←"), names.value(outgoing ? r.responderId : r.requesterId),
                         CollaborationPresentation::direction(r,id), state);
            }
        }
        while (auto* obsolete = session->child(records.size() + 1)) {
            if (!obsolete->data(0, RequestRole).isValid()) break;
            delete obsolete;
        }
        if (records.size() > 1) summary += QStringLiteral(" +%1").arg(records.size() - 1);
        session->setText(2, summary);
        session->setToolTip(2, lines.join("<br>"));
        session->setData(2, RequestRole, primary);
    }
    ui_.sessionTree->setColumnHidden(2, !any);
    ui_.sessionTree->UpdateColumns();
}

void HierarchyUI::RefreshAgents(QTreeWidgetItem* item, const QString& id) {
    auto* main = item->child(0);
    if (!main) {
        main = new QTreeWidgetItem(item, {QStringLiteral("主 Agent")});
        main->setData(0, Qt::UserRole, id);
        main->setData(0, KindRole, "main");
        main->setExpanded(true);
    }
    const auto chat = sessions_->Conversation(id);
    const auto runs = runs_->Records(id);
    const auto tasks = tasks_->Records(id);
    const auto mainState = AgentPresentation::mainState(chat, tasks, runs);
    const auto work = workBySession_.value(id);
    QString scheduled, detail, blocked, dependency;
    int queued = 0;
    for (const auto& w : work) {
        if (w.phase == "queued") {
            ++queued;
        } else if (w.phase == "starting" || (w.phase == "running" && chat.busy && w.turnId == chat.lastTurnId)) {
            scheduled = QStringLiteral("%1 #%2").arg(CollaborationPresentation::workLabel(w)).arg(w.number);
            detail = w.detail;
        } else if (w.phase == "blocked" && blocked.isEmpty()) {
            blocked = QStringLiteral("%1 #%2").arg(CollaborationPresentation::workLabel(w)).arg(w.number);
            if (scheduled.isEmpty()) detail = w.detail;
        } else if (w.phase == "waiting" && dependency.isEmpty()) {
            dependency = QStringLiteral("#%1 · %2").arg(w.number).arg(w.detail);
        }
    }
    const auto goal = !chat.waitingGoal.isEmpty() ? chat.waitingGoal
                    : scheduled.isEmpty() ? AgentPresentation::currentGoal(chat).left(200).simplified()
                                          : (scheduled + " " + detail).trimmed();
    main->setText(0, (chat.busy || !scheduled.isEmpty()) && !goal.isEmpty() ? QStringLiteral("主 Agent · ") + goal.left(50) : QStringLiteral("主 Agent"));
    main->setText(1, mainState);
    main->setToolTip(0, (goal.isEmpty() ? mainState : goal).toHtmlEscaped());
    main->setToolTip(1, main->toolTip(0));
    int active = 0, waitingChildren = 0;
    for (int i = 0; i < tasks.size(); ++i) {
        const auto& task = tasks[i];
        const auto run = AgentPresentation::taskRun(runs, task.id);
        // Preserve the selected task if two ledger records share a creation timestamp.
        auto* child = main->child(i);
        if (!child || child->data(0, TaskRole).toString() != task.id) {
            child = new QTreeWidgetItem;
            main->insertChild(i, child);
        }
        child->setData(0, Qt::UserRole, id);
        child->setData(0, KindRole, "child");
        child->setData(0, TaskRole, task.id);
        child->setText(0, task.spec.title);
        const QString state = AgentPresentation::state(run.status);
        const bool working = AgentPresentation::active(run.status);
        if (run.status == "queued") ++waitingChildren;
        else if (working) ++active;
        child->setText(1, working && !run.activity.isEmpty() ? run.activity : state);
        child->setToolTip(0, (task.spec.goal + "\n" + state).toHtmlEscaped());
        child->setToolTip(1, (state + "\n" + run.activity).toHtmlEscaped());
    }
    while (main->childCount() > tasks.size()) delete main->takeChild(main->childCount() - 1);
    if ((active || waitingChildren) && item->data(1, Qt::UserRole).toString().isEmpty()) {
        QStringList counts;
        if (active) counts << QStringLiteral("%1 个子任务已启动").arg(active);
        if (waitingChildren) counts << QStringLiteral("%1 个子任务排队").arg(waitingChildren);
        item->setText(1, counts.join(" · "));
    }
    // For a main-only turn preserve the actual read / command operation from the session row.
    if (!active && mainState == QStringLiteral("处理本轮请求") && !item->data(1, Qt::UserRole).toString().isEmpty())
        main->setText(1, item->data(1, Qt::UserRole).toString());
    const auto tool = item->data(1, Qt::UserRole).toString();
    const auto recent = item->data(1, RecentActionRole).toString();
    QString activity;
    if (!scheduled.isEmpty()) {
        activity = tool.isEmpty() ? scheduled : tool;
        if (tool.isEmpty() && !active) main->setText(1, scheduled);
    } else if (chat.busy) {
        activity = tool.isEmpty() ? mainState : tool;
    } else if (!blocked.isEmpty()) {
        activity = blocked;
        main->setText(1, blocked);
    } else if (!dependency.isEmpty()) {
        activity = dependency;
        main->setText(1, activity);
    }
    if (chat.busy && tool.isEmpty() && !recent.isEmpty()) {
        activity += "\n" + recent;
        main->setText(1, main->text(1) + "\n" + recent);
    }
    if (queued) {
        if (!activity.isEmpty()) activity += "\n";
        activity += QStringLiteral("%1 单排队").arg(queued);
        if (!chat.busy && scheduled.isEmpty() && blocked.isEmpty()) main->setText(1, activity);
    }
    const auto fullCommand = item->data(1, CommandDetailRole).toString();
    const auto wait = AgentPresentation::executionWait(chat.executionPhase);
    if (!wait.isEmpty()) {
        activity = wait;
        main->setText(1, wait);
    }
    if ((!wait.isEmpty() || !work.isEmpty() || !recent.isEmpty() || !fullCommand.isEmpty()) && !activity.isEmpty()) {
        item->setText(1, activity);
        QStringList tooltip{activity, scheduled, detail, chat.error, fullCommand};
        tooltip.removeAll(QString{});
        tooltip.removeDuplicates();
        item->setToolTip(1, "<qt>" + tooltip.join('\n').toHtmlEscaped().replace('\n', "<br>") + "</qt>");
        main->setToolTip(1, item->toolTip(1));
    }
}

void HierarchyUI::RefreshToolActivity(QTreeWidgetItem* item, const QString& id, const AgentConversation& chat) {
    const auto turnId = chat.busy && chat.canInterrupt ? chat.lastTurnId : QString{};
    item->setData(1, ActiveTurnRole, turnId);
    item->setData(1, Qt::UserRole, QString{});
    item->setData(1, RecentActionRole, QString{});
    item->setData(1, CommandDetailRole, QString{});
    if (turnId.isEmpty()) return;
    QString threadId;
    for (const auto& session : sessions_->Sessions(displayedProject_))
        if (session.id == id) { threadId = session.threadId; break; }
    if (threadId.isEmpty()) return;
    auto commands = approvals_->Records(id);
    commands.removeIf([&](const ProjectCommandRecord& r) { return r.turnId != turnId || r.threadId != threadId; });
    if (const auto* active = CommandPresentation::activeRecord(commands)) {
        const auto name = active->native ? CommandPresentation::treeCommand(*active).left(70)
                                         : QFileInfo(active->command.value(0)).fileName();
        item->setData(1, Qt::UserRole, CommandPresentation::status(*active) + " · " + name);
        item->setData(1, CommandDetailRole, CommandPresentation::commandText(*active));
        return;
    }
    const auto records = tools_->Records(id);
    QString action;
    for (auto it = records.crbegin(); it != records.crend(); ++it) {
        if (it->status == "running" && it->call.turnId == turnId && it->call.threadId == threadId) {
            action = QStringLiteral("正在%1").arg(ProjectToolPresentation::action(it->call));
            break;
        }
    }
    item->setData(1, Qt::UserRole, action);
    if (!action.isEmpty()) return;
    // An instantaneous file read remains visible while the model processes its result.
    QString last, fullCommand;
    qint64 latest = -1;
    for (const auto& record : commands) {
        if (record.startedMs < latest || record.command.isEmpty()) continue;
        latest = record.startedMs;
        last = CommandPresentation::status(record) + " · " + CommandPresentation::treeCommand(record).left(120);
        fullCommand = CommandPresentation::commandText(record);
    }
    for (const auto& record : records) {
        if (record.call.turnId != turnId || record.call.threadId != threadId || record.startedMs < latest) continue;
        latest = record.startedMs;
        last = ProjectToolPresentation::status(record.status) + " · " + ProjectToolPresentation::action(record.call);
        fullCommand.clear();
    }
    item->setData(1, CommandDetailRole, fullCommand);
    if (!last.isEmpty()) item->setData(1, RecentActionRole, QStringLiteral("上步：") + last);
}

void HierarchyUI::ActivityChanged(const QString& id) {
    auto* item = sessionRows_.value(id);
    if (!item) return;
    RefreshToolActivity(item, id, sessions_->Conversation(id));
    RefreshActivity(id);
}

void HierarchyUI::RefreshActivity(const QString& id) {
    auto* item = sessionRows_.value(id);
    if (!item) return;
    const auto conversation = sessions_->Conversation(id);
    const auto turnId = conversation.busy && conversation.canInterrupt ? conversation.lastTurnId : QString{};
    if (item->data(1, ActiveTurnRole).toString() != turnId) RefreshToolActivity(item, id, conversation);
    const auto work = sessions_->CollaborationWork(id);
    if (workBySession_.value(id) != work) {
        workBySession_.insert(id, work);
        RefreshCollaborations();
    }
    ShowActivity(item, conversation);
    RefreshAgents(item, id);
    if (sessions_->ActiveSessionId(displayedProject_) == id)
        ui_.editSessionButton->setEnabled(item->parent()->data(0, Qt::UserRole).isValid() && !conversation.busy);
}

void HierarchyUI::EditAssignment(const QString& sessionId) {
    if (displayedProject_.isEmpty() || projectPath_.isEmpty()) return;
    AgentSession selected;
    if (!sessionId.isEmpty()) {
        for (const auto& session : sessions_->Sessions(displayedProject_))
            if (session.id == sessionId) { selected = session; break; }
        if (selected.parentSessionId.isEmpty()) return;
    }
    assignmentId_ = sessionId;
    assignment_.assignmentError->hide();
    assignment_.assignmentProject->setText(QDir::toNativeSeparators(projectPath_));
    assignment_.sessionNameEdit->setText(selected.name);
    assignment_.sessionResponsibilityEdit->setText(selected.responsibility);
    assignment_.sessionDirectoryEdit->setText(sessionId.isEmpty() ? QString{} : selected.relativeDirectory);
    assignment_.additionalDirectoryEdit->clear();
    assignment_.sessionDirectoryList->clear();
    assignment_.sessionDirectoryList->addItems(selected.relativeDirectories.mid(1));
    assignmentDialog_->setWindowTitle(sessionId.isEmpty() ? QStringLiteral("添加子会话") : QStringLiteral("编辑子会话分工"));
    assignment_.addAnotherSessionButton->setVisible(sessionId.isEmpty());
    if (!assignmentDialog_->isVisible()) assignmentDialog_->open();
    assignment_.sessionNameEdit->setFocus();
}

QString HierarchyUI::RelativeDirectory(const QString& directory) const {
    const auto path = QDir::fromNativeSeparators(directory.trimmed());
    return QDir::isAbsolutePath(path) ? QDir(projectPath_).relativeFilePath(path) : path;
}

QString HierarchyUI::BrowseDirectory(const QString& initial) const {
    const QDir root(projectPath_);
    const auto candidate = root.filePath(initial.trimmed());
    const auto chosen = QFileDialog::getExistingDirectory(assignmentDialog_, QStringLiteral("选择负责的项目目录"),
        QDir(candidate).exists() ? candidate : root.path());
    return RelativeDirectory(chosen);
}

void HierarchyUI::AddDirectory(const QString& directory) {
    const auto path = RelativeDirectory(directory);
    if (path.isEmpty()) return;
    auto* list = assignment_.sessionDirectoryList;
    const auto primary = RelativeDirectory(assignment_.sessionDirectoryEdit->text());
    if (primary.isEmpty()) {
        assignment_.sessionDirectoryEdit->setText(path);
        return;
    }
    const QDir root(projectPath_);
    const QDir added(root.filePath(path));
    if (QDir(root.filePath(primary)) == added) return;
    for (int row = 0; row < list->count(); ++row) {
        if (QDir(root.filePath(list->item(row)->text())) == added) {
            list->setCurrentRow(row);
            return;
        }
    }
    list->addItem(path);
    list->setCurrentRow(list->count() - 1);
}

void HierarchyUI::SaveAssignment(bool addAnother) {
    if (displayedProject_ != projects_->ActiveProjectId() || !assignmentDialog_->isVisible()) return;
    const auto name = assignment_.sessionNameEdit->text().trimmed();
    const auto duty = assignment_.sessionResponsibilityEdit->text().trimmed();
    AddDirectory(assignment_.additionalDirectoryEdit->text());
    assignment_.additionalDirectoryEdit->clear();
    QStringList directories{RelativeDirectory(assignment_.sessionDirectoryEdit->text())};
    for (int row = 0; row < assignment_.sessionDirectoryList->count(); ++row)
        directories.append(assignment_.sessionDirectoryList->item(row)->text());
    QString error;
    const bool saved = assignmentId_.isEmpty()
        ? sessions_->CreateChildSessionWithDirectories(displayedProject_, name, duty, directories, error)
        : sessions_->ConfigureChildSessionWithDirectories(assignmentId_, name, duty, directories, error);
    if (!saved) {
        assignment_.assignmentError->setText(error);
        assignment_.assignmentError->show();
        return;
    }
    if (addAnother) EditAssignment({});
    else assignmentDialog_->accept();
}

void HierarchyUI::SetError(const QString& error) {
    ui_.hierarchyError->setText(error);
    ui_.hierarchyError->setVisible(!error.isEmpty());
}

void HierarchyUI::Show() {
    if (dock_) {
        dock_->show();
        dock_->raise();
    }
}

void HierarchyUI::Hide() {
    if (dock_) dock_->hide();
}

void HierarchyUI::Release(AgentApp::AgentViewApi* api) noexcept {
    if (collaborationSubscription_) collaboration_->Unsubscribe(collaborationSubscription_);
    if (runSubscription_) runs_->Unsubscribe(runSubscription_);
    if (taskSubscription_) tasks_->Unsubscribe(taskSubscription_);
    if (approvalSubscription_) approvals_->Unsubscribe(approvalSubscription_);
    if (toolSubscription_) tools_->Unsubscribe(toolSubscription_);
    toolSubscription_ = 0;
    tools_ = nullptr;
    if (projectSubscription_) projects_->Unsubscribe(projectSubscription_);
    if (sessionSubscription_) sessions_->Unsubscribe(sessionSubscription_);
    projectSubscription_ = sessionSubscription_ = 0;
    if (dock_) api->RemoveDock(dock_);
    else delete panel_;
    dock_ = nullptr;
    panel_ = nullptr;
    projects_ = nullptr;
    sessions_ = nullptr;
    displayedProject_.clear();
    sessionRows_.clear();
    assignmentDialog_ = nullptr;
}
