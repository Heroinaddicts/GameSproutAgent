#include "HierarchyUI.h"
#include "InputComposition.h"
#include "SessionErrorText.h"
#include "IProjectModule.h"
#include "IProjectRemoval.h"
#include "IProjectSetup.h"
#include "OutputDirectoryDialog.h"
#include "IDispatchWorkspace.h"
#include "IAgentTaskModule.h"
#include "ISessionModule.h"
#include "ModelProfileChoice.h"
#include "ProjectToolPresentation.h"
#include "CommandPresentation.h"
#include "AgentPresentation.h"
#include "ICollaborationUI.h"
#include "CollaborationPresentation.h"
#include "SessionDirectoryPresentation.h"
#include "../../Modules/Shared/SessionActivity.h"
#include "../../Modules/Shared/SessionDirectories.h"

#include <QDockWidget>
#include <QPainter>
#include <QStyledItemDelegate>
#include <QListWidget>
#include <QLabel>
#include <QDialogButtonBox>
#include <QToolButton>
#include <QMenu>
#include <QMessageBox>
#include <QDir>
#include <QFileDialog>
#include <QHash>
#include <QHeaderView>
#include <QSignalBlocker>
#include <QShortcut>
#include <QTimer>
#include <algorithm>

namespace {
class SessionTitle final : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;
    QSize sizeHint(const QStyleOptionViewItem& opt,const QModelIndex& index) const override {
        return {QStyledItemDelegate::sizeHint(opt,index).width(), index.siblingAtColumn(2).data().toString().isEmpty() ? 32 : 52};
    }
    void paint(QPainter* painter,const QStyleOptionViewItem& opt,const QModelIndex& index) const override {
        const auto secondary = index.siblingAtColumn(2).data().toString();
        if (secondary.isEmpty()) { QStyledItemDelegate::paint(painter,opt,index); return; }
        auto title = opt;
        title.rect.setHeight(opt.rect.height()-20);
        QStyledItemDelegate::paint(painter,title,index);
        painter->save();
        if (opt.state & QStyle::State_Selected)
            painter->fillRect(QRect(opt.rect.left(),title.rect.bottom()+1,opt.rect.width(),20),opt.palette.highlight());
        auto rect = opt.rect.adjusted(5, opt.rect.height()-21, -3, -1);
        auto font=opt.font; font.setPixelSize(12); painter->setFont(font);
        painter->setPen(QColor("#30644d"));
        painter->drawText(rect,Qt::AlignVCenter,QFontMetrics(font).elidedText(secondary,Qt::ElideRight,rect.width()));
        painter->restore();
    }
};
class StatusPill final : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;
    static constexpr int ProcessingRole = Qt::UserRole + 10;
    static QString statusLabel(const QModelIndex& index) {
        if (index.data(ProcessingRole).toBool()) return QStringLiteral("处理中");
        const auto label = index.data().toString().simplified();
        const auto scope = index.data(Qt::UserRole + 4);
        if (index.parent().isValid() && scope.isValid() && label == scope.toString()) return QStringLiteral("待命");
        if (label == QStringLiteral("本轮已结束")) return QStringLiteral("本轮结束");
        if (label == AgentPresentation::executionWait("queued") || label == AgentPresentation::executionWait("reacquiring"))
            return QStringLiteral("排队");
        if (label == AgentPresentation::executionWait("yielded")) return QStringLiteral("等子任务");
        if (label == AgentPresentation::executionWait("recovering")) return QStringLiteral("恢复中");
        return label;
    }
    QSize sizeHint(const QStyleOptionViewItem& opt, const QModelIndex& index) const override {
        auto font = opt.font;
        font.setPixelSize(11);
        return {QFontMetrics(font).horizontalAdvance(statusLabel(index)) + 14, 22};
    }
    void paint(QPainter* painter,const QStyleOptionViewItem& opt,const QModelIndex& idx) const override {
        QString label = statusLabel(idx);
        if (label.isEmpty()) return;
        QFont face=opt.font;
        face.setPixelSize(11);
        label = QFontMetrics(face).elidedText(label, Qt::ElideRight, opt.rect.width()-13);
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing);
        painter->setFont(face);
        int w=QFontMetrics(face).horizontalAdvance(label)+10;
        QRect chip(opt.rect.right()-w-2,opt.rect.center().y()-9,w,18);
        QColor fill("#e6ece2"),ink("#536459");
        if (label.contains(QStringLiteral("执行")) || label.contains(QStringLiteral("进行"))) {fill=QColor("#d9eddb");ink=QColor("#24603d");}
        if (label.contains(QStringLiteral("等待")) || label.contains(QStringLiteral("排队"))) {fill=QColor("#f7ebd0");ink=QColor("#795719");}
        painter->setPen(Qt::NoPen);painter->setBrush(fill);painter->drawRoundedRect(chip,4,4);
        painter->setPen(ink);painter->drawText(chip,Qt::AlignCenter,label);
        painter->restore();
    }
};
constexpr int ProjectRole = Qt::UserRole + 9;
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
        : (state.error.isEmpty() ? status.toHtmlEscaped() : sessionErrorText(state.error).toHtmlEscaped()));
}
}

