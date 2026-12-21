#include "Workspace.h"
#include "IProjectModule.h"
#include "IModelSettings.h"
#include "ISessionModule.h"
#include "Widgets.h"
#include "InputComposition.h"

#include <QAction>
#include <QDir>
#include <QEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QMessageBox>
#include <QMenu>
#include <QPlainTextEdit>
#include <QScrollBar>
#include <QSet>
#include <QShortcut>
#include <QSignalBlocker>
#include <QSplitter>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>
#include <QVBoxLayout>

using namespace UiParts;

namespace {
// Selection can trigger thread/read and resume. Keep a menu already on screen
// in sync with the button when the session finishes checking the action.
class NavigationAction final : public QAction {
public:
    NavigationAction(QPushButton* source, QMenu* menu) : QAction(source->text(),menu) {
        setObjectName(source->objectName() + "Action");
        setEnabled(source->isEnabled());
        source->installEventFilter(this);
    }
private:
    bool eventFilter(QObject* source, QEvent* event) override {
        if (event->type() == QEvent::EnabledChange) setEnabled(static_cast<QWidget*>(source)->isEnabled());
        return false;
    }
};

QString threadState(const QString& status) {
    if (status == "active") return QStringLiteral("运行中");
    if (status == "systemError") return QStringLiteral("异常");
    return {};
}

void warn(QWidget* owner, const QString& error) {
    auto* box = new QMessageBox(QMessageBox::Warning, QStringLiteral("项目"), {}, QMessageBox::Ok, owner);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setTextFormat(Qt::PlainText);
    box->setText(error);
    box->open();
}
}

