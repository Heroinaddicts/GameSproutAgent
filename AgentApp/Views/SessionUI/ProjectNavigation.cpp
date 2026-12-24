#include "Workspace.h"
#include "IProjectModule.h"
#include "IModelSettings.h"
#include "ISessionModule.h"
#include "Widgets.h"
#include "InputComposition.h"
#include "Transcript.h"

#include <QAction>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QKeyEvent>
#include <QListWidget>
#include <QMessageBox>
#include <QMenu>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QScrollBar>
#include <QSet>
#include <QShortcut>
#include <QSignalBlocker>
#include <QSplitter>
#include <QTimer>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>
#include <QVBoxLayout>

using namespace UiParts;

namespace {
// Splice a disappearing group once, keeping the actual surviving nodes. In
// particular, do not move each surviving sibling to cover a removed prefix.
void detachRows(QTreeWidgetItem* parent, const QSet<QTreeWidgetItem*>& rows) {
    if (rows.isEmpty()) return;
    if (rows.size() == 1) {
        parent->takeChild(parent->indexOfChild(*rows.cbegin()));
        return;
    }
    auto kept = parent->takeChildren();
    kept.removeIf([&](QTreeWidgetItem* item) { return rows.contains(item); });
    if (!kept.isEmpty()) parent->addChildren(kept);
}

class NavigationTree final : public QTreeWidget {
    void mousePressEvent(QMouseEvent* event) override {
        // QAbstractItemView otherwise selects the row before the context menu opens.
        if (event->button() == Qt::RightButton) {
            event->accept();
            return;
        }
        QTreeWidget::mousePressEvent(event);
    }
    void mouseReleaseEvent(QMouseEvent* event) override {
        if (event->button() == Qt::RightButton) {
            event->accept();
            return;
        }
        QTreeWidget::mouseReleaseEvent(event);
    }
    void keyPressEvent(QKeyEvent* event) override {
        if (event->key() == Qt::Key_Menu ||
            (event->key() == Qt::Key_F10 && event->modifiers() == Qt::ShiftModifier)) {
            if (auto* item = currentItem(); item && !item->isHidden()) {
                scrollToItem(item);
                emit customContextMenuRequested(visualItemRect(item).center());
            }
            event->accept();
            return;
        }
        QTreeWidget::keyPressEvent(event);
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
    tree_ = new NavigationTree;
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
    connect(tree_, &QTreeWidget::currentItemChanged, this, [this](QTreeWidgetItem* item, QTreeWidgetItem* previous) {
        if (!item) return;
        const auto state = sessions_.Snapshot();
        if (!canNavigate(state)) {
            const QSignalBlocker lock(tree_);
            tree_->setCurrentItem(previous);
            return;
        }
        const auto id = item->data(0, Qt::UserRole).toString();
        if (item->parent()) {
            if (projects_.ActiveProjectId() == projectId_ && id != state.value("threadId").toString())
                sessions_.SelectThread(id);
        } else {
            // Leave keyboard focus on the project row until the menu can be opened.
            if (id == projects_.ActiveProjectId()) return;
            QString error;
            if (!projects_.SelectProject(id, error)) warn(this, error);
        }
        projectsChanged_ = true;
        schedule();
    });
    const auto expansion = [this](QTreeWidgetItem* item) {
        if (!search_->text().isEmpty()) return;
        const auto id = item->data(0,Qt::UserRole).toString();
        auto& folded = item->parent() ? collapsedThreads_[treeProject_] : collapsedProjects_;
        if (item->isExpanded()) folded.remove(id);
        else folded.insert(id);
    };
    connect(tree_,&QTreeWidget::itemCollapsed,this,expansion);
    connect(tree_,&QTreeWidget::itemExpanded,this,expansion);
    // Keep the actions alive so asynchronous list/resume checks also update an open menu.
    auto* projectMenu = new QMenu(tree_);
    auto* threadMenu = new QMenu(tree_);
    projectMenu->setObjectName("projectMenu");
    threadMenu->setObjectName("threadMenu");
    projectMenu->setToolTipsVisible(true);
    threadMenu->setToolTipsVisible(true);
    const auto action = [this,projectMenu](QMenu* menu, const char* name, const QString& title, auto invoke) {
        auto* item = menu->addAction(title);
        item->setObjectName(name);
        connect(item,&QAction::triggered,this,[this,project=menu == projectMenu,invoke,item] {
            const auto state = sessions_.Snapshot();
            if (!canNavigate(state) || (state.value("rootUnavailable").toBool() && item != remove_) ||
                menuTarget_.isEmpty() || menuProject_ != projectId_ || !current(state) ||
                (project && menuTarget_ != projectId_) || (item == terminals_ && menuTarget_ != threadId_)) {
                schedule();
                return;
            }
            invoke();
        });
        return item;
    };
    create_ = action(projectMenu,"newThreadAction",QStringLiteral("新建会话"),[this] { selectPermission(mode_,true); });
    rename_ = action(projectMenu,"renameProjectAction",QStringLiteral("重命名项目…"),[this] { renameProject(); });
    projectMenu->addSeparator();
    searchHistory_ = action(projectMenu,"searchHistoryAction",QStringLiteral("搜索历史…"),[this] { browseHistory(false); });
    archivedThreads_ = action(projectMenu,"archivedThreadsAction",QStringLiteral("已归档会话…"),[this] { browseHistory(true); });
    projectMenu->addSeparator();
    permissions_ = action(projectMenu,"permissionProfilesAction",QStringLiteral("权限配置…"),[this] { showCatalog(Catalog::Permissions); });
    manageSkills_ = action(projectMenu,"manageSkillsAction",QStringLiteral("管理技能…"),[this] { showCatalog(Catalog::Skills); });
    projectMenu->addSeparator();
    remove_ = action(projectMenu,"removeProjectAction",QStringLiteral("删除项目…"),[this] { removeProject(); });

    renameThread_ = action(threadMenu,"renameThreadAction",QStringLiteral("重命名会话…"),[this] { editThread(false); });
    markRead_ = action(threadMenu,"markThreadReadAction",QStringLiteral("标为已读"),[this] { setReadState(); });
    terminals_ = action(threadMenu,"backgroundTerminalsAction",QStringLiteral("后台终端…"),[this] { showCatalog(Catalog::Terminals); });
    threadMenu->addSeparator();
    fork_ = action(threadMenu,"forkThreadAction",QStringLiteral("创建分支…"),[this] { threadHistoryAction("fork"); });
    compactThread_ = action(threadMenu,"compactThreadAction",QStringLiteral("压缩上下文…"),[this] { threadHistoryAction("compact"); });
    archive_ = action(threadMenu,"archiveThreadAction",QStringLiteral("归档会话…"),[this] { threadHistoryAction("archive"); });
    threadMenu->addSeparator();
    deleteThread_ = action(threadMenu,"deleteThreadAction",QStringLiteral("删除会话…"),[this] { editThread(true); });

    const auto popup = [this,projectMenu,threadMenu](QPoint point) {
        if (!canNavigate(sessions_.Snapshot())) return;
        auto* item = tree_->itemAt(point);
        if (!item) return;
        const auto id = item->data(0,Qt::UserRole).toString();
        const auto kind = item->data(0,Qt::UserRole+1).toString();
        if (kind != "project" && kind != "thread") return;
        const bool project = kind == "project";
        if (project) {
            tree_->setCurrentItem(item);
        } else {
            const auto row = threadRow(id);
            if (row.isEmpty()) return;
            menuTitle_ = row.value("title").toString().simplified();
            menuReadRevision_ = row.value("readRevision").toString();
            menuUnread_ = row.value("unread").toBool();
            markRead_->setText(menuUnread_ ? QStringLiteral("标为已读") : QStringLiteral("标为未读"));
        }
        menuTarget_ = id;
        menuProject_ = projects_.ActiveProjectId();
        threadPopup_ = !project;
        render();
        if (project && id != projectId_) return;
        (project ? projectMenu : threadMenu)->popup(tree_->viewport()->mapToGlobal(point));
    };
    tree_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(tree_,&QTreeWidget::customContextMenuRequested,this,popup);
    connect(threadMenu,&QMenu::aboutToHide,this,[this] {
        threadPopup_ = false;
        schedule();
    });
    connect(projectMenu,&QMenu::aboutToHide,this,[this] {
        if (threadId_.isEmpty()) return;
        projectsChanged_ = true;
        schedule();
    });
}

void Workspace::setReadState() {
    const auto state = sessions_.Snapshot();
    if (!current(state) || menuReadRevision_.isEmpty()) return;
    for (const auto& value : state.value("threads").toArray()) {
        const auto row = value.toObject();
        if (row.value("id") != menuTarget_ || !row.value("canSetRead").toBool() ||
            row.value("readRevision") != menuReadRevision_ || row.value("unread").toBool() != menuUnread_) continue;
        markRead_->setEnabled(false);
        const QJsonObject op{{"type",menuUnread_ ? "read" : "unread"}};
        sessions_.NativeAction("thread/readState/update",{{"threadId",menuTarget_},{"operation",op},
            {"expectedRevision",menuReadRevision_}},
            [self=QPointer<Workspace>(this),project=projectId_,thread=threadId_,title=menuTitle_](QJsonObject,QString error) {
                if (!self || error.isEmpty() || !self->sessionSubscription_ || self->projectId_ != project ||
                    self->threadId_ != thread || !self->current(self->sessions_.Snapshot())) return;
                warn(self,QStringLiteral("未能更新“%1”的阅读状态。\n%2").arg(title,error));
            });
        return;
    }
    warn(this,QStringLiteral("阅读状态已变化，请重新打开会话菜单。"));
    schedule();
}

void Workspace::threadHistoryAction(const QString& action) {
    const auto project = projectId_, id = menuTarget_, title = menuTitle_;
    const auto capability = action == "archive" ? "canArchive" : action == "fork" ? "canFork" : "canCompact";
    const auto eligible = [this,capability,project,id,title,source=threadId_] {
        const auto state = sessions_.Snapshot();
        if (!canNavigate(state) || project != projectId_ || source != threadId_ ||
            id.isEmpty() || !current(state)) return false;
        for (const auto& entry : state.value("threads").toArray()) {
            const auto row = entry.toObject();
            if (row.value("id") == id)
                return row.value(capability).toBool() && !row.value("isSubAgent").toBool() &&
                    row.value("title").toString().simplified() == title;
        }
        return false;
    };
    if (!eligible()) { schedule(); return; }
    const bool fork = action == "fork", archive = action == "archive";
    const auto verb = fork ? QStringLiteral("创建分支") :
                      archive ? QStringLiteral("归档会话") : QStringLiteral("压缩上下文");
    auto* box = new QMessageBox(QMessageBox::Question,verb,{},QMessageBox::Yes | QMessageBox::Cancel,this);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setObjectName(action + "ThreadDialog");
    box->setTextFormat(Qt::PlainText);
    box->setText(QStringLiteral("%1 · %2").arg(verb,title));
    box->setInformativeText(fork ? QStringLiteral("从此会话的历史创建独立会话，原会话保留。") :
        archive ? QStringLiteral("会话将从项目树中移除，可在项目的“已归档会话”中恢复。") :
        QStringLiteral("Codex 将压缩当前上下文，可能调用模型并产生费用。"));
    box->button(QMessageBox::Yes)->setText(verb);
    box->button(QMessageBox::Cancel)->setText(QStringLiteral("取消"));
    box->setDefaultButton(QMessageBox::Cancel);
    connect(box,&QDialog::finished,this,[this,eligible,project,id,action](int decision) {
        if (decision != QMessageBox::Yes) return;
        if (!eligible()) { warn(this,QStringLiteral("会话状态已变化，请重新核对。")); return; }
        sessions_.HistoryAction(action,id,[self=QPointer<Workspace>(this),project,source=threadId_](QJsonObject,QString error) {
            if (!self || !self->sessionSubscription_ || self->projects_.ActiveProjectId() != project) return;
            if (!error.isEmpty() && self->threadId_ == source) warn(self,error);
            self->schedule();
        });
        schedule();
    });
    box->open();
}

void Workspace::showSearchHit(const QJsonObject& hit) {
    const auto id = hit.value("threadId").toString();
    if (id.isEmpty() || sessionDialog_) return;
    search_->clear();
    if (id != threadId_) sessions_.SelectThread(id);
    render();
    if (threadId_ != id || !current(sessions_.Snapshot()) || history_->highlightHit(hit)) return;

    // The actual message may be outside the loaded page or Markdown may have
    // changed character positions. Show the native snippet and item together.
    auto* dialog = sessionDialog("searchHitDialog",QStringLiteral("搜索命中 · ") + selectedTitle_);
    auto* layout = new QVBoxLayout(dialog);
    auto* excerpt = new QPlainTextEdit;
    excerpt->setObjectName("searchHitSnippet");
    excerpt->setAccessibleName(QStringLiteral("命中片段"));
    excerpt->setPlainText(hit.value("snippet").toString());
    excerpt->setReadOnly(true);
    excerpt->setMaximumHeight(100);
    layout->addWidget(excerpt);
    auto cursor = excerpt->textCursor();
    const auto range = hit.value("snippetMatchRange").toObject();
    cursor.setPosition(range["start"].toInt());
    cursor.setPosition(range["end"].toInt(),QTextCursor::KeepAnchor);
    excerpt->setTextCursor(cursor);
    layout->addWidget(label("sectionTitle",hit["role"] == "user" ? QStringLiteral("你的消息") : QStringLiteral("助手回复")));
    auto* text = new QPlainTextEdit;
    text->setObjectName("searchHitMessage");
    text->setReadOnly(true);
    text->setPlainText(hit["text"].toString());
    layout->addWidget(text,1);
    auto* close = button("closeSearchHit",QStringLiteral("关闭"));
    layout->addWidget(close,0,Qt::AlignRight);
    connect(close,&QPushButton::clicked,dialog,&QDialog::accept);
    dialog->resize(560,410);
    dialog->open();
    excerpt->setFocus();
}

void Workspace::browseHistory(bool archived) {
    const auto snapshot = sessions_.Snapshot();
    if (projectPending_ || !projects_.ProjectsReady() || projectId_.isEmpty() ||
        !current(snapshot) || !snapshot.value(archived ? "canListArchived" : "canSearch").toBool() ||
        (historyDialog_ && historyDialog_->isVisible())) return;
    auto* dialog = new QDialog(this);
    historyDialog_ = dialog;
    dialog->setObjectName("projectHistoryDialog");
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(archived ? QStringLiteral("已归档会话") : QStringLiteral("搜索历史"));
    auto* layout = new QVBoxLayout(dialog);
    layout->setContentsMargins(18,16,18,16);
    layout->setSpacing(10);
    for (const auto& project : projects_.Projects()) if (project.id == projectId_) {
        auto* title = label("agentTitle",project.name);
        title->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
        layout->addWidget(title);
        break;
    }
    auto* query = field("historySearchText",QStringLiteral("搜索当前项目的历史会话"));
    new InputComposition(query);
    auto* search = button("historySearchButton",QStringLiteral("搜索"));
    auto* row = new QHBoxLayout;
    auto* scope = choices("historySearchScope",QStringLiteral("搜索范围"));
    scope->setMinimumWidth(85);
    scope->addItems({QStringLiteral("标题"),QStringLiteral("正文")});
    scope->setVisible(!archived);
    row->addWidget(scope);
    row->addWidget(query,1);
    row->addWidget(search);
    layout->addLayout(row);
    query->setVisible(!archived);
    search->setVisible(!archived);
    auto* results = new QListWidget;
    results->setObjectName("historyResults");
    results->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    results->setTextElideMode(Qt::ElideRight);
    layout->addWidget(results,1);
    auto* status = label("historyStatus",QStringLiteral("输入关键词后按回车搜索。"));
    status->setWordWrap(true);
    layout->addWidget(status);
    auto* buttons = new QHBoxLayout;
    auto* more = button("moreHistoryResults",QStringLiteral("继续搜索"));
    more->hide();
    buttons->addWidget(more);
    auto* close = button("closeHistoryButton",QStringLiteral("关闭"));
    auto* open = button("openHistoryButton",archived ? QStringLiteral("恢复会话") : QStringLiteral("打开会话"),true);
    buttons->addStretch();
    buttons->addWidget(close);
    buttons->addWidget(open);
    layout->addLayout(buttons);
    open->setEnabled(false);
    search->setEnabled(false);
    connect(close,&QPushButton::clicked,dialog,&QDialog::reject);
    const auto reset = [results,more] {
        more->hide();
        more->setProperty("nextCursor",QString{});
        results->clear();
    };
    connect(query,&QLineEdit::textChanged,dialog,[reset,search,status](const QString& term) {
        reset();
        search->setEnabled(!term.trimmed().isEmpty());
        status->setText(QStringLiteral("输入关键词后按回车搜索。"));
    });
    connect(scope,&QComboBox::currentIndexChanged,dialog,[reset,status] {
        reset();
        status->setText(QStringLiteral("搜索范围已变更，请重新搜索。"));
    });
    connect(results,&QListWidget::currentRowChanged,dialog,[open](int index) { open->setEnabled(index >= 0); });
    const auto valid = [self=QPointer<Workspace>(this),guard=QPointer<QDialog>(dialog),project=projectId_] {
        return self && guard && guard->isVisible() && self->historyDialog_ == guard &&
            self->projects_.ActiveProjectId() == project && self->projectId_ == project;
    };
    const auto load = [this,valid,query,scope,search,status,results,archived,more,open,reset](bool append) {
        const auto term = query->text().trimmed();
        if (!valid() || !query->isEnabled() || (!archived && term.isEmpty())) return;
        const bool body = !archived && scope->currentIndex() == 1;
        const auto cursor = more->property("nextCursor").toString();
        if (append && (!body || cursor.isEmpty())) return;
        if (!append) reset();
        more->hide();
        more->setProperty("nextCursor",QString{});
        query->setEnabled(false);
        scope->setEnabled(false);
        search->setEnabled(false);
        open->setEnabled(false);
        results->setEnabled(false);
        status->setText(QStringLiteral("正在查询 Codex…"));
        const auto done = [valid,query,scope,search,status,results,archived,body,more,open,term](const QJsonObject& reply,const QString& error) {
                if (!valid()) return;
                query->setEnabled(true);
                scope->setEnabled(true);
                search->setEnabled(!query->text().trimmed().isEmpty());
                results->setEnabled(true);
                open->setEnabled(results->currentRow() >= 0);
                if (query->text().trimmed() != term || body != (scope->currentIndex() == 1)) return;
                if (!error.isEmpty()) { status->setText(error); return; }
                for (const auto& value : reply.value("data").toArray()) {
                    const auto row = value.toObject();
                    const auto id = row.value("id").toString();
                    if (id.isEmpty()) continue;
                    const auto title = row.value("title").toString().simplified();
                    auto caption = title.isEmpty() || title == id ? QStringLiteral("新会话") : title;
                    const auto snippet = row.value("snippet").toString();
                    if (body && !snippet.isEmpty()) caption += "\n" + snippet;
                    auto* item = new QListWidgetItem(caption,results);
                    item->setData(Qt::UserRole,id);
                    if (body) item->setData(Qt::UserRole+1,row);
                    item->setToolTip(caption.toHtmlEscaped());
                }
                const auto next = body ? reply.value("nextCursor").toString() : QString{};
                more->setProperty("nextCursor",next);
                more->setVisible(!next.isEmpty());
                status->setText(!next.isEmpty() ? QStringLiteral("仅覆盖部分历史，已找到 %1 条。可继续搜索。").arg(results->count()) :
                    reply.value("partial").toBool() ? QStringLiteral("部分内容未能核对，结果可能不完整。") :
                    results->count() ? (body ? QStringLiteral("%1 条匹配记录") : QStringLiteral("共 %1 个会话")).arg(results->count()) :
                    archived ? QStringLiteral("当前项目没有已归档会话。") : QStringLiteral("未找到匹配的会话。"));
        };
        if (body) {
            QJsonObject params{{"searchTerm",term}};
            if (append) params["cursor"] = cursor;
            sessions_.NativeAction("thread/searchOccurrences",params,done);
        } else sessions_.HistoryAction(archived ? "archived" : "search",term,done);
    };
    connect(query,&QLineEdit::returnPressed,dialog,[load] { load(false); });
    connect(search,&QPushButton::clicked,dialog,[load] { load(false); });
    connect(more,&QPushButton::clicked,dialog,[load] { load(true); });
    connect(open,&QPushButton::clicked,dialog,[this,dialog,valid,results,status,open,archived,scope,query,more,search] {
        const auto state = sessions_.Snapshot();
        if (!valid() || !results->currentItem() || !current(state) || !canNavigate(state)) return;
        const auto id = results->currentItem()->data(Qt::UserRole).toString();
        if (!archived && scope->currentIndex() == 1) {
            const auto hit = results->currentItem()->data(Qt::UserRole+1).toJsonObject();
            if (hit["hitId"].toString().isEmpty() || hit["id"] != id) return;
            const auto enable = [results,open,scope,query,more,search](bool enabled) {
                results->setEnabled(enabled);
                open->setEnabled(enabled && results->currentItem());
                scope->setEnabled(enabled);
                query->setEnabled(enabled);
                more->setEnabled(enabled);
                search->setEnabled(enabled);
            };
            enable(false);
            status->setText(QStringLiteral("正在核对命中的会话和消息…"));
            sessions_.NativeAction("thread/turns/list",hit,
                [this,valid,dialog,status,enable,hit,source=threadId_](QJsonObject result,QString error) {
                    if (!valid()) return;
                    enable(true);
                    const auto state = sessions_.Snapshot();
                    if (!current(state) || source != threadId_ || !canNavigate(state) ||
                        !state["ready"].toBool() || state["rootUnavailable"].toBool()) {
                        dialog->reject();
                        return;
                    }
                    if (!error.isEmpty()) { status->setText(error); return; }
                    const auto range = result.value("snippetMatchRange").toObject();
                    const int a = range["start"].toInt(-1), b = range["end"].toInt(-1);
                    if (result.value("threadId") != hit["id"] || result.value("turnId") != hit["turnId"] ||
                        result.value("itemId") != hit["itemId"] || result.value("snippet") != hit["snippet"] ||
                        result.value("snippetMatchRange") != hit["snippetMatchRange"] ||
                        a < 0 || a >= b || b > result.value("snippet").toString().size()) {
                        status->setText(QStringLiteral("无法核对命中位置，请重新搜索。"));
                        return;
                    }
                    dialog->accept();
                    showSearchHit(result);
                });
            return;
        }
        if (!archived) {
            search_->clear();
            dialog->accept();
            if (id != threadId_) sessions_.SelectThread(id);
            schedule();
            return;
        }
        results->setEnabled(false);
        open->setEnabled(false);
        status->setText(QStringLiteral("正在恢复会话…"));
        sessions_.HistoryAction("unarchive",id,[valid,results,dialog,status,open](QJsonObject,QString error) {
            if (!valid()) return;
            if (error.isEmpty()) { dialog->accept(); return; }
            results->setEnabled(true);
            open->setEnabled(true);
            status->setText(error);
        });
    });
    dialog->resize(490,375);
    dialog->open();
    if (archived) load(false);
}

void Workspace::updateTree(bool creating) {
    const QSignalBlocker lock(tree_);
    const int y = tree_->verticalScrollBar()->value();
    const auto* prior = tree_->currentItem();
    const auto selectedId = creating && prior && prior->parent() ? prior->data(0,Qt::UserRole).toString() : threadId_;
    bool refilter = false;
    if (treeProject_ != projectId_) {
        if (auto* old = projectNodes_.value(treeProject_)) qDeleteAll(old->takeChildren());
        threadNodes_.clear();
        treeProject_ = projectId_;
        refilter = true;
    }
    const auto listing = projects_.Projects();
    QSet<QString> projects;
    for (const auto& project : listing) projects.insert(project.id);
    QSet<QTreeWidgetItem*> removed;
    for (auto it=projectNodes_.begin(); it!=projectNodes_.end();) {
        if (projects.contains(it.key())) { ++it; continue; }
        if (it.key() == treeProject_) threadNodes_.clear();
        removed.insert(it.value());
        it = projectNodes_.erase(it);
        refilter = true;
    }
    detachRows(tree_->invisibleRootItem(),removed);
    qDeleteAll(removed);
    int at = 0;
    for (const auto& project : listing) {
        auto*& root = projectNodes_[project.id];
        if (!root) {
            root = new QTreeWidgetItem;
            root->setData(0, Qt::UserRole, project.id);
            root->setData(0, Qt::UserRole + 1, "project");
            root->setIcon(0, QIcon(":/workbench/folder.svg"));
            auto font = tree_->font();
            font.setBold(true);
            root->setFont(0,font);
        }
        if (root->text(0) != project.name) {
            root->setText(0,project.name);
            refilter = true;
        }
        const auto hint = (project.name + "\n" + QDir::toNativeSeparators(project.path)).toHtmlEscaped();
        if (root->toolTip(0) != hint) root->setToolTip(0,hint);
        if (tree_->topLevelItem(at) != root) {
            if (root->treeWidget()) tree_->takeTopLevelItem(tree_->indexOfTopLevelItem(root));
            tree_->insertTopLevelItem(at,root);
            refilter = true;
        }
        ++at;
    }
    if (projects_.ProjectsReady()) {
        collapsedProjects_.intersect(projects);
        collapsedThreads_.removeIf([&](auto it) { return !projects.contains(it.key()); });
    }
    auto* active = projectNodes_.value(projectId_);
    runningAgents_ = waitingAgents_ = 0;
    if (active) {
        auto& map = threadNodes_;
        QHash<QString,QString> parents;
        QSet<QString> running;
        QList<std::pair<QTreeWidgetItem*,QString>> statusUpdates;
        for (const auto& value : std::as_const(threads_)) {
            const auto thread = value.toObject();
            const auto id = thread.value("id").toString();
            if (id.isEmpty()) continue;
            const bool child = thread.value("isSubAgent").toBool();
            if (child) {
                parents.insert(id,thread.value("parentThreadId").toString());
                if (thread.value("status") == "active") running.insert(id);
            }
            auto*& row = map[id];
            if (!row) {
                row = new QTreeWidgetItem;
                row->setData(0,Qt::UserRole,id);
                row->setForeground(1,QBrush(QColor("#297553")));
            }
            const auto kind = child ? QStringLiteral("agent") : QStringLiteral("thread");
            const auto name = thread.value("title").toString().simplified();
            const auto title = name.isEmpty() || name == id ? (child ? QStringLiteral("Agent") : QStringLiteral("新会话")) : name;
            if (row->data(0,Qt::UserRole+1) != kind || row->text(0) != title) {
                if (row->data(0,Qt::UserRole+1) != kind) {
                    row->setData(0,Qt::UserRole+1,kind);
                    row->setIcon(0,QIcon(child ? ":/workbench/agent.svg" : ":/workbench/session.svg"));
                }
                row->setText(0,title);
                row->setToolTip(0,(title + "\n" + id + (child ? QStringLiteral("\nAgent · 只读") : QString{})).toHtmlEscaped());
                if (!search_->text().isEmpty()) refilter = true;
            }
            const bool unread = thread.value("unread").toBool();
            if (row->font(0).bold() != unread) {
                auto font = tree_->font();
                font.setBold(unread);
                row->setFont(0,font);
            }
            auto status = waiting_.contains(id) ? activityLabel(waiting_.value(id),true) :
                thread.value("operationPending").toBool() ? QStringLiteral("处理中") : threadState(thread.value("status").toString());
            if (unread && status.isEmpty()) status = QStringLiteral("未读");
            if (row->text(1) == status) continue;
            if (row->treeWidget()) statusUpdates.emplaceBack(row,std::move(status));
            else row->setText(1,status);
        }
        if (!statusUpdates.isEmpty()) {
            // Each attached item's dataChanged can synchronously measure the
            // entire column. Keep all notifications, but size the final batch once.
            auto* header = tree_->header();
            const auto mode = header->sectionResizeMode(1);
            const bool batch = statusUpdates.size() > 1 && mode == QHeaderView::ResizeToContents;
            if (batch) header->setSectionResizeMode(1,QHeaderView::Fixed);
            for (const auto& [row,status] : std::as_const(statusUpdates)) row->setText(1,status);
            if (batch) header->setSectionResizeMode(1,mode);
        }
        // Detach surviving children first. Parents can arrive after their
        // children, change identity or disappear in the same native page.
        const auto parentFor = [&](const QString& id) {
            const auto parent = parents.value(id);
            return threadIndices_.contains(parent) ? map.value(parent,active) : active;
        };
        QList<QTreeWidgetItem*> retired;
        QHash<QTreeWidgetItem*,QSet<QTreeWidgetItem*>> detach;
        for (auto it=map.begin(); it!=map.end();) {
            auto* row = it.value();
            const bool gone = !threadIndices_.contains(it.key());
            auto* parent = row->parent();
            if (parent && (gone || parent != parentFor(it.key()))) {
                detach[parent].insert(row);
                refilter = true;
            }
            if (!gone) { ++it; continue; }
            retired.append(row);
            it = map.erase(it);
        }
        for (auto it=detach.cbegin(); it!=detach.cend(); ++it) detachRows(it.key(),it.value());
        qDeleteAll(retired);
        QHash<QTreeWidgetItem*,int> next;
        for (const auto& value : std::as_const(threads_)) {
            const auto id = value.toObject().value("id").toString();
            auto* row = map.value(id);
            if (!row) continue;
            auto* parent = parentFor(id);
            if (parent != row->parent()) {
                for (auto* p=parent; p; p=p->parent()) {
                    if (p == row) { parent = active; break; }
                }
            }
            const auto index = next[parent]++;
            if (parent->child(index) == row) continue;
            if (auto* old = row->parent()) old->takeChild(old->indexOfChild(row));
            parent->insertChild(index,row);
            refilter = true;
        }
        // Count only actual descendants of this thread, even in collapsed branches.
        if (auto* selected = map.value(threadId_)) {
            QList<QTreeWidgetItem*> pending{selected};
            while (!pending.isEmpty()) {
                auto* parent = pending.takeLast();
                for (int i = 0; i < parent->childCount(); ++i) {
                    auto* child = parent->child(i);
                    const auto id = child->data(0,Qt::UserRole).toString();
                    if (waiting_.contains(id) && (waiting_.value(id) == Activity::Approval || waiting_.value(id) == Activity::Input))
                        ++waitingAgents_;
                    else if (running.contains(id)) ++runningAgents_;
                    pending.append(child);
                }
            }
        }
        auto* selected = map.value(selectedId,active);
        if (tree_->currentItem() != selected) tree_->setCurrentItem(selected);
    }
    if (refilter) filterTree();
    if (tree_->verticalScrollBar()->value() != y) tree_->verticalScrollBar()->setValue(y);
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
            if (!(*it)->childCount()) continue;
            const auto id = (*it)->data(0,Qt::UserRole).toString();
            const bool folded = (*it)->parent() ? collapsedThreads_.value(treeProject_).contains(id)
                                                : collapsedProjects_.contains(id);
            if ((*it)->isExpanded() == folded) (*it)->setExpanded(!folded);
        }
    }
}