bool HierarchyUI::Initialize(AgentApp::AgentViewApi* api) {
    if (!AgentGetModule(api, projects_, ProjectModule) || !AgentGetModule(api, sessions_, SessionModule)
        || !AgentGetModule(api, tools_, ToolRunModule) || !AgentGetModule(api, approvals_, ApprovalModule)
        || !AgentGetModule(api, runs_, AgentRunModule) || !AgentGetModule(api, tasks_, AgentTaskModule)
        || !AgentGetModule(api, collaboration_, CollaborationModule)
        || !AgentGetView(api, collaborationUI_, CollaborationUI)) return false;
    history_ = api->GetAgentModule<IAgentHistory>("AgentRunModule");
    centralTrace_=api->GetAgentView<IAgentTracePage>("SessionUI");
    detailTrace_=api->GetAgentView<IAgentTracePage>("AgentInspectorUI");
    if (!history_ || !centralTrace_ || !detailTrace_) return false;
    panel_ = new QWidget;
    ui_.setupUi(panel_);
    ui_.hierarchyLayout->setContentsMargins(10,12,10,9);
    ui_.hierarchyLayout->setSpacing(9);
    auto* header = new QHBoxLayout;
    auto* marker = new QLabel;marker->setPixmap(QIcon(":/workbench/layers.svg").pixmap(21,21));
    auto* heading = new QLabel(QStringLiteral("项目导航"));heading->setObjectName("sectionTitle");
    auto* create = new QPushButton(QStringLiteral("＋ 新建项目"));create->setObjectName("newProjectButton");
    header->setContentsMargins(4,8,4,12);
    header->addWidget(marker);header->addWidget(heading);header->addStretch();header->addWidget(create);
    ui_.hierarchyLayout->insertLayout(0,header);
    auto* projectForm = api->GetAgentView<IProjectCreation>("ProjectUI");
    create->setEnabled(projectForm);
    QObject::connect(create,&QPushButton::clicked,panel_,[projectForm]{ if(projectForm) projectForm->CreateProject(); });
    ui_.sessionTree->setFrameShape(QFrame::NoFrame);
    ui_.sessionTree->setIconSize(QSize(15,15));
    ui_.sessionTree->setItemDelegateForColumn(1,new StatusPill(ui_.sessionTree));
    ui_.sessionTree->setItemDelegateForColumn(0,new SessionTitle(ui_.sessionTree));
    ui_.sessionTree->setContextMenuPolicy(Qt::CustomContextMenu);
    QObject::connect(ui_.sessionTree, &QWidget::customContextMenuRequested, panel_, [this](const QPoint& pos) {
        auto* tree = ui_.sessionTree;
        auto* row = tree->itemAt(pos);
        if (!row || row->parent()) return;
        auto* button = qobject_cast<QToolButton*>(tree->itemWidget(row, 1));
        if (button && button->menu()) button->menu()->popup(tree->viewport()->mapToGlobal(pos));
    });
    auto* relationHead=new QHBoxLayout;
    relationHead->addStretch();
    auto* more=new QToolButton;more->setObjectName("sessionActions");more->setText(QStringLiteral("会话操作"));
    auto* actions=new QMenu(more);more->setMenu(actions);more->setPopupMode(QToolButton::InstantPopup);
    for(auto* button:{ui_.createSessionButton,ui_.editSessionButton,ui_.openCollaboration}) {
        auto* action=actions->addAction(button->text());
        QObject::connect(actions,&QMenu::aboutToShow,actions,[action,button]{action->setEnabled(button->isEnabled());});
        QObject::connect(action,&QAction::triggered,button,&QPushButton::click);
        button->hide();
    }
    relationHead->addWidget(more);
    ui_.hierarchyLayout->addLayout(relationHead);
    ui_.hierarchyLayout->setStretchFactor(ui_.sessionTree,1);
    ui_.sessionTree->openTicket = [this](QTreeWidgetItem* row) {
        auto number = row->data(2,RequestRole).toLongLong();
        if (!number) return;
        ui_.sessionTree->setCurrentItem(row);
        Navigate(row,0);
        collaborationUI_->Inspect(row->data(0,Qt::UserRole).toString(),number);
    };
    ui_.sessionTree->header()->setStretchLastSection(false);
    ui_.sessionTree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    ui_.sessionTree->header()->setSectionResizeMode(1, QHeaderView::Fixed);
    ui_.sessionTree->header()->setSectionResizeMode(2, QHeaderView::Fixed);
    ui_.sessionTree->setColumnHidden(2, true);
    ui_.sessionTree->setIndentation(13);
    ui_.sessionTree->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    ui_.hierarchyError->hide();
    dock_ = api->AddDock("HierarchyUI", panel_, AgentApp::AgentDockArea::Left);
    if (!dock_) return false;
    assignmentDialog_ = new QDialog(panel_);
    assignment_.setupUi(assignmentDialog_);
    for (auto* input : assignmentDialog_->findChildren<QLineEdit*>()) new InputComposition(input);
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
    QObject::connect(ui_.sessionTree,&QTreeWidget::currentItemChanged,panel_,[this](QTreeWidgetItem* item){
        Navigate(item,ui_.sessionTree->currentColumn());
    });
    QObject::connect(ui_.sessionTree,&QTreeWidget::itemClicked,panel_,[this](QTreeWidgetItem* item,int col){
        Navigate(item,col);
    });
    return true;
}

AgentTraceRef HierarchyUI::CurrentTurn(const QString& id, const AgentConversation& chat) const {
    for (const auto& session : sessions_->Sessions(sessionProjects_.value(id))) if (session.id==id)
        return {id,session.threadId,chat.lastTurnId,{}};
    return {id,{},{},{}};
}