void Workspace::buildNavigation() {
    navigation_ = new QWidget;
    navigation_->setObjectName("navigation");
    navigation_->setAttribute(Qt::WA_StyledBackground);
    navigation_->setMinimumWidth(208);
    auto* layout = new QVBoxLayout(navigation_);
    layout->setContentsMargins(12, 16, 12, 12);
    layout->setSpacing(10);
    auto* row = new QHBoxLayout;
    auto* icon = new QLabel;
    icon->setPixmap(QIcon(":/workbench/layers.svg").pixmap(18,18));
    row->addWidget(icon);
    row->addWidget(label("sectionTitle", QStringLiteral("项目")), 1);
    auto* add = button("newProjectButton", QStringLiteral("＋ 添加项目"));
    row->addWidget(add);
    layout->addLayout(row);
    search_ = field("workspaceSearch", QStringLiteral("搜索项目或会话"));
    search_->setClearButtonEnabled(true);
    search_->addAction(QIcon(":/workbench/search.svg"), QLineEdit::LeadingPosition);
    layout->addWidget(search_);
    tree_ = new QTreeWidget;
    tree_->setObjectName("sessionTree");
    tree_->setHeaderHidden(true);
    tree_->setColumnCount(2);
    tree_->header()->setStretchLastSection(false);
    tree_->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    tree_->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    tree_->setTextElideMode(Qt::ElideRight);
    tree_->setIndentation(13);
    tree_->setIconSize({16,16});
    tree_->setUniformRowHeights(true);
    tree_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    tree_->setExpandsOnDoubleClick(false);
    layout->addWidget(tree_, 1);
    auto* start = new QHBoxLayout;
    start->setSpacing(5);
    create_ = button("newThreadButton", QStringLiteral("＋ 新会话"), true);
    chooseModel_ = button("newThreadWithModelButton", QStringLiteral("选模型…"));
    chooseModel_->setToolTip(QStringLiteral("选择模型服务，新建独立会话"));
    start->addWidget(create_,1);
    start->addWidget(chooseModel_);
    layout->addLayout(start);
    auto* threadActions = new QHBoxLayout;
    threadActions->setSpacing(5);
    renameThread_ = button("renameThreadButton",QStringLiteral("会话改名"));
    deleteThread_ = button("deleteThreadButton",QStringLiteral("删除会话"));
    threadActions->addWidget(renameThread_);
    threadActions->addWidget(deleteThread_);
    layout->addLayout(threadActions);
    auto* actions = new QHBoxLayout;
    actions->setSpacing(5);
    rename_ = button("renameProjectButton", QStringLiteral("项目改名"));
    remove_ = button("removeProjectButton", QStringLiteral("删除项目"));
    actions->addWidget(rename_);
    actions->addWidget(remove_);
    layout->addLayout(actions);
    split_->addWidget(navigation_);

    connect(search_, &QLineEdit::textChanged, this, &Workspace::filterTree);
    auto* find = new QShortcut(QKeySequence::Find, this);
    find->setKeys({QKeySequence::Find, QKeySequence(Qt::CTRL | Qt::Key_K)});
    connect(find, &QShortcut::activated, this, [this] {
        navigation_->show();
        search_->setFocus();
        search_->selectAll();
    });
    connect(add, &QPushButton::clicked, this, &Workspace::openProject);
    connect(rename_, &QPushButton::clicked, this, &Workspace::renameProject);
    connect(remove_, &QPushButton::clicked, this, &Workspace::removeProject);
    connect(renameThread_,&QPushButton::clicked,this,[this] { editThread(false); });
    connect(deleteThread_,&QPushButton::clicked,this,[this] { editThread(true); });
    connect(create_, &QPushButton::clicked, this, [this] { selectPermission(mode_, true); });
    connect(chooseModel_, &QPushButton::clicked, this, [this] { chooseThreadModel(); });
    connect(tree_, &QTreeWidget::currentItemChanged, this, [this](QTreeWidgetItem* item, QTreeWidgetItem* previous) {
        if (!item) return;
        const auto state = sessions_.Snapshot();
        if (state.value("creatingThread").toBool()) {
            const QSignalBlocker lock(tree_);
            tree_->setCurrentItem(previous);
            return;
        }
        const auto id = item->data(0, Qt::UserRole).toString();
        if (item->parent()) {
            if (projects_.ActiveProjectId() == projectId_ && id != state.value("threadId").toString())
                sessions_.SelectThread(id);
        } else if (id != projects_.ActiveProjectId()) {
            QString error;
            if (!projects_.SelectProject(id, error)) warn(this, error);
        }
        projectsChanged_ = true;
        schedule();
    });
    const auto expansion = [this](QTreeWidgetItem* item) {
        if (!search_->text().isEmpty()) return;
        const auto key = item->data(0,Qt::UserRole+1).toString() + '/' + item->data(0,Qt::UserRole).toString();
        if (item->isExpanded()) collapsed_.remove(key);
        else collapsed_.insert(key);
    };
    connect(tree_,&QTreeWidget::itemCollapsed,this,expansion);
    connect(tree_,&QTreeWidget::itemExpanded,this,expansion);
    tree_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(tree_,&QTreeWidget::customContextMenuRequested,this,[this](QPoint point) {
        if (sessions_.Snapshot().value("creatingThread").toBool()) return;
        auto* item = tree_->itemAt(point);
        if (!item) return;
        const auto id = item->data(0,Qt::UserRole).toString();
        const auto kind = item->data(0,Qt::UserRole+1).toString();
        tree_->setCurrentItem(item);
        render();
        const bool project = kind == "project";
        if (id != (project ? projectId_ : threadId_)) return;
        auto* menu = new QMenu(tree_);
        menu->setObjectName("navigationMenu");
        menu->setAttribute(Qt::WA_DeleteOnClose);
        for (auto* target : {project ? rename_ : renameThread_,project ? remove_ : deleteThread_}) {
            auto* action = new NavigationAction(target,menu);
            menu->addAction(action);
            connect(action,&QAction::triggered,this,[this,project,id,target] {
                if (id == (project ? projectId_ : threadId_) && current(sessions_.Snapshot())) target->click();
            });
        }
        menu->popup(tree_->viewport()->mapToGlobal(point));
    });
}