void Workspace::startThread(const QString& profile, const QString& permission) {
    const auto state = sessions_.Snapshot();
    if (!canNavigate(state) || !current(state) || state.value("rootUnavailable").toBool()) return;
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
    if (!settings.defaultId.isEmpty()) {
        for (const auto& profile : settings.profiles)
            if (profile.id == settings.defaultId)
                selector->addItem(QStringLiteral("跟随默认 · %1 · %2").arg(profile.name,profile.model),QString{});
    }
    for (const auto& profile : settings.profiles) {
        auto text = profile.name + QStringLiteral(" · ") + profile.model;
        selector->addItem(text,profile.id);
        selector->setItemData(selector->count()-1,text.toHtmlEscaped(),Qt::ToolTipRole);
    }
    selector->setCurrentIndex(selector->findData(preferred));
    selector->setPlaceholderText(QStringLiteral("请选择已核实的服务"));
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
    const auto validate = [this,selector,create,note,description=note->text(),expected=settings.defaultId] {
        AgentModelProfile model;
        QString error;
        const auto id = selector->currentData().toString();
        const bool available = selector->currentIndex() >= 0 && models_.ResolveModelProfile(id,model,error) &&
            (!id.isEmpty() || model.id == expected);
        create->setEnabled(available);
        note->setText(available ? description : error.isEmpty() ? QStringLiteral("请选择已核实的模型服务。") : error);
    };
    connect(selector,&QComboBox::currentIndexChanged,dialog,validate);
    connect(refresh_,&QTimer::timeout,dialog,validate);
    validate();
    connect(cancel,&QPushButton::clicked,dialog,&QDialog::reject);
    connect(create,&QPushButton::clicked,dialog,[this,dialog,selector,mode,project=projectId_,thread=threadId_,validate,create] {
        validate();
        if (!create->isEnabled()) return;
        const auto id = selector->currentData().toString();
        const auto now = sessions_.Snapshot();
        if (project != projectId_ || thread != threadId_ || !current(now) || now.value("rootUnavailable").toBool()) {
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

void Workspace::projectPending(bool pending) {
    projectPending_ = pending;
    projectsChanged_ = true;
    render();
}

void Workspace::openProject() {
    if (!canNavigate(sessions_.Snapshot())) return;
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
        if (!canNavigate(sessions_.Snapshot())) {
            error->setText(QStringLiteral("请等当前操作完成后再添加项目。"));
            return;
        }
        const auto path = QDir::fromNativeSeparators(root->text().trimmed());
        if (path.isEmpty() || !QDir::isAbsolutePath(path) || path.startsWith(':') || path.contains(QChar::Null)) {
            error->setText(QStringLiteral("请选择项目目录或填写本机绝对路径。"));
            root->setFocus();
            return;
        }
        const auto title = name->text().trimmed();
        error->setText(QStringLiteral("正在核对项目和原生会话…"));
        dialog->setEnabled(false);
        projectPending(true);
        projects_.OpenProject(path,title,[self=QPointer<Workspace>(this),form=QPointer<QDialog>(dialog),error](QString reason) {
            if (!self || !self->projectPending_) return;
            self->projectPending(false);
            if (!form) {
                if (!reason.isEmpty()) warn(self,reason);
                return;
            }
            form->setEnabled(true);
            if (!reason.isEmpty()) { error->setText(reason); return; }
            self->search_->clear();
            form->accept();
            const auto id = self->projects_.ActiveProjectId();
            for (const auto& project : self->projects_.Projects()) {
                if (project.id != id || project.rootDriveIdentity.isEmpty()) continue;
                auto* notice = new QMessageBox(QMessageBox::Information,QStringLiteral("映射盘项目已添加"),
                    QStringLiteral("映射盘目录仅支持创建原生项目，不会自动导入同一目录下未分配的历史会话。"),
                    QMessageBox::Ok,self);
                notice->setObjectName("mappedProjectNotice");
                notice->setAttribute(Qt::WA_DeleteOnClose);
                notice->button(QMessageBox::Ok)->setText(QStringLiteral("知道了"));
                notice->open();
                break;
            }
        });
    });
    dialog->resize(528, dialog->sizeHint().height());
    dialog->open();
}

void Workspace::editThread(bool deleting) {
    const auto project = projectId_, id = menuTarget_, title = menuTitle_;
    const auto allowed = [this,project,id,deleting,title,source=threadId_] {
        const auto state = sessions_.Snapshot();
        if (!canNavigate(state) || project != projectId_ || id.isEmpty() || source != threadId_ || !current(state)) return false;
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
            if (projectPending_ || !projects_.ProjectsReady() || id != projects_.ActiveProjectId()) return;
            projectPending(true);
            projects_.RenameProject(id,text.trimmed(),[self=QPointer<Workspace>(this)](QString error) {
                if (!self || !self->projectPending_) return;
                self->projectPending(false);
                if (!error.isEmpty()) warn(self,error);
            });
        });
        dialog->open();
        break;
    }
}

