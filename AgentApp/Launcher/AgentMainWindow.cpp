#include "AgentMainWindow.h"
#include "AgentLauncherApi.h"
#include "ui_AgentMainWindow.h"

#include <QApplication>
#include <QCloseEvent>
#include <QDockWidget>
#include <QMenu>

namespace AgentApp {
namespace {

Qt::DockWidgetArea NativeArea(AgentDockArea area) {
    switch (area) {
    case AgentDockArea::Left:   return Qt::LeftDockWidgetArea;
    case AgentDockArea::Right:  return Qt::RightDockWidgetArea;
    case AgentDockArea::Top:    return Qt::TopDockWidgetArea;
    case AgentDockArea::Bottom: return Qt::BottomDockWidgetArea;
    }
    return Qt::NoDockWidgetArea;
}

} // namespace

AgentMainWindow::AgentMainWindow(QWidget* parent) : QMainWindow(parent) {
    Ui::AgentMainWindow ui;
    ui.setupUi(this);
    viewMenu_ = ui.viewMenu;
    setDockOptions(AnimatedDocks | AllowTabbedDocks | AllowNestedDocks);
}

AgentMainWindow::~AgentMainWindow() {
    // Destroy remaining panels while their destruction callbacks can still access the registry.
    while (!docks_.isEmpty()) delete docks_.cbegin().value();
}

QDockWidget* AgentMainWindow::AddDock(const char* id, QWidget* content, AgentDockArea area) {
    if (!id || !*id || !content || content == this || content->parent() || content->isAncestorOf(this)) {
        return nullptr;
    }
    const QString key = QString::fromUtf8(id);
    const Qt::DockWidgetArea destination = NativeArea(area);
    if (key.toUtf8() != id || docks_.contains(key) || destination == Qt::NoDockWidgetArea) return nullptr;

    const QString title = content->windowTitle().isEmpty() ? key : content->windowTitle();
    auto* dock = new QDockWidget(title, this);
    dock->setObjectName(key);
    docks_.insert(key, dock);
    connect(dock, &QObject::destroyed, this, [this, key]() {
        docks_.remove(key);
        viewMenu_->setEnabled(!docks_.isEmpty());
    });
    dock->setWidget(content);
    addDockWidget(destination, dock);
    viewMenu_->addAction(dock->toggleViewAction());
    viewMenu_->setEnabled(true);
    return dock;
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