void Workspace::updateTree(const QJsonArray& threads, bool creating) {
    const QSignalBlocker lock(tree_);
    const int y = tree_->verticalScrollBar()->value();
    const auto* prior = tree_->currentItem();
    const auto selectedId = creating && prior && prior->parent() ? prior->data(0,Qt::UserRole).toString() : threadId_;
    tree_->clear();
    QTreeWidgetItem* active = nullptr;
    for (const auto& project : projects_.Projects()) {
        auto* root = new QTreeWidgetItem(tree_, {project.name});
        root->setData(0, Qt::UserRole, project.id);
        root->setData(0, Qt::UserRole + 1, "project");
        root->setToolTip(0, (project.name + "\n" + QDir::toNativeSeparators(project.path)).toHtmlEscaped());
        root->setIcon(0, QIcon(":/workbench/folder.svg"));
        auto font = root->font(0);
        font.setBold(true);
        root->setFont(0,font);
        if (project.id == projectId_) active = root;
    }
    runningAgents_ = waitingAgents_ = 0;
    if (active) {
        QHash<QString, QTreeWidgetItem*> map;
        QHash<QString, QString> parents;
        QSet<QString> running;
        // A newer subagent can appear before its parent in thread/list.
        for (const auto& value : threads) {
            const auto thread = value.toObject();
            const auto id = thread.value("id").toString();
            if (id.isEmpty() || map.contains(id)) continue;
            const auto parent = thread.value("parentThreadId").toString();
            const auto name = thread.value("title").toString().simplified();
            const bool child = thread.value("isSubAgent").toBool();
            if (child && thread.value("status") == "active") running.insert(id);
            const auto title = name.isEmpty() || name == id ? (child ? QStringLiteral("Agent") : QStringLiteral("新会话")) : name;
            const auto status = waiting_.contains(id) ? QStringLiteral("待审批") :
                thread.value("operationPending").toBool() ? QStringLiteral("处理中") : threadState(thread.value("status").toString());
            auto* row = new QTreeWidgetItem(QStringList{title, status});
            row->setData(0, Qt::UserRole, id);
            row->setData(0, Qt::UserRole + 1, child ? "agent" : "thread");
            row->setIcon(0, QIcon(child ? ":/workbench/agent.svg" : ":/workbench/session.svg"));
            row->setToolTip(0, (title + "\n" + id + (child ? QStringLiteral("\nAgent · 只读") : QString{})).toHtmlEscaped());
            row->setForeground(1, QBrush(QColor("#297553")));
            map.insert(id,row);
            if (child) parents.insert(id,parent);
        }
        for (const auto& value : threads) {
            const auto id = value.toObject().value("id").toString();
            auto* row = map.value(id);
            if (!row || row->parent()) continue;
            auto* parent = map.value(parents.value(id),active);
            for (auto* p=parent; p; p=p->parent()) {
                if (p == row) { parent = active; break; }
            }
            parent->addChild(row);
        }
        // Count only actual descendants of this thread, even in collapsed branches.
        if (auto* selected = map.value(threadId_)) {
            QList<QTreeWidgetItem*> pending{selected};
            while (!pending.isEmpty()) {
                auto* parent = pending.takeLast();
                for (int i = 0; i < parent->childCount(); ++i) {
                    auto* child = parent->child(i);
                    const auto id = child->data(0,Qt::UserRole).toString();
                    if (waiting_.contains(id)) ++waitingAgents_;
                    else if (running.contains(id)) ++runningAgents_;
                    pending.append(child);
                }
            }
        }
        tree_->setCurrentItem(map.value(selectedId,active));
    }
    filterTree();
    tree_->verticalScrollBar()->setValue(y);
}