bool Workspace::canRemoveProject(const QJsonObject& state) const {
    return canNavigate(state) && !projectId_.isEmpty() && current(state)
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
        const auto note = project.rootDriveIdentity.isEmpty()
            ? QStringLiteral("重新添加同一目录可找回未分配的会话。")
            : QStringLiteral("映射盘项目重新添加后不会自动导入原会话。");
        box->setText(QStringLiteral("删除项目“%1”？\n保留目录和会话历史。%2").arg(project.name,note));
        box->setInformativeText(QDir::toNativeSeparators(project.path));
        box->setAttribute(Qt::WA_DeleteOnClose);
        box->button(QMessageBox::Yes)->setText(QStringLiteral("删除项目"));
        box->button(QMessageBox::Cancel)->setText(QStringLiteral("取消"));
        box->setDefaultButton(QMessageBox::Cancel);
        connect(box,&QDialog::finished,this,[this,id=project.id](int decision) {
            if (decision != QMessageBox::Yes) return;
            if (id != projectId_ || !canRemoveProject(sessions_.Snapshot())) {
                warn(this,QStringLiteral("项目状态已变化，请先处理进行中的任务或审批。"));
                return;
            }
            projectPending(true);
            projects_.RemoveProject(id,[self=QPointer<Workspace>(this),id](QString error) {
                if (!self || !self->projectPending_) return;
                self->projectPending(false);
                if (!error.isEmpty()) warn(self,error);
                else self->drafts_.removeIf([&](auto it) { return it.key().first == id; });
            });
        });
        box->open();
        break;
    }
}