AgentTraceRef HierarchyUI::ShownTurn(const AgentTraceRef& current) const {
    if (pinnedTurn_.sessionId == current.sessionId && pinnedTurn_.parentThreadId == current.parentThreadId)
        return pinnedTurn_;
    if (!current.parentTurnId.isEmpty() || current.parentThreadId.isEmpty()) return current;
    const auto page = history_->TurnPage(current.sessionId, current.parentThreadId, {}, 1);
    return page.turns.isEmpty() ? current : page.turns.last().root;
}
void HierarchyUI::Navigate(QTreeWidgetItem* item, int column, const AgentTraceRef& shown) {
    if (!item) return;
    const auto id=item->data(0,Qt::UserRole).toString(),task=item->data(0,TaskRole).toString();
    const auto request=requestAt(item,column);
    const bool agent=item->data(0,KindRole).isValid();
    const bool projectRow = !item->parent();
    const QPersistentModelIndex selection = ui_.sessionTree->indexFromItem(item);
    auto* root = item;
    while (root->parent()) root = root->parent();
    const auto project = root->data(0, ProjectRole).toString();
    QString error;
    if (project != displayedProject_ && !projects_->SelectProject(project, error)) { SetError(error); return; }
    // A pin selects the replay and its children only while inspecting this agent.
    if (!pinnedTurn_.sessionId.isEmpty() && (!agent || request || id!=pinnedTurn_.sessionId)) {
        const auto previous = pinnedTurn_.sessionId;
        pinnedTurn_ = {};
        openTrace_ = {};
        QSignalBlocker guard(ui_.sessionTree);
        RefreshActivity(previous);
    }
    collaborationUI_->Hide();
    ui_.openCollaboration->setEnabled(!agent && !projectRow);
    if (projectRow) { openTrace_={}; centralTrace_->LeaveTrace(); detailTrace_->LeaveTrace(); return; }
    if (id.isEmpty()) return;
    if (id!=sessions_->ActiveSessionId(displayedProject_) && !sessions_->SelectSession(displayedProject_,id,error)) {
        RefreshTree(); SetError(error); return;
    }
    if (selection.isValid() && ui_.sessionTree->currentIndex() != selection) {
        QSignalBlocker guard(ui_.sessionTree);
        ui_.sessionTree->setCurrentIndex(selection);
    }
    if (request) {
        openTrace_={};
        centralTrace_->LeaveTrace();
        detailTrace_->LeaveTrace();
        collaborationUI_->Inspect(id,request);
        return;
    }
    if (agent) {
        if (shown.sessionId == id) openTrace_ = shown;
        else openTrace_ = ShownTurn(CurrentTurn(id, sessions_->Conversation(id)));
        if (!task.isEmpty() && !openTrace_.parentTurnId.isEmpty()) {
            pinnedTurn_ = openTrace_;
        }
        openTrace_.taskId = task;
        centralTrace_->InspectTrace(openTrace_);
        detailTrace_->InspectTrace(openTrace_);
    } else {
        openTrace_={};centralTrace_->LeaveTrace();detailTrace_->LeaveTrace();
        if (auto* session=sessionRows_.value(id)) session->setExpanded(true);
    }
    SetError({});
}

void HierarchyUI::SelectRound(const AgentTraceRef& ref) {
    if (ref.sessionId!=sessions_->ActiveSessionId(displayedProject_)) return;
    auto* row=sessionRows_.value(ref.sessionId);
    if(!row) return;
    if (!ref.parentTurnId.isEmpty()) {
        const auto turn = history_->FindTurn(ref);
        if (!turn || turn->root != ref) return;
    }
    pinnedTurn_ = ref.parentTurnId.isEmpty() ? AgentTraceRef{} : ref;
    const auto chat = sessions_->Conversation(ref.sessionId);
    const auto shown = ref.parentTurnId.isEmpty() ? ShownTurn(CurrentTurn(ref.sessionId, chat)) : ref;
    QSignalBlocker guard(ui_.sessionTree);
    RefreshAgents(row, shown, chat);
    ui_.sessionTree->setCurrentItem(row->child(0));
    Navigate(row->child(0), 0, shown);
}
bool HierarchyUI::OpenSession(const QString& project,const QString& session) {
    QString error;
    if (!projects_->SelectProject(project,error)) {SetError(error); return false;}
    auto* row=sessionRows_.value(session);
    if (!row || sessionProjects_.value(session)!=project) return false;
    ui_.sessionTree->setCurrentItem(row);
    Navigate(row,0);
    return sessions_->ActiveSessionId(project)==session;
}