void Workspace::filterTree() {
    const auto query = search_->text().trimmed();
    const auto show = [&](auto&& visit, QTreeWidgetItem* row, bool match) -> bool {
        match = match || row->text(0).contains(query, Qt::CaseInsensitive);
        bool visible = match;
        for (int i = 0; i < row->childCount(); ++i)
            visible |= visit(visit, row->child(i), match);
        row->setHidden(!visible);
        if (visible && !query.isEmpty()) row->setExpanded(true);
        return visible;
    };
    for (int i = 0; i < tree_->topLevelItemCount(); ++i) show(show, tree_->topLevelItem(i), query.isEmpty());
    if (query.isEmpty()) {
        const QSignalBlocker lock(tree_);
        for (QTreeWidgetItemIterator it(tree_); *it; ++it) {
            const auto key = (*it)->data(0,Qt::UserRole+1).toString() + '/' + (*it)->data(0,Qt::UserRole).toString();
            if ((*it)->childCount()) (*it)->setExpanded(!collapsed_.contains(key));
        }
    }
}

void Workspace::startThread(const QString& profile, const QString& permission) {
    const auto state = sessions_.Snapshot();
    if (!current(state) || state.value("creatingThread").toBool()) return;
    sessions_.NewThread(projectId_,profile,permission);
    // Lock navigation before the next input event instead of waiting for the render timer.
    render();
}

void Workspace::chooseThreadModel(const QString& preferred) {
    const auto state = sessions_.Snapshot();
    if (!current(state) || projectId_.isEmpty()) { schedule(); return; }
    const auto settings = models_.ModelSettings();
    if (settings.profiles.isEmpty()) { showModels(); return; }
    auto* dialog = new QDialog(this);
    dialog->setObjectName("newThreadModelDialog");
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(QStringLiteral("选择模型并新建会话"));
    auto* layout = new QVBoxLayout(dialog);
    layout->setContentsMargins(20,18,20,18);
    layout->setSpacing(12);
    layout->addWidget(label("agentTitle",QStringLiteral("新建独立会话")));
    auto* selector = choices("newThreadModel",QStringLiteral("新会话模型"));
    for (const auto& profile : settings.profiles) {
        auto text = profile.name + QStringLiteral(" · ") + profile.model;
        if (profile.id == settings.defaultId) text.prepend(QStringLiteral("默认 · "));
        selector->addItem(text,profile.id);
        selector->setItemData(selector->count()-1,text.toHtmlEscaped(),Qt::ToolTipRole);
    }
    selector->setCurrentIndex(selector->findData(preferred.isEmpty() ? settings.defaultId : preferred));
    layout->addWidget(selector);
    const bool readOnly = state.value("permission") == "read-only";
    const auto mode = readOnly ? QStringLiteral("read-only") : QStringLiteral("workspace-write");
    auto* note = label("muted",readOnly
        ? QStringLiteral("新会话使用只读权限。原会话的模型、消息和草稿不会改变。")
        : QStringLiteral("新会话使用工作区可写权限，超出范围时请求审批。原会话的模型、消息和草稿不会改变。"));
    note->setWordWrap(true);
    layout->addWidget(note);
    auto* actions = new QHBoxLayout;
    auto* cancel = button("cancelThreadButton",QStringLiteral("取消"));
    auto* create = button("createThreadButton",QStringLiteral("新建会话"),true);
    actions->addStretch();
    actions->addWidget(cancel);
    actions->addWidget(create);
    layout->addLayout(actions);
    connect(cancel,&QPushButton::clicked,dialog,&QDialog::reject);
    connect(create,&QPushButton::clicked,dialog,[this,dialog,selector,mode,project=projectId_,thread=threadId_] {
        const auto id = selector->currentData().toString();
        const auto now = sessions_.Snapshot();
        if (project != projectId_ || thread != threadId_ || !current(now) || id.isEmpty()) {
            dialog->reject();
            schedule();
            return;
        }
        dialog->accept();
        startThread(id,mode);
    });
    dialog->resize(460,dialog->sizeHint().height());
    dialog->open();
}

