#include "SessionTreeDriver.h"
#include "IChangeSetModule.h"
#include "ICollaborationModule.h"
#include "IProjectModule.h"
#include "ISessionModule.h"

#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QDeadlineTimer>
#include <QDir>
#include <QDialog>
#include <QDockWidget>
#include <QFile>
#include <QLabel>
#include <QLineEdit>
#include <QMainWindow>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTabWidget>
#include <QTextBrowser>
#include <QThread>
#include <QTreeWidget>
#include <QToolButton>
#include <QMenu>
#include <QMouseEvent>
#include <cstdio>
#include <memory>
#include <stdexcept>

namespace {
using namespace AgentApp;
void check(bool ok, const QString& message) {
    if (!ok) throw std::runtime_error(message.toUtf8().constData());
}

template<class Ready> bool awaitRead(Ready ready) {
    // Deliver queued read replies without re-entering the host's Update timer.
    QDeadlineTimer deadline(5000);
    while (!ready() && !deadline.hasExpired()) {
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        if (!ready()) QThread::msleep(1);
    }
    return ready();
}

class CollaborationViewTest final : public IAgentView {
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    ICollaborationModule* collaboration_ = nullptr;
    IChangeSetModule* changes_ = nullptr;
    QMainWindow* window_ = nullptr;
    const QString root_ = qEnvironmentVariable("AGENT_TEST_COLLABORATION_DIR");
    bool done_ = false;