void HierarchyUI::SearchWorkspace() {
    QDialog dialog(panel_->window());
    dialog.setWindowTitle(QStringLiteral("搜索工作区"));
    dialog.resize(510,380);
    QVBoxLayout layout(&dialog);
    QLineEdit query;query.setPlaceholderText(QStringLiteral("搜索项目、会话、Agent 或工单"));
    new InputComposition(&query);
    QListWidget matches;
    layout.addWidget(&query);layout.addWidget(&matches);
    QList<QPersistentModelIndex> rows;
    auto update=[&] {
        rows.clear();matches.clear();
        for(QTreeWidgetItemIterator i(ui_.sessionTree);*i;++i) {
            auto* node=*i;
            if(!node->text(0).contains(query.text(),Qt::CaseInsensitive)) continue;
            rows.append(ui_.sessionTree->indexFromItem(node));
            QString label=node->text(0);
            if (node->parent()) label += "    /    "+node->parent()->text(0);
            new QListWidgetItem(node->icon(0),label,&matches);
        }
        if(matches.count()) matches.setCurrentRow(0);
    };
    QObject::connect(&query,&QLineEdit::textChanged,&dialog,update);
    QObject::connect(&query,&QLineEdit::returnPressed,&dialog,&QDialog::accept);
    QObject::connect(&matches,&QListWidget::itemActivated,&dialog,&QDialog::accept);
    update();
    if(dialog.exec()!=QDialog::Accepted || matches.currentRow()<0) return;
    auto target=rows.value(matches.currentRow());
    if (!target.isValid()) return;
    ui_.sessionTree->setCurrentIndex(target);
    auto* item=ui_.sessionTree->currentItem();
    ui_.sessionTree->scrollToItem(item);Navigate(item,0);
}

bool HierarchyUI::Launch(AgentApp::AgentViewApi*) {
    const auto* ticketRecovery = dynamic_cast<const ICollaborationRecovery*>(collaboration_);
    const auto* taskRecovery = dynamic_cast<const IAgentTaskRecovery*>(tasks_);
    const auto* runRecovery = dynamic_cast<const IAgentTaskRecovery*>(history_);
    const auto tickets = ticketRecovery ? ticketRecovery->RecoveryWarnings() : QStringList{};
    const auto tasks = taskRecovery ? taskRecovery->TaskRecoveryWarnings() : QStringList{};
    const auto runs = runRecovery ? runRecovery->TaskRecoveryWarnings() : QStringList{};
    const bool hasHistory = !tasks.isEmpty() || !runs.isEmpty();
    if (hasHistory || !tickets.isEmpty()) {
        const auto title = !hasHistory ? QStringLiteral("工单恢复异常")
            : tickets.isEmpty() ? QStringLiteral("历史任务恢复异常") : QStringLiteral("工单与任务恢复异常");
        QStringList groups, summary;
        if (!tickets.isEmpty()) {
            groups << QStringLiteral("【工单】\n应用数据目录下的 collaborations/\n") + tickets.join('\n');
            summary << QStringLiteral("异常记录已保留，相关工单已暂停。无法核对来源时，相关需求暂不能签收。");
        }
        if (!tasks.isEmpty())
            groups << QStringLiteral("【历史任务】\n应用数据目录下的 agent-tasks/\n") + tasks.join('\n');
        if (!runs.isEmpty())
            groups << QStringLiteral("【任务运行历史】\n应用数据目录下的 agent-runs/\n") + runs.join('\n');
        if (hasHistory) summary << QStringLiteral("异常的历史任务或运行记录已隔离，相关历史可能不完整。");
        summary << (hasHistory ? QStringLiteral("请核对详情，关闭应用后修复原始记录，再重新启动。")
                               : QStringLiteral("请核对详情中的记录，恢复原文件后重启应用。"));
        ui_.recoveryDetails->setText(hasHistory ? QStringLiteral("%1 · 查看详情").arg(title)
            : QStringLiteral("工单恢复异常 (%1) · 查看详情").arg(tickets.size()));
        ui_.recoveryDetails->show();
        QObject::connect(ui_.recoveryDetails, &QPushButton::clicked, panel_, [this, title, summary, groups] {
            auto* box = new QMessageBox(QMessageBox::Warning, title, summary.join('\n'), QMessageBox::Ok, panel_);
            box->setAttribute(Qt::WA_DeleteOnClose);
            box->setTextFormat(Qt::PlainText);
            box->setDetailedText(groups.join("\n\n"));
            box->open();
        });
    }
    toolSubscription_ = tools_->Subscribe([this](const QString& id) { QueueActivity(id); });
    approvalSubscription_ = approvals_->Subscribe([this](const QString& id) {
        if (approvals_->Pending(id).isEmpty()) QueueActivity(id);
        else RefreshActivity(id);
    });
    taskSubscription_ = tasks_->Subscribe([this](const QString& id) { RefreshActivity(id); });
    runSubscription_ = runs_->Subscribe([this](const QString& id) { RefreshActivity(id); });
    collaborationSubscription_ = collaboration_->Subscribe([this](const QString&, qint64 number) {
        if (number) RefreshCollaborations();
    });
    projectSubscription_ = projects_->Subscribe([this] { RefreshTree(); });
    sessionSubscription_ = sessions_->Subscribe([this](const QString& id) {
        if (id.isEmpty()) RefreshTree();
        else RefreshActivity(id, true);
    });
    RefreshTree();
    return projectSubscription_ && sessionSubscription_ && toolSubscription_ && approvalSubscription_ && runSubscription_ && taskSubscription_ && collaborationSubscription_;
}

