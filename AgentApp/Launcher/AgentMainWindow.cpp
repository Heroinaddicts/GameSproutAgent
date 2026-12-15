#include "AgentMainWindow.h"
#include "AgentLauncherApi.h"
#include "IModelSettings.h"
#include "IWorkbenchNavigation.h"
#include "ui_AgentMainWindow.h"

#include <QApplication>
#include <QCloseEvent>
#include <QDockWidget>
#include <QMenu>
#include <QFile>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QResizeEvent>
#include <QToolButton>
#include <QStatusBar>
#include <QShortcut>
#include <QScreen>
#include <QStyleFactory>
#include <QStyle>
#include <QPalette>

namespace AgentApp {
namespace {

// Keep project actions reachable when the workbench shares a small screen.
class WorkbenchBar final : public QWidget {
public:
    using QWidget::QWidget;
    QLabel* brand = nullptr;
    QPushButton* search = nullptr;

protected:
    void resizeEvent(QResizeEvent* event) override {
        QWidget::resizeEvent(event);
        if (!brand || !search) return;
        brand->setVisible(width() >= 1280);
        search->setText(width() < 1120 ? QStringLiteral("搜索") : QStringLiteral("搜索工作区    Ctrl K"));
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
    logo->setPixmap(QIcon(":/workbench/sprout.svg").pixmap(30, 30));
    row->addWidget(logo);
    auto* brand = new QLabel(QStringLiteral("GameSprout <span style='font-weight:400;color:#c3d2c8'>Agent</span>"));
    bar->brand = brand;
    brand->setObjectName("brandName");
    row->addWidget(brand);
    row->addSpacing(14);
    auto* work = new QPushButton(QStringLiteral("工作台"));
    auto* board = new QPushButton(QStringLiteral("工单看板"));
    for (auto* b : {work, board}) {
        b->setCheckable(true);
        b->setFixedHeight(56);
        row->addWidget(b);
    }
    work->setObjectName("workbenchHome");
    board->setObjectName("workbenchBoard");
    work->setChecked(true);
    connect(work, &QPushButton::clicked, bar, [pages] { pages->ShowBoard(false); });
    connect(board, &QPushButton::clicked, bar, [pages] { pages->ShowBoard(true); });
    pages->SetBoardListener([work, board](bool active) {
        work->setChecked(!active);
        board->setChecked(active);
    });
    row->addStretch();
    if (auto* settings = api.GetAgentView<IExecutionBar>("ProjectUI")) row->addWidget(settings->ExecutionControl(bar));
    auto* search = new QPushButton(QStringLiteral("搜索工作区    Ctrl K"));
    bar->search = search;
    search->setToolTip(QStringLiteral("搜索工作区 (Ctrl+K)"));
    search->setObjectName("workspaceSearch");
    row->addWidget(search);
    connect(search, &QPushButton::clicked, bar, [tree] { tree->SearchWorkspace(); });
    auto* keys = new QShortcut(QKeySequence::Find, bar);
    keys->setKeys({QKeySequence::Find, QKeySequence(QStringLiteral("Ctrl+K"))});
    connect(keys, &QShortcut::activated, bar, [tree] { tree->SearchWorkspace(); });
    row->addSpacing(8);
    const auto* models = api.GetAgentModule<IModelSettings>("ProjectModule");
    auto* currentModel = new QLabel(bar);
    currentModel->setObjectName("activeModelLabel");
    currentModel->setTextFormat(Qt::PlainText);
    const auto active = models ? models->ActiveModel() : AgentModelProfile{};
    if (active.model.isEmpty()) {
        currentModel->setText(QStringLiteral("模型服务不可用"));
        if (models) currentModel->setToolTip(models->ModelSettingsLoadError().toHtmlEscaped());
    } else {
        currentModel->setText(currentModel->fontMetrics().elidedText(QStringLiteral("默认 · %1").arg(active.model), Qt::ElideMiddle, 190));
        auto description = QStringLiteral("应用默认模型：%1\n服务：%2").arg(active.model, active.name);
        if (models->ModelEnvironmentOverride()) description += QStringLiteral("\n本次启动使用环境变量覆盖");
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
    statusBar()->setSizeGripEnabled(false);
    statusBar()->showMessage(QStringLiteral("  GameSprout Agent   /   本地工作区"));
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