    template<typename W> W* widget(const char* name) const {
        auto* w = window_->findChild<W*>(QString::fromLatin1(name));
        check(w, QStringLiteral("Missing widget ") + name);
        return w;
    }
    void click(const char* name) {
        auto* button = widget<QPushButton>(name);
        check(button->isVisibleTo(window_) && button->isEnabled(), QStringLiteral("Inactive button ") + name);
        button->click();
        check(widget<QLabel>("collaborationError")->isHidden(), widget<QLabel>("collaborationError")->text());
    }
    QTreeWidgetItem* sessionRow(const QString& id) const {
        return SessionTreeDriver::row(widget<QTreeWidget>("sessionTree"), id);
    }
    void inspect(const QString& id) {
        auto* tree = widget<QTreeWidget>("sessionTree");
        auto* row = sessionRow(id);
        row->setExpanded(false);
        check(row->text(2).contains("#1") && tree->isColumnHidden(2), "Collapsed session hides the request number");
        check(row->text(2).contains(id == "ed" ? QStringLiteral("→") : QStringLiteral("←")), "Missing direction");
        tree->setCurrentItem(row, 0);
        const auto point=tree->visualItemRect(row).bottomLeft()+QPoint(10,-6);
        QMouseEvent release(QEvent::MouseButtonRelease,QPointF(point),QPointF(tree->viewport()->mapToGlobal(point)),Qt::LeftButton,Qt::NoButton,Qt::NoModifier);
        QCoreApplication::sendEvent(tree->viewport(),&release);
        check(sessions_->ActiveSessionId("game") == id, "Opened wrong actor");
        check(widget<QComboBox>("collaborationRequests")->currentData().toLongLong() == 1, "Wrong request in dock");
    }
    CollaborationRequest request() const {
        const auto rows = collaboration_->Requests("game", "ed");
        check(rows.size() == 1 && rows.first().number == 1, "Lost or duplicated request #1");
        return rows.first();
    }
    void file(const QByteArray& bytes) {
        QFile f(QDir(root_).filePath("game/interface.h"));
        check(f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(bytes) == bytes.size(), "Cannot write fixture");
    }
    void event(const QString& actor, const QString& action, const QString& note = {}, const QStringList& files = {}) {
        CollaborationRequest result;
        QString error;
        const auto r = request();
        check(collaboration_->Apply("game", actor, r.number, r.revision, action, note, files,
                                    action + QString::number(r.revision), result, error), error);
    }
    void deliver(const QByteArray& code) {
        file(code);
        event("rt","deliver",code.startsWith("int") ? QStringLiteral("提供资源查询的初版签名。")
                                                   : QStringLiteral("查询接口返回稳定的资源句柄。"), {"interface.h"});
    }
    void first() {
        auto* menu=widget<QToolButton>("sessionActions")->menu();
        auto* open=widget<QPushButton>("openCollaboration");
        for(auto* action:menu->actions()) if(action->text()==open->text()) action->trigger();
        check(widget<QComboBox>("collaborationRequests")->isVisibleTo(window_), "Session menu did not open collaboration");
        click("newCollaboration");
        auto* target = widget<QComboBox>("requestRecipient");
        check(target->count() == 2 && target->findData("rt") >= 0 && target->findData("other-ed") < 0, "Incorrect project peers");
        target->setCurrentIndex(target->findData("rt"));
        widget<QLineEdit>("requestTitle")->setText(QStringLiteral("增加资源查询接口"));
        widget<QPlainTextEdit>("requestNote")->setPlainText(QStringLiteral("Editor 能按资源名取得稳定的句柄。"));
        click("submitRequest");
        check(request().status == "open" && !request().history.front().received, "Creating request silently acknowledged target");
        auto* tree = widget<QTreeWidget>("sessionTree");
        auto* dock = widget<QDockWidget>("CollaborationUI");
        auto* toggle = dock->toggleViewAction();
        auto* create = widget<QPushButton>("newCollaboration");
        auto* withdraw = widget<QPushButton>("withdrawRequest");
        check(withdraw->isVisibleTo(window_) && withdraw->isEnabled(), "Requester cannot withdraw an open request");
        tree->setCurrentItem(sessionRow("ed")->child(0));
        toggle->trigger();
        create->click();
        withdraw->click();
        check(!toggle->isEnabled() && dock->isHidden() && !create->isEnabled() && !withdraw->isEnabled()
              && request().status == "open" && request().revision == 1, "Replay allowed a live collaboration operation");
        tree->setCurrentItem(sessionRow("ed"));
        toggle->trigger();
        check(toggle->isEnabled() && dock->isVisibleTo(window_) && create->isEnabled() && withdraw->isEnabled(),
              "Returning to the session did not restore collaboration");
        inspect("rt");
        check(request().history.front().received, "Viewing request did not acknowledge receipt");
        check(!window_->findChild<QPushButton*>("acceptRequest") && !window_->findChild<QPushButton*>("deliverRequest"),
              "Peer session exposed manual acceptance/delivery controls");
        event("rt","accept");
        deliver("int resource_v1();");
        inspect("ed");
        auto* preview = widget<QPlainTextEdit>("deliveryPreview");
        check(awaitRead([&] { return preview->toPlainText() == "int resource_v1();"; }), "R1 snapshot missing");
        event("ed","return",QStringLiteral("请返回稳定句柄，避免暴露内部资源索引。\n1) 保持现有接口。\n2) 更新调用方。\n3) 附上编译记录。"));
        inspect("rt");
        deliver("Handle resource_v2();");
        check(request().status == "delivered" && request().deliveryVersion == 2, "R2 not delivered");
        file("working tree changed after R2");
        // Exit while the delivery is still unread, before the requester signs it.
        check(!request().history.last().received, "Unopened R2 marked received");
    }
    void restore() {
        check(request().status == "delivered" && request().deliveryVersion == 2 && request().revision == 5,
              "Restart did not restore one request and five distinct revisions");
        check(!request().history.last().received, "Startup consumed an unread delivery");
        inspect("ed");
        auto* versions = widget<QComboBox>("deliveryVersions");
        auto* preview = widget<QPlainTextEdit>("deliveryPreview");
        check(versions->count() == 2 && awaitRead([&] { return preview->toPlainText() == "Handle resource_v2();"; }),
              "R2 changed after restart");
        versions->setCurrentIndex(versions->findData(1));
        check(preview->toPlainText().isEmpty() && preview->toolTip().isEmpty(), "R2 survived a pending R1 read");
        versions->setCurrentIndex(versions->findData(2));
        versions->setCurrentIndex(versions->findData(1));
        check(awaitRead([&] { return preview->toPlainText() == "int resource_v1();"; })
              && !window_->findChild<QPushButton*>("signRequest"),
              "An old revision was altered or exposed a manual review control");
        versions->setCurrentIndex(versions->findData(2));
        check(awaitRead([&] { return preview->toPlainText() == "Handle resource_v2();"; }), "Could not return to R2");
        event("ed","sign");
        check(request().status == "signed" && request().revision == 6, "Signing did not finish R2");
        click("showOrderHistory");
        auto* history = widget<QTextBrowser>("recordHistory");
        const auto compact = history->toPlainText();
        check(history->isVisibleTo(window_) && widget<QLabel>("recordNumber")->text()==QStringLiteral("工单 #1") &&
              compact.contains(QStringLiteral("签收 R2")) && compact.contains(QStringLiteral("查看返修意见")) &&
              !compact.contains(QStringLiteral("请返回稳定句柄")), "Wrong or uncollapsed history");
        const auto link = history->document()->find(QStringLiteral("查看返修意见")).charFormat().anchorHref();
        check(!link.isEmpty(),"Missing repair link");
        history->anchorClicked(QUrl(link));
        check(history->toPlainText().contains(QStringLiteral("请返回稳定句柄")) &&
              history->toPlainText().contains(QStringLiteral("附上编译记录")), "Missing repair note");
        history->anchorClicked(QUrl(link));
        check(history->toPlainText()==compact, "Timeline did not collapse");
        widget<QTabWidget>("recordTabs")->setCurrentIndex(2);
        widget<QDialog>("dispatchRecordCard")->reject();
        for (const auto& id : {QString("ed"),QString("rt")}) sessionRow(id)->setExpanded(false);
        window_->resize(1300,820);
        window_->resizeDocks({widget<QDockWidget>("HierarchyUI"),widget<QDockWidget>("CollaborationUI")}, {365,365}, Qt::Horizontal);
        check(window_->grab().save(QDir(root_).filePath("collaboration.png")), "Could not save desktop screenshot");
        QString error;
        versions->setCurrentIndex(versions->findData(1));
        check(projects_->SelectProject("other", error), error);
        // A following read on the same worker confirms the pending R1 reply has arrived.
        const auto drained = std::make_shared<bool>(false);
        changes_->ReadAsync("game", {}, [drained](const auto&, const auto&) { *drained = true; });
        check(awaitRead([&] { return *drained; }), "Pending snapshot replies did not drain");
        check(widget<QComboBox>("recordFiles")->count() == 0 && widget<QPlainTextEdit>("recordFilePreview")->toPlainText().isEmpty(),
              "A closed record card accepted a stale snapshot");
        check(widget<QComboBox>("collaborationRequests")->count() == 0 && preview->toPlainText().isEmpty()
              && widget<QPushButton>("showOrderHistory")->isHidden() && !widget<QDialog>("dispatchRecordCard")->isVisible()
              && widget<QTreeWidget>("sessionTree")->isColumnHidden(2),
              "Another project can see old request or snapshot");
    }
    bool Initialize(AgentViewApi* api) override {
        return AgentGetModule(api, projects_, ProjectModule) && AgentGetModule(api, sessions_, SessionModule)
            && AgentGetModule(api, collaboration_, CollaborationModule) && AgentGetModule(api, changes_, ChangeSetModule);
    }
    bool Launch(AgentViewApi*) override { return true; }
    void LaunchFinished(AgentViewApi*) override {
        for (auto* w : QApplication::topLevelWidgets()) if ((window_ = qobject_cast<QMainWindow*>(w))) {
            window_->setAttribute(Qt::WA_DontShowOnScreen); break;
        }
    }
    void Update(AgentViewApi*) override {
        if (done_) return;
        done_ = true;
        check(window_, "Missing desktop");
        if (qEnvironmentVariable("AGENT_TEST_COLLABORATION_PASS") == "first") first(); else restore();
        std::puts("Verified collaboration desktop");
        window_->close();
    }
    void Release(AgentViewApi*) override {}
};
}
AgentViewInstance(CollaborationViewTest)