void HierarchyUI::RefreshTree() {
    QSignalBlocker guard(ui_.sessionTree);
    const auto projectId = projects_->ActiveProjectId();
    const auto projects = projects_->Projects();
    for (auto it = projectRows_.begin(); it != projectRows_.end();) {
        const auto id = it.key();
        if (std::any_of(projects.cbegin(), projects.cend(), [&](const AgentProject& p) { return p.id == id; })) {
            ++it;
            continue;
        }
        for (const auto& session : sessionProjects_.keys(id)) {
            sessionRows_.remove(session);
            workBySession_.remove(session);
            sessionProjects_.remove(session);
        }
        if (id == displayedProject_) {
            openTrace_ = {};
            centralTrace_->LeaveTrace();
            detailTrace_->LeaveTrace();
            collaborationUI_->Hide();
        }
        delete it.value();
        it = projectRows_.erase(it);
    }
    if (displayedProject_ != projectId) {
        assignmentDialog_->reject();
        pinnedTurn_ = {};
        projectPath_.clear();
        SetError({});
        displayedProject_ = projectId;
    }
    const auto active = sessions_->ActiveSessionId(projectId);
    if (pinnedTurn_.sessionId != active) pinnedTurn_ = {};
    if (openTrace_.sessionId != active) openTrace_ = {};
    ui_.createSessionButton->setEnabled(!active.isEmpty());
    ui_.editSessionButton->setEnabled(false);
    ui_.openCollaboration->setEnabled(!active.isEmpty());
    if (projectId.isEmpty()) ui_.sessionTree->setColumnHidden(2, true);
    for (const auto& project : projects) {
        if (project.id == projectId) projectPath_ = project.path;
        RefreshProject(project, active);
    }
    RefreshCollaborations();
}

void HierarchyUI::ConfirmRemoval(const AgentProject& project) {
    auto* box = new QMessageBox(QMessageBox::Question, QStringLiteral("删除项目"),
        QStringLiteral("从 AgentApp 删除「%1」？").arg(project.name), QMessageBox::NoButton, panel_);
    box->setTextFormat(Qt::PlainText);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setInformativeText(QStringLiteral("项目和所属会话将从工作区移除，磁盘上的源码会保留。\n%1")
        .arg(QDir::toNativeSeparators(project.path)));
    auto* confirm = box->addButton(QStringLiteral("删除项目"), QMessageBox::DestructiveRole);
    auto* cancel = box->addButton(QStringLiteral("取消"), QMessageBox::RejectRole);
    box->setDefaultButton(cancel);
    box->setEscapeButton(cancel);
    QObject::connect(box, &QMessageBox::buttonClicked, panel_, [this, confirm, id=project.id](QAbstractButton* clicked) {
        if (clicked != confirm) return;
        QString error;
        if (auto* removal = dynamic_cast<IProjectRemoval*>(projects_)) removal->RemoveProject(id, error);
        else error = QStringLiteral("当前项目模块未提供删除项目接口。");
        SetError(error);
    });
    box->open();
}

void HierarchyUI::RefreshProject(const AgentProject& project, const QString& active) {
    auto* root = projectRows_.value(project.id);
    if (!root) {
        root = new QTreeWidgetItem(ui_.sessionTree);
        projectRows_.insert(project.id, root);
        root->setData(0, ProjectRole, project.id);
        root->setToolTip(0, project.path);
        root->setIcon(0,QIcon(":/workbench/folder.svg"));
        root->setExpanded(project.id == displayedProject_);
        auto* button = new QToolButton;
        button->setText(QStringLiteral("⋯"));
        button->setAutoRaise(true);
        button->setPopupMode(QToolButton::InstantPopup);
        auto* menu = new QMenu(button);
        menu->addAction(QStringLiteral("编辑项目…"))->setObjectName("editProject");
        auto* output = menu->addAction(QStringLiteral("输出目录…"));
        output->setObjectName("editProjectOutputDirectory");
        menu->addSeparator();
        auto* remove = menu->addAction(QStringLiteral("删除项目…"));
        remove->setObjectName("removeProject");
        // Menu actions outlive edits, so resolve the latest project by its stable ID.
        QObject::connect(menu, &QMenu::triggered, panel_, [this, id = project.id, output, remove](QAction* action) {
            for (const auto& current : projects_->Projects()) {
                if (current.id != id) continue;
                if (action == remove) { ConfirmRemoval(current); return; }
                auto* setup = dynamic_cast<IProjectSetup*>(projects_);
                if (!setup) { SetError(QStringLiteral("当前项目模块不支持编辑项目。")); return; }
                using Mode = OutputDirectoryDialog::Mode;
                const auto mode = action == output ? Mode::OutputOnly : Mode::Project;
                auto* dialog = new OutputDirectoryDialog(current, mode, *setup, directoryChecks_, panel_);
                dialog->setAttribute(Qt::WA_DeleteOnClose);
                dialog->open();
                return;
            }
            SetError(QStringLiteral("项目已移除。"));
        });
        button->setMenu(menu);
        ui_.sessionTree->setItemWidget(root, 1, button);
    }
    root->setText(0, project.name);
    if (auto* button = ui_.sessionTree->itemWidget(root, 1)) {
        button->setToolTip(QStringLiteral("项目操作 · %1").arg(project.name));
        button->setAccessibleName(button->toolTip());
    }
    root->setText(1, {});
    root->setBackground(0,QColor("#e8eee4"));
    QFont bold=root->font(0); bold.setBold(true); root->setFont(0,bold);
    const auto list = sessions_->Sessions(project.id);
    for (const auto& session : list) {
        sessionProjects_.insert(session.id, project.id);
        const bool projectMain = session.parentSessionId.isEmpty();
        auto* parent = projectMain ? root : sessionRows_.value(session.parentSessionId);
        if (!parent) continue;
        auto* item = sessionRows_.value(session.id);
        if (!item) {
            item = new QTreeWidgetItem(parent);
            sessionRows_.insert(session.id, item);
            parent->setExpanded(true);
            item->setExpanded(projectMain || project.id == displayedProject_);
            auto font = item->font(0);
            font.setBold(projectMain);
            item->setFont(0, font);
        }
        item->setIcon(0,QIcon(projectMain?":/workbench/lead.svg":":/workbench/session.svg"));
        item->setText(0, session.name);
        item->setData(0, Qt::UserRole, session.id);
        item->setData(1, DirectoryRole, SessionDirectoryPresentation::summary(session));
        const auto tooltip = QStringLiteral("%1\n职责：%2\n%3")
            .arg(session.name, session.responsibility, SessionDirectoryPresentation::details(session, project.path));
        item->setToolTip(0, tooltip.toHtmlEscaped().replace('\n', QStringLiteral("<br>")));
        const auto conversation = sessions_->Conversation(session.id);
        workBySession_.insert(session.id, sessions_->CollaborationWork(session.id));
        const AgentTraceRef current{session.id, session.threadId, conversation.lastTurnId, {}};
        RefreshToolActivity(item, current, conversation);
        ShowActivity(item, conversation);
        RefreshAgents(item, ShownTurn(current), conversation);
        if (session.id == active) {
            ui_.editSessionButton->setEnabled(!projectMain && !conversation.busy);
            const auto* selected = ui_.sessionTree->currentItem();
            if (!selected || selected->data(0, Qt::UserRole).toString() != active) {
                ui_.sessionTree->setCurrentItem(item);
                item->setExpanded(true);
            }
        }
    }
}

