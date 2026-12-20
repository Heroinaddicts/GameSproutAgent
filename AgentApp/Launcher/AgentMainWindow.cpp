#include "AgentMainWindow.h"
#include "AgentLauncherApi.h"
#include "IModelSettings.h"
#include "IWorkbenchNavigation.h"
#include "ui_AgentMainWindow.h"

#include <QApplication>
#include <QButtonGroup>
#include <QCloseEvent>
#include <QDockWidget>
#include <QMenu>
#include <QFile>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QResizeEvent>
#include <QStackedWidget>
#include <QToolButton>
#include <QStatusBar>
#include <QShortcut>
#include <QSignalBlocker>
#include <QScreen>
#include <QStyleFactory>
#include <QStyle>
#include <QPalette>
#include <utility>

namespace AgentApp {
namespace {

// Keep project actions reachable when the workbench shares a small screen.
class WorkbenchBar final : public QWidget {
public:
    using QWidget::QWidget;
    QLabel* brand = nullptr;
    QLabel* activeModel = nullptr;
    QPushButton* search = nullptr;
    const QKeySequence searchKey{Qt::CTRL | Qt::Key_K};
    QString searchText() const {
        return QStringLiteral("搜索工作区    %1").arg(searchKey.toString(QKeySequence::NativeText));
    }

protected:
    void resizeEvent(QResizeEvent* event) override {
        QWidget::resizeEvent(event);
        if (!brand || !search || !activeModel) return;
        brand->setVisible(width() >= 1280);
        activeModel->setVisible(width() >= 1024);
        search->setText(width() < 1120 ? QStringLiteral("搜索") : searchText());
    }
};

Qt::DockWidgetArea NativeArea(AgentDockArea area) {
    switch (area) {
    case AgentDockArea::Left:
        return Qt::LeftDockWidgetArea;
    case AgentDockArea::Right:
        return Qt::RightDockWidgetArea;
    case AgentDockArea::Top:
        return Qt::TopDockWidgetArea;
    case AgentDockArea::Bottom:
        return Qt::BottomDockWidgetArea;
    }
    return Qt::NoDockWidgetArea;
}

} // namespace

AgentMainWindow::AgentMainWindow(QWidget* parent) : QMainWindow(parent) {
    Ui::AgentMainWindow ui;
    ui.setupUi(this);
    viewMenu_ = ui.viewMenu;
    const auto screenSize = screen()->availableGeometry().size();
    resize(qMin(1504, screenSize.width() - 36), qMin(920, screenSize.height() - 65));
    QApplication::setStyle(QStyleFactory::create("Fusion"));
    QPalette palette = QApplication::style()->standardPalette();
    palette.setColor(QPalette::Window, QColor("#f7f8f2"));
    palette.setColor(QPalette::Base, QColor("#fffefa"));
    palette.setColor(QPalette::Text, QColor("#20342c"));
    palette.setColor(QPalette::WindowText, QColor("#20342c"));
    palette.setColor(QPalette::ButtonText, QColor("#20342c"));
    palette.setColor(QPalette::Highlight, QColor("#cde5d0"));
    palette.setColor(QPalette::HighlightedText, QColor("#16442c"));
    QApplication::setPalette(palette);
    QFile theme(":/workbench/theme.qss");
    if (theme.open(QIODevice::ReadOnly)) qApp->setStyleSheet(QString::fromUtf8(theme.readAll()));
    setDockOptions(AnimatedDocks | AllowTabbedDocks | AllowNestedDocks);
}

void AgentMainWindow::MountWorkbench(AgentViewApi& api) {
    auto* pages = api.GetAgentView<IWorkbenchNavigation>("SessionUI");
    auto* tree = api.GetAgentView<IWorkspaceTree>("HierarchyUI");
    if (!pages || !tree) return;
    auto* bar = new WorkbenchBar(this);
    bar->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    bar->setObjectName("workbar");
    bar->setFixedHeight(56);
    auto* row = new QHBoxLayout(bar);
    row->setContentsMargins(19, 0, 16, 0);
    row->setSpacing(8);
    auto* logo = new QLabel;
    logo->setPixmap(QIcon(":/workbench/sprout.svg").pixmap(QSize(30, 30), devicePixelRatioF()));
    row->addWidget(logo);
    auto* brand = new QLabel(QStringLiteral("GameSprout <span style='font-weight:400;color:#c3d2c8'>Agent</span>"));
    bar->brand = brand;
    brand->setObjectName("brandName");
    row->addWidget(brand);
    row->addSpacing(14);
    auto* work = new QPushButton(QStringLiteral("工作台"));
    auto* board = new QPushButton(QStringLiteral("工单看板"));
    auto* navigation = new QButtonGroup(bar);
    for (auto* b : {work, board}) {
        b->setCheckable(true);
        b->setFixedHeight(56);
        navigation->addButton(b);
        row->addWidget(b);
    }
    work->setObjectName("workbenchHome");
    board->setObjectName("workbenchBoard");
    work->setChecked(true);
    // Accessibility can toggle a checkable button without emitting clicked.
    connect(navigation, &QButtonGroup::buttonToggled, bar, [pages, board](QAbstractButton* button, bool checked) {
        if (checked) pages->ShowBoard(button == board);
    });
    pages->SetBoardListener([navigation, work, board](bool active) {
        const QSignalBlocker sync(navigation);
        (active ? board : work)->setChecked(true);
    });
    row->addStretch();
    if (auto* settings = api.GetAgentView<IExecutionBar>("ProjectUI")) row->addWidget(settings->ExecutionControl(bar));
    auto* search = new QPushButton(bar->searchText());
    bar->search = search;
    search->setToolTip(bar->searchText());
    search->setObjectName("workspaceSearch");
    row->addWidget(search);
    connect(search, &QPushButton::clicked, bar, [tree] { tree->SearchWorkspace(); });
    auto* keys = new QShortcut(QKeySequence::Find, bar);
    keys->setKeys({QKeySequence::Find, bar->searchKey});
    connect(keys, &QShortcut::activated, bar, [tree] { tree->SearchWorkspace(); });
    row->addSpacing(8);
    const auto* models = api.GetAgentModule<IModelSettings>("ProjectModule");
    auto* currentModel = new QLabel(bar);
    bar->activeModel = currentModel;
    currentModel->setObjectName("activeModelLabel");
    currentModel->setTextFormat(Qt::PlainText);
    const auto active = models ? models->ActiveModel() : AgentModelProfile{};
    if (active.model.isEmpty()) {
        currentModel->setText(QStringLiteral("模型服务不可用"));
        if (models) currentModel->setToolTip(models->ModelSettingsLoadError().toHtmlEscaped());
    } else {
        currentModel->setText(currentModel->fontMetrics().elidedText(QStringLiteral("默认 · %1").arg(active.model), Qt::ElideMiddle, 190));
        const auto description = QStringLiteral("应用默认模型：%1\n服务：%2").arg(active.model, active.name);
        currentModel->setAccessibleDescription(description);
        currentModel->setToolTip(QStringLiteral("<qt>%1</qt>").arg(description.toHtmlEscaped().replace('\n', "<br>")));
    }
    currentModel->setAccessibleName(QStringLiteral("当前模型"));
    row->addWidget(currentModel);
    auto* settingsButton = new QToolButton(bar);
    settingsButton->setObjectName("workbenchSettings");
    settingsButton->setText(QStringLiteral("设置"));
    auto* settingsMenu = new QMenu(settingsButton);
    auto* modelAction = settingsMenu->addAction(QStringLiteral("模型服务"));
    modelAction->setObjectName("openModelSettings");
    auto* modelPage = api.GetAgentView<IModelSettingsPage>("ProjectUI");
    modelAction->setEnabled(models && modelPage);
    if (modelPage) connect(modelAction, &QAction::triggered, bar, [modelPage] { modelPage->OpenModelSettings(); });
    settingsButton->setMenu(settingsMenu);
    settingsButton->setPopupMode(QToolButton::InstantPopup);
    row->addWidget(settingsButton);
    auto* menu = new QToolButton;
    menu->setText(QStringLiteral("视图"));
    viewMenu_->setParent(bar, Qt::Popup);
    viewMenu_->hide();
    menu->setMenu(viewMenu_);
    menu->setPopupMode(QToolButton::InstantPopup);
    row->addWidget(menu);
    setMenuWidget(bar);
    if (auto* nav = docks_.value("HierarchyUI")) resizeDocks({nav}, {285}, Qt::Horizontal);
    if (auto* stack = qobject_cast<QStackedWidget*>(centralWidget())) {
        connect(stack, &QStackedWidget::currentChanged, this, &AgentMainWindow::UpdateTraceDocks);
        for (auto* dock : std::as_const(docks_)) {
            connect(dock, &QDockWidget::visibilityChanged, this, &AgentMainWindow::UpdateTraceDocks);
        }
        stack->installEventFilter(this);
    }
    statusBar()->setSizeGripEnabled(false);
    statusBar()->showMessage(QStringLiteral("  GameSprout Agent   /   本地工作区"));
}

void AgentMainWindow::UpdateTraceDocks() {
    auto* nav = docks_.value("HierarchyUI");
    auto* detail = docks_.value("AgentInspectorUI");
    auto* stack = qobject_cast<QStackedWidget*>(centralWidget());
    if (!nav || !detail || !stack || nav->isFloating() || detail->isFloating() ||
        dockWidgetArea(nav) != Qt::LeftDockWidgetArea || dockWidgetArea(detail) != Qt::RightDockWidgetArea)
        return;

    bool trace = nav->isVisible() && detail->isVisible() && stack->currentWidget() &&
                 stack->currentWidget()->objectName() == "traceWorkspace";
    for (auto* dock : std::as_const(docks_)) {
        if (dock != nav && dock != detail && dock->isVisible() && !dock->isFloating() &&
            (dockWidgetArea(dock) == Qt::LeftDockWidgetArea || dockWidgetArea(dock) == Qt::RightDockWidgetArea))
            trace = false;
    }
    if (!trace) {
        // Qt shares the right dock area's width with orders and approvals.
        if (traceLayoutWidth_) {
            traceLayoutWidth_ = 0;
            resizeDocks({nav, detail}, {ordinaryWidths_.navigation, ordinaryWidths_.inspector}, Qt::Horizontal);
        }
        return;
    }
    if (traceLayoutWidth_ == width()) return;
    if (!traceLayoutWidth_) ordinaryWidths_ = {nav->width(), detail->width()};
    const int available = contentsRect().width() - 2 * style()->pixelMetric(QStyle::PM_DockWidgetSeparatorExtent, nullptr, this);
    const int left = qMax(nav->minimumWidth(), qRound(available * 0.15));
    // Keep the remaining space in the 48:37 ratio when the tree hits its minimum.
    const int right = qMax(detail->minimumWidth(), qRound((available - left) * 37.0 / 85));
    const auto sizes = customTraceWidths_.navigation ? customTraceWidths_ : DockWidths{left, right};
    if (nav->width() != sizes.navigation || detail->width() != sizes.inspector) {
        resizeDocks({nav, detail}, {sizes.navigation, sizes.inspector}, Qt::Horizontal);
        layout()->activate();
    }
    traceLayoutWidth_ = width();
}

void AgentMainWindow::resizeEvent(QResizeEvent* event) {
    QMainWindow::resizeEvent(event);
    if (event->size().width() != event->oldSize().width()) UpdateTraceDocks();
}

bool AgentMainWindow::eventFilter(QObject* watched, QEvent* event) {
    // A separator moves the central widget at a constant window width. During
    // window resizing and our own layout pass, the recorded width differs.
    if (event->type() == QEvent::Resize && traceLayoutWidth_ == width() && watched == centralWidget()) {
        const auto* resize = static_cast<QResizeEvent*>(event);
        auto* nav = docks_.value("HierarchyUI");
        auto* detail = docks_.value("AgentInspectorUI");
        if (resize->oldSize().width() != resize->size().width() && nav && detail && nav->isVisible() && detail->isVisible())
            customTraceWidths_ = {nav->width(), detail->width()};
    }
    return QMainWindow::eventFilter(watched, event);
}

AgentMainWindow::~AgentMainWindow() {
    // Destroy remaining panels while their destruction callbacks can still access the registry.
    while (!docks_.isEmpty())
        delete docks_.cbegin().value();
}

QDockWidget* AgentMainWindow::AddDock(const char* id, QWidget* content, AgentDockArea area) {
    if (!id || !*id || !content || content == this || content->parent() || content->isAncestorOf(this)) {
        return nullptr;
    }
    const QString key = QString::fromUtf8(id);
    const Qt::DockWidgetArea destination = NativeArea(area);
    if (key.toUtf8() != id || docks_.contains(key) || destination == Qt::NoDockWidgetArea ||
        (centralWidget() && centralWidget()->objectName() == key))
        return nullptr;

    const QString title = content->windowTitle().isEmpty() ? key : content->windowTitle();
    auto* dock = new QDockWidget(title, this);
    dock->setObjectName(key);
    docks_.insert(key, dock);
    connect(dock, &QObject::destroyed, this, [this, key]() {
        docks_.remove(key);
        viewMenu_->setEnabled(!docks_.isEmpty());
    });
    if (key == "HierarchyUI" || key == "AgentInspectorUI") {
        dock->setTitleBarWidget(new QWidget(dock));
        dock->titleBarWidget()->setFixedHeight(0);
        dock->setMinimumWidth(key == "HierarchyUI" ? 248 : 302);
    }
    dock->setWidget(content);
    addDockWidget(destination, dock);
    viewMenu_->addAction(dock->toggleViewAction());
    viewMenu_->setEnabled(true);
    return dock;
}

bool AgentMainWindow::SetCentralPage(const char* id, QWidget* content) {
    if (centralWidget() || !id || !*id || !content || content == this || content->parent() ||
        content->isAncestorOf(this))
        return false;
    const QString key = QString::fromUtf8(id);
    if (key.toUtf8() != id || docks_.contains(key)) return false;
    content->setObjectName(key);
    setCentralWidget(content);
    return true;
}

void AgentMainWindow::RemoveCentralPage(QWidget* content) {
    if (content && content == centralWidget()) delete takeCentralWidget();
}

void AgentMainWindow::RemoveDock(QDockWidget* dock) {
    if (!dock || docks_.key(dock).isEmpty()) return;
    removeDockWidget(dock);
    delete dock;
}

void AgentMainWindow::closeEvent(QCloseEvent* event) {
    QMainWindow::closeEvent(event);
    if (event->isAccepted()) QApplication::quit();
}

} // namespace AgentApp