void Workspace::openProject() {
    if (sessions_.Snapshot().value("creatingThread").toBool()) return;
    auto* dialog = new QDialog(this);
    dialog->setObjectName("newProjectDialog");
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(QStringLiteral("添加本地项目"));
    auto* layout = new QVBoxLayout(dialog);
    layout->setContentsMargins(20,18,20,18);
    layout->setSpacing(12);
    layout->addWidget(label("agentTitle",QStringLiteral("添加本地项目")));
    auto* root = field("projectRoot", QStringLiteral("选择本机已有的项目目录"));
    auto* browse = button("chooseProjectRoot",QStringLiteral("选择目录…"));
    auto* name = field("projectName",QStringLiteral("留空使用目录名称"));
    new InputComposition(root);
    new InputComposition(name);
    auto* line = new QHBoxLayout;
    line->addWidget(root,1);
    line->addWidget(browse);
    auto* form = new QFormLayout;
    form->addRow(QStringLiteral("项目根目录"),line);
    form->addRow(QStringLiteral("项目名称"),name);
    layout->addLayout(form);
    auto* error = label("errorLabel");
    error->setWordWrap(true);
    layout->addWidget(error);
    auto* footer = new QHBoxLayout;
    footer->addStretch();
    auto* cancel = button("cancelProjectButton",QStringLiteral("取消"));
    auto* save = button("createProjectButton",QStringLiteral("添加项目"),true);
    footer->addWidget(cancel);
    footer->addWidget(save);
    layout->addLayout(footer);
    connect(browse,&QPushButton::clicked,dialog,[dialog,root] {
        auto* picker = new QFileDialog(dialog,QStringLiteral("选择项目根目录"),root->text());
        picker->setAttribute(Qt::WA_DeleteOnClose);
        picker->setFileMode(QFileDialog::Directory);
        picker->setOption(QFileDialog::ShowDirsOnly);
        picker->setOption(QFileDialog::DontResolveSymlinks);
        QObject::connect(picker,&QFileDialog::fileSelected,root,&QLineEdit::setText);
        picker->open();
    });
    connect(cancel,&QPushButton::clicked,dialog,&QDialog::reject);
    connect(save,&QPushButton::clicked,dialog,[this,dialog,root,name,error] {
        if (sessions_.Snapshot().value("creatingThread").toBool()) {
            error->setText(QStringLiteral("请等新会话创建完成后再添加项目。"));
            return;
        }
        QString message;
        if (!projects_.OpenProject(root->text(),message)) { error->setText(message); return; }
        const auto title = name->text().trimmed();
        if (!title.isEmpty() && !projects_.RenameProject(projects_.ActiveProjectId(), title, message)) {
            error->setText(QStringLiteral("已添加项目，名称未保存。") + message);
            return;
        }
        search_->clear();
        dialog->accept();
    });
    dialog->resize(528, dialog->sizeHint().height());
    dialog->open();
}