void HierarchyUI::RefreshCollaborations() {
    QSignalBlocker guard(ui_.sessionTree);
    QHash<QString,QString> names;
    for (auto i = sessionRows_.cbegin(); i != sessionRows_.cend(); ++i) names.insert(i.key(), i.value()->text(0));

    for (auto it = sessionRows_.cbegin(); it != sessionRows_.cend(); ++it) {
        auto* session = it.value();
        const auto& id = it.key();
        const auto project = sessionProjects_.value(id);
        const auto records = collaboration_->Requests(project, id);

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
            const auto work = workBySession_.value(owner);
            const auto state = CollaborationPresentation::requestState(r, work);
            lines << (label + " · " + state + " · " + r.title).toHtmlEscaped();
            const bool active = r.status != "signed" && r.status != "withdrawn";
            const bool executing = active && std::any_of(work.cbegin(),work.cend(),[&](const auto& job){
                return job.number==r.number && (job.phase=="running" || job.phase=="starting");
            });
            const int priority = (executing ? 4 : active ? 2 : 0) + int(unread);
            if (priority > best || (priority == best && r.number > primary)) {
                best = priority;
                primary = r.number;
                summary = QStringLiteral("#%1 %2 %3 · %4").arg(r.number)
                    .arg(outgoing ? QStringLiteral("→") : QStringLiteral("←"),
                         names.value(outgoing ? r.responderId : r.requesterId), state);
            }
        }
        if (records.size() > 1) summary += QStringLiteral(" +%1").arg(records.size() - 1);
        session->setText(2, summary);
        session->setToolTip(2, lines.join("<br>"));
        session->setData(2, RequestRole, primary);
    }
    ui_.sessionTree->UpdateColumns();
}

void HierarchyUI::RefreshAgents(QTreeWidgetItem* item, const AgentTraceRef& ref, const AgentConversation& chat) {
    const auto& id = ref.sessionId;
    auto* main = item->child(0);
    if (!main) {
        main = new QTreeWidgetItem(item, {QStringLiteral("主 Agent")});
        main->setData(0, Qt::UserRole, id);
        main->setData(0, KindRole, "main");
        main->setIcon(0,QIcon(":/workbench/agent.svg"));
        main->setExpanded(true);
    }
    const auto snapshot = SessionActivity::capture(*tasks_, *runs_, ref);
    const auto& tasks = snapshot.tasks;
    const auto work = workBySession_.value(id);
    QString scheduled, detail, dependency;
    const AgentCollaborationWork* blocked = nullptr;
    int queued = 0;
    for (const auto& w : work) {
        if (w.phase == "queued") {
            ++queued;
        } else if (w.phase == "starting" || (w.phase == "running" && chat.busy && w.turnId == chat.lastTurnId)) {
            scheduled = QStringLiteral("%1 #%2").arg(CollaborationPresentation::workLabel(w)).arg(w.number);
            detail = w.detail;
        } else if (w.phase == "blocked") {
            if (!blocked || (blocked->userStopped && !w.userStopped) ||
                (blocked->userStopped == w.userStopped && w.number > blocked->number)) blocked = &w;
        } else if (w.phase == "waiting" && dependency.isEmpty()) {
            dependency = QStringLiteral("#%1 · %2").arg(w.number).arg(w.detail);
        }
    }
    QString goal;
    if (!chat.waitingGoal.isEmpty()) goal = chat.waitingGoal;
    else if (!scheduled.isEmpty()) goal = (scheduled + " " + detail).trimmed();
    else if (chat.busy && (chat.canInterrupt || chat.stopping) && !chat.lastTurnId.isEmpty()) {
        for (auto it=chat.messages.crbegin(); it!=chat.messages.crend() && it->turnId==chat.lastTurnId; ++it)
            if (it->role=="user") { goal=it->text.left(200).simplified(); break; }
    }
    main->setText(0, (chat.busy || !scheduled.isEmpty()) && !goal.isEmpty() ? QStringLiteral("主 Agent · ") + goal.left(50) : QStringLiteral("主 Agent"));
    int active = 0, waitingChildren = 0;
    for (int i = 0; i < tasks.size(); ++i) {
        const auto& task = tasks[i];
        const auto run = snapshot.runFor(task.id);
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
        child->setIcon(0,QIcon(":/workbench/cpu.svg"));
        const QString state = AgentPresentation::state(run.status);
        const bool working = AgentPresentation::active(run.status);
        if (run.status == "queued") ++waitingChildren;
        else if (working) ++active;
        child->setText(1, working && !run.activity.isEmpty() ? run.activity : state);
        child->setToolTip(0, (task.spec.goal + "\n" + state).toHtmlEscaped());
        QString activity = run.activity;
        if (run.status == "failed")
            activity = activity.isEmpty() ? failedRunText(run.result).left(320) : sessionErrorText(activity);
        child->setToolTip(1, (state + "\n" + activity).toHtmlEscaped());
    }
    while (main->childCount() > tasks.size()) delete main->takeChild(main->childCount() - 1);
    // Keep the selected turn's task rows navigable. Neither their status nor
    // their counts describe the current work when a different turn is pinned.
    if (ref.parentTurnId != chat.lastTurnId || !chat.busy || !chat.canInterrupt) {
        active = waitingChildren = 0;
        if (chat.busy && chat.canInterrupt && !chat.lastTurnId.isEmpty()) {
            const auto live=SessionActivity::capture(*tasks_, *runs_, {id,ref.parentThreadId,chat.lastTurnId,{}});
            for (const auto& task : live.tasks) {
                const auto status=live.runFor(task.id).status;
                if (status=="queued") ++waitingChildren;
                else if (AgentPresentation::active(status)) ++active;
            }
        }
    }
    const auto mainState = AgentPresentation::mainState(chat, active + waitingChildren);
    const auto wait = chat.stopping ? QStringLiteral("正在停止") : AgentPresentation::executionWait(chat.executionPhase);
    const auto tool = item->data(1, Qt::UserRole).toString();
    const bool processing = chat.busy && chat.canInterrupt && chat.error.isEmpty() && wait.isEmpty()
        && !active && !waitingChildren;
    const bool plainProcessing = processing && tool.isEmpty() && scheduled.isEmpty();
    // Keep the full status and latest action in the row and tooltip, even on a narrow tree.
    item->setData(1, StatusPill::ProcessingRole, plainProcessing);
    main->setData(1, StatusPill::ProcessingRole, plainProcessing);
    main->setText(1, processing && !tool.isEmpty() ? tool : mainState);
    QString description=goal.isEmpty() ? mainState : goal;
    // An idle session can still be inspecting a failed historical turn.
    // Keep its diagnostic separate from the live state and never repeat raw transport text.
    if (!chat.busy && scheduled.isEmpty() && pinnedTurn_==ref) {
        for (const auto& node : history_->DisplayAgents(ref)) {
            if (!node.taskId.isEmpty() || node.status!="failed") continue;
            description+=QStringLiteral("\n回放轮次失败 · ")+sessionErrorText(node.activity).left(320);
            break;
        }
    }
    main->setToolTip(0, description.toHtmlEscaped());
    main->setToolTip(1, main->toolTip(0));
    if ((active || waitingChildren) && tool.isEmpty()) {
        QStringList counts;
        if (active) counts << QStringLiteral("%1 个子任务已启动").arg(active);
        if (waitingChildren) counts << QStringLiteral("%1 个子任务排队").arg(waitingChildren);
        item->setText(1, counts.join(" · "));
    }
    const auto recent = item->data(1, RecentActionRole).toString();
    QString activity;
    if (!scheduled.isEmpty()) {
        activity = tool.isEmpty() ? scheduled : tool;
        if (tool.isEmpty() && !active) main->setText(1, scheduled);
    } else if (chat.busy) {
        activity = tool.isEmpty() ? mainState : tool;
    } else if (!dependency.isEmpty() && (!blocked || blocked->userStopped)) {
        activity = dependency;
        main->setText(1, activity);
    } else if (blocked && (!blocked->userStopped || !queued)) {
        activity = QStringLiteral("%1 #%2").arg(CollaborationPresentation::workLabel(*blocked)).arg(blocked->number);
        detail = sessionErrorText(blocked->detail);
        main->setText(1, activity);
    }
    if (chat.busy && tool.isEmpty() && !recent.isEmpty()) {
        activity += "\n" + recent;
        main->setText(1, main->text(1) + "\n" + recent);
    }
    if (queued) {
        if (!activity.isEmpty()) activity += "\n";
        activity += QStringLiteral("%1 单排队").arg(queued);
        if (!chat.busy && scheduled.isEmpty()) main->setText(1, activity);
    }
    const auto fullCommand = item->data(1, CommandDetailRole).toString();
    if (!wait.isEmpty()) {
        activity = wait;
        main->setText(1, wait);
    }
    if ((plainProcessing || !wait.isEmpty() || !work.isEmpty() || !recent.isEmpty() || !fullCommand.isEmpty()) && !activity.isEmpty()) {
        item->setText(1, activity);
        QStringList tooltip{activity, scheduled, detail, sessionErrorText(chat.error), fullCommand};
        tooltip.removeAll(QString{});
        tooltip.removeDuplicates();
        item->setToolTip(1, "<qt>" + tooltip.join('\n').toHtmlEscaped().replace('\n', "<br>") + "</qt>");
        main->setToolTip(1, item->toolTip(1));
    }
}