void Workspace::editThread(bool deleting) {
    const auto project = projectId_, id = threadId_, title = selectedTitle_;
    const auto allowed = [this,project,id,deleting,title] {
        const auto state = sessions_.Snapshot();
        if (project != projectId_ || id.isEmpty() || id != threadId_ || !current(state)) return false;
        for (const auto& value : state.value("threads").toArray()) {
            const auto row = value.toObject();
            if (row.value("id") == id)
                return !row.value("operationPending").toBool() &&
                    row.value(deleting ? "canDelete" : "canRename").toBool() &&
                    row.value("title").toString().simplified() == title;
        }
        return false;
    };
    if (!allowed()) { schedule(); return; }
    if (!deleting) {
        auto* dialog = new QInputDialog(this);
        dialog->setObjectName("renameThreadDialog");
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->setWindowTitle(QStringLiteral("重命名会话"));
        dialog->setLabelText(QStringLiteral("会话名称"));
        dialog->setTextValue(title);
        dialog->setOkButtonText(QStringLiteral("保存"));
        dialog->setCancelButtonText(QStringLiteral("取消"));
        connect(dialog,&QInputDialog::textValueSelected,this,[this,id,allowed](const QString& text) {
            if (allowed()) sessions_.RenameThread(id,text);
            else warn(this,QStringLiteral("会话状态已变化，请重新选择。"));
        });
        dialog->open();
        return;
    }
    auto* box = new QMessageBox(QMessageBox::Warning,QStringLiteral("删除会话"),{},
                                QMessageBox::Yes | QMessageBox::Cancel,this);
    box->setObjectName("deleteThreadDialog");
    box->setTextFormat(Qt::PlainText);
    box->setText(QStringLiteral("删除会话“%1”及其委派的 Agent？").arg(title));
    box->setInformativeText(QStringLiteral("将删除原生会话记录，无法撤销。项目文件不会删除。"));
    box->setDetailedText(QStringLiteral("会话标识 · ") + id);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setDefaultButton(QMessageBox::Cancel);
    box->button(QMessageBox::Yes)->setText(QStringLiteral("删除会话"));
    box->button(QMessageBox::Cancel)->setText(QStringLiteral("取消"));
    connect(box,&QDialog::finished,this,[this,id,allowed](int decision) {
        if (decision != QMessageBox::Yes) return;
        if (allowed()) sessions_.DeleteThread(id);
        else warn(this,QStringLiteral("会话状态已变化，请先核对任务和审批。"));
    });
    box->open();
}

void Workspace::renameProject() {
    for (const auto& project : projects_.Projects()) {
        if (project.id != projectId_) continue;
        auto* dialog = new QInputDialog(this);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->setObjectName("renameProjectDialog");
        dialog->setWindowTitle(QStringLiteral("重命名项目"));
        dialog->setLabelText(QStringLiteral("项目名称"));
        dialog->setTextValue(project.name);
        dialog->setOkButtonText(QStringLiteral("保存"));
        dialog->setCancelButtonText(QStringLiteral("取消"));
        connect(dialog,&QInputDialog::textValueSelected,this,[this,id=project.id](const QString& text) {
            QString error;
            if (!projects_.RenameProject(id,text,error)) warn(this,error);
        });
        dialog->open();
        break;
    }
}

bool Workspace::canRemoveProject(const QJsonObject& state) const {
    return !projectId_.isEmpty() && current(state) && !state.value("creatingThread").toBool()
        && state.value("canRemoveProject").toBool();
}

void Workspace::removeProject() {
    if (!canRemoveProject(sessions_.Snapshot())) { schedule(); return; }
    for (const auto& project : projects_.Projects()) {
        if (project.id != projectId_) continue;
        auto* box = new QMessageBox(QMessageBox::Question,QStringLiteral("删除项目"),{},
                                    QMessageBox::Yes | QMessageBox::Cancel,this);
        box->setObjectName("removeProjectDialog");
        box->setTextFormat(Qt::PlainText);
        box->setText(QStringLiteral("从工作台移除“%1”？\n项目目录和原生会话文件会保留。").arg(project.name));
        box->setInformativeText(QDir::toNativeSeparators(project.path));
        box->setAttribute(Qt::WA_DeleteOnClose);
        box->button(QMessageBox::Yes)->setText(QStringLiteral("移除"));
        box->button(QMessageBox::Cancel)->setText(QStringLiteral("取消"));
        box->setDefaultButton(QMessageBox::Cancel);
        connect(box,&QDialog::finished,this,[this,id=project.id](int decision) {
            if (decision != QMessageBox::Yes) return;
            if (id != projectId_ || !canRemoveProject(sessions_.Snapshot())) {
                warn(this,QStringLiteral("项目状态已变化，请先处理进行中的任务或审批。"));
                return;
            }
            QString error;
            if (!projects_.RemoveProject(id,error)) warn(this,error);
            else {
                drafts_.removeIf([&](auto it) { return it.key().first == id; });
                threadId_.clear();
                input_->clear();
            }
        });
        box->open();
        break;
    }
}