void HierarchyUI::RefreshToolActivity(QTreeWidgetItem* item, const AgentTraceRef& current, const AgentConversation& chat) {
    const auto turnId = chat.busy && chat.canInterrupt ? chat.lastTurnId : QString{};
    item->setData(1, ActiveTurnRole, turnId);
    item->setData(1, Qt::UserRole, QString{});
    item->setData(1, RecentActionRole, QString{});
    item->setData(1, CommandDetailRole, QString{});
    if (turnId.isEmpty()) return;
    const auto& id = current.sessionId;
    const auto& threadId = current.parentThreadId;
    if (threadId.isEmpty()) return;
    const auto commands = approvals_->Records(id);
    if (const auto* active = CommandPresentation::activeRecord(commands,threadId,turnId)) {
        const auto name = CommandPresentation::treeCommand(*active).left(70);
        item->setData(1, Qt::UserRole, CommandPresentation::status(*active) + " · " + name);
        item->setData(1, CommandDetailRole, CommandPresentation::commandText(*active));
        return;
    }
    const auto records = tools_->DisplayRecords(id);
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
    QString last;
    const auto command=std::find_if(commands.crbegin(),commands.crend(),[&](const auto& r){
        return r.threadId==threadId && r.turnId==turnId && !r.command.isEmpty();
    });
    const auto tool=std::find_if(records.crbegin(),records.crend(),[&](const auto& r){
        return r.call.turnId==turnId && r.call.threadId==threadId;
    });
    if (tool!=records.crend() && (command==commands.crend() || tool->startedMs>=command->startedMs))
        last=ProjectToolPresentation::status(tool->status)+" · "+ProjectToolPresentation::action(tool->call);
    else if (command!=commands.crend()) {
        last=CommandPresentation::status(*command)+" · "+CommandPresentation::treeCommand(*command).left(120);
        item->setData(1,CommandDetailRole,CommandPresentation::commandText(*command));
    }
    if (!last.isEmpty()) item->setData(1, RecentActionRole, QStringLiteral("上步：") + last);
}

void HierarchyUI::QueueActivity(const QString& id) {
    if (!sessionRows_.contains(id)) return;
    if (pendingActivity_.isEmpty()) {
        QTimer::singleShot(45,panel_,[this] {
            QSet<QString> pending;
            pending.swap(pendingActivity_);
            for (const auto& session : pending) RefreshActivity(session);
        });
    }
    pendingActivity_.insert(id);
}

void HierarchyUI::RefreshActivity(const QString& id, bool sessionUpdate) {
    auto* item = sessionRows_.value(id);
    if (!item) return;
    const auto conversation = sessions_->Conversation(id);
    const auto turnId = conversation.busy && conversation.canInterrupt ? conversation.lastTurnId : QString{};
    const bool turnChanged = item->data(1, ActiveTurnRole).toString() != turnId;
    const auto work = sessions_->CollaborationWork(id);
    const bool workChanged = workBySession_.value(id) != work;
    if (sessionUpdate && !turnId.isEmpty() && !turnChanged && !workChanged) {
        QueueActivity(id);
        return;
    }
    const auto current = CurrentTurn(id, conversation);
    if (!sessionUpdate || turnChanged) RefreshToolActivity(item, current, conversation);
    if (workChanged) {
        workBySession_.insert(id, work);
        RefreshCollaborations();
    }
    ShowActivity(item, conversation);
    const auto shown = ShownTurn(current);
    RefreshAgents(item, shown, conversation);
    if (openTrace_.sessionId == id && openTrace_.taskId.isEmpty() && pinnedTurn_.sessionId != id &&
        ui_.sessionTree->currentItem() == item->child(0) && shown != openTrace_) {
        openTrace_ = shown;
        centralTrace_->InspectTrace(shown);
        detailTrace_->InspectTrace(shown);
    }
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
    ModelProfileChoice::populate(assignment_.assignmentModel, dynamic_cast<IModelSettings*>(projects_));
    ModelProfileChoice::select(assignment_.assignmentModel, selected.modelProfileId);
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
    AgentProject project;
    QString error;
    if (!projects_->CheckProjectRoot(displayedProject_, project, error)) {
        assignment_.assignmentError->setText(error);
        assignment_.assignmentError->show();
        return {};
    }
    const auto candidate = ProjectFileAccess::resolve(project.path, RelativeDirectory(initial));
    const auto owner = assignmentId_;
    const auto chosen = QFileDialog::getExistingDirectory(assignmentDialog_, QStringLiteral("选择负责的项目目录"),
        !candidate.isEmpty() && QFileInfo(candidate).isDir() ? candidate : project.path,
        QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);
    if (chosen.isEmpty() || !assignmentDialog_->isVisible() || owner != assignmentId_ ||
        project.id != projects_->ActiveProjectId() || project.path != projectPath_) return {};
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
    const auto modelId = assignment_.assignmentModel->currentData().toString();
    const bool saved = assignmentId_.isEmpty()
        ? sessions_->CreateChildSessionWithDirectories(displayedProject_, name, duty, directories, error, modelId)
        : sessions_->ConfigureChildSessionWithDirectories(assignmentId_, name, duty, directories, error, modelId);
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
    directoryChecks_.Close();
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
    projectRows_.clear();
    sessionProjects_.clear();
    sessionRows_.clear();
    pendingActivity_.clear();
    assignmentDialog_ = nullptr;
}
