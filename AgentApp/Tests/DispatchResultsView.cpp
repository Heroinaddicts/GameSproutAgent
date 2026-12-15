#include "DispatchFixtureAdapter.h"
#include "ICollaborationModule.h"
#include "IChangeSetModule.h"
#include "IAgentHistory.h"
#include "IProjectModule.h"
#include "ISessionModule.h"

#include <QApplication>
#include <QDialog>
#include <QFontInfo>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QMainWindow>
#include <QMouseEvent>
#include <QScopedValueRollback>
#include <QScrollBar>
#include <QTimer>
#include <QTextBlock>
#include <QTextBrowser>
#include <cstdio>
#include <stdexcept>

namespace {
void check(bool ok, const QString& message) {
    if (!ok) throw std::runtime_error(message.toStdString());
}

class DispatchResultsView final : public AgentApp::IAgentView {
    DispatchFixtureAdapter* adapter_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    ICollaborationModule* orders_ = nullptr;
    IChangeSetModule* changes_ = nullptr;
    IAgentTraceWriter* writer_ = nullptr;
    IProjectModule* projects_ = nullptr;
    QMainWindow* window_ = nullptr;
    QTextBrowser* transcript_ = nullptr;
    QString main_, foundation_, tests_, turn_;
    const QString pass_ = qEnvironmentVariable("AGENT_DISPATCH_PASS");
    const QString goal_ = QStringLiteral("请分别核对基础库和测试的结果。");
    const QString followUp_ = QStringLiteral("另一个问题：当前使用哪个编译器？");
    const QString firstFile_ = "GFoundation/foundation.md";
    const QString secondFile_ = "GFoundation/tests.md";
    const QString supportingFile_ = "GFoundation/build.txt";
    QElapsedTimer timer_;
    int step_ = 0;
    bool verifying_ = false;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        adapter_ = api->GetAgentModule<DispatchFixtureAdapter>("CodexAdapterModule");
        writer_=dynamic_cast<IAgentTraceWriter*>(api->GetAgentModule<IAgentHistory>("AgentRunModule"));
        return adapter_ && writer_ && AgentGetModule(api, sessions_, SessionModule) && AgentGetModule(api, changes_, ChangeSetModule) &&
               AgentGetModule(api, orders_, CollaborationModule) && AgentGetModule(api, projects_, ProjectModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        for (auto* w : QApplication::topLevelWidgets())
            if ((window_ = qobject_cast<QMainWindow*>(w))) break;
        check(window_, "Missing desktop");
        window_->setAttribute(Qt::WA_DontShowOnScreen);
        window_->resize(1360, 940);
        transcript_ = window_->findChild<QTextBrowser*>("messageHistory");
        check(transcript_, "Missing session transcript");
        QString error;
        if (pass_ == "results") {
            for (const QString name : {"Foundation", "Tests"})
                check(sessions_->CreateChildSession("p", name, name, ".", error), error);
        }
        for (const auto& session : sessions_->Sessions("p")) {
            if (session.parentSessionId.isEmpty()) main_ = session.id;
            if (session.name == "Foundation") foundation_ = session.id;
            if (session.name == "Tests") tests_ = session.id;
        }
        check(!main_.isEmpty() && !foundation_.isEmpty() && !tests_.isEmpty(), "Missing test sessions");
        check(sessions_->SelectSession("p", main_, error), error);
        timer_.start();
    }
    void write(const QString& path, const QByteArray& contents) const {
        QFile file(QDir(projects_->Projects().first().path).filePath(path));
        check(file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(contents) == contents.size(),
              "Could not write " + path);
    }
    void create(int number, const QString& recipient, const QString& title, const CollaborationOrigin& origin = {}) const {
        CollaborationRequest result;
        QString error;
        check(orders_->Create("p", main_, recipient, title, QStringLiteral("附上可复核的报告"), {},
                              "create-" + QString::number(number), result, error, 0, 0, origin, 0), error);
        check(result.number == number, "Unexpected ticket number");
    }
    void apply(int number, const QString& action, const QString& note = {}, const QStringList& paths = {}) const {
        for (const auto& order : orders_->Requests("p", main_)) {
            if (order.number != number) continue;
            if (action == "accept" && order.status == "accepted") return;
            const auto actor = action == "accept" || action == "deliver" ? order.responderId : main_;
            CollaborationRequest result;
            QString error;
            check(orders_->Apply("p", actor, number, order.revision, action, note, paths,
                                 QStringLiteral("%1-%2-%3").arg(number).arg(order.revision).arg(action),
                                 result, error), error);
            return;
        }
        check(false, "Missing ticket " + QString::number(number));
    }
    void prepare() const {
        // Earlier manual orders have no trusted link to either user turn.
        for (int i = 1; i <= 5; ++i) {
            create(i, foundation_, "Earlier task " + QString::number(i));
            if (i < 5) apply(i, "withdraw");
            else {
                apply(i, "accept");
                apply(i, "deliver", "Unrelated signed report");
                apply(i, "sign");
            }
        }
        const CollaborationOrigin origin{"thread-" + main_, turn_, goal_};
        create(6, foundation_, QStringLiteral("基础库核对"), origin);
        create(7, tests_, QStringLiteral("测试核对"), origin);
        apply(6, "accept");
        apply(7, "accept");
        write(firstFile_, QStringLiteral("# 基础库核对报告\n\n## 主要结论\n\n资源接口保留了现有签名。\n\n"
                                         "## 本次验证\n\n导出符号逐项核对通过。\n\n## 明细\n\n").toUtf8() +
                          QByteArray("Verified exported symbol.\n\n").repeated(2600) + "Archived API findings.");
        apply(6, "deliver", QStringLiteral("已核对接口定义。"), {firstFile_});
        write(firstFile_, "Modified workspace copy");
    }
    void signBoth() const {
        apply(6, "sign");
        write(secondFile_, "Superseded test report");
        apply(7, "deliver", QStringLiteral("初次交付缺少日志。"), {secondFile_});
        apply(7, "return", QStringLiteral("补充测试日志。"));
        write(supportingFile_, "Archived build transcript");
        write(secondFile_, QStringLiteral("# 测试核对报告\n\n## 主要结论\n\n接口用例和边界用例均已通过。\n\n"
                                         "## 本次验证\n\n调试构建和回归测试已通过。\n\n## 已知限制\n\n仅覆盖 Windows。\n\n"
                                         "## 历史结果\n\n前一次构建失败。\n\n## 交付证据\n\n本次签收的是第二版报告。").toUtf8());
        apply(7, "deliver", QStringLiteral("已补充测试日志和复核结果。"), {supportingFile_, secondFile_});
        apply(7, "sign");
        write(secondFile_, "Modified workspace copy");
        write(supportingFile_, "Modified workspace copy");
    }
    QMap<QString, QTextCursor> reportLinks() const {
        QMap<QString, QTextCursor> links;
        for (auto block = transcript_->document()->begin(); block.isValid(); block = block.next()) {
            for (auto it = block.begin(); !it.atEnd(); ++it) {
                const auto fragment = it.fragment();
                const auto href = fragment.charFormat().anchorHref();
                if (href.startsWith("report:") && (href.endsWith("/note") || fragment.text().startsWith(QStringLiteral("打开报告")) ||
                                                   fragment.text().startsWith(QStringLiteral("打开附件")))) {
                    QTextCursor cursor(transcript_->document());
                    cursor.setPosition(fragment.position() + 1);
                    links.insert(href, cursor);
                }
            }
        }
        return links;
    }
    void screenshot(QWidget* widget, const QString& file) const {
        const auto path = QDir(projects_->DataDirectory()).absoluteFilePath("../" + file + ".png");
        check(widget->grab().save(path), "Could not save " + path);
    }
    template<class Ready>
    void awaitView(Ready ready, const QString& message) const {
        if (ready()) return;
        QEventLoop loop;
        QTimer timer;
        QObject::connect(&timer,&QTimer::timeout,&loop,[&] { if (ready()) loop.quit(); });
        timer.start(10);
        QTimer::singleShot(4000,&loop,&QEventLoop::quit);
        loop.exec(QEventLoop::ExcludeUserInputEvents);
        check(ready(),message);
    }
    void verifyProgress() const {
        const AgentTraceRef actor{main_,"thread-"+main_,turn_,{}};
        for (int i=0;i<32;++i) writer_->Observe(actor,"progress",QString::number(i),QString("event-%1.").arg(i));
        awaitView([this] { return transcript_->toPlainText().contains("event-31."); },"Latest progress did not render");
        auto jump=[this](const QString& text) {
            const auto link=transcript_->document()->find(text).charFormat().anchorHref();
            check(link.startsWith("progress:"),"Missing progress action: "+text);
            transcript_->anchorClicked(QUrl(link));
        };
        check(!transcript_->toPlainText().contains("event-0."),"Progress card is unbounded");
        jump(QStringLiteral("更早进展"));
        check(!transcript_->toPlainText().contains("event-31."),"Still following latest page");
        jump(QStringLiteral("更早进展"));
        check(transcript_->toPlainText().contains("event-0."),"First progress inaccessible");
        jump(QStringLiteral("最新进展"));
        check(transcript_->toPlainText().contains("event-31."),"Could not resume latest progress");
    }
    void clickReport(const QString& href) const {
        const auto links = reportLinks();
        check(links.contains(href), "Missing report action " + href + " in " + links.keys().join(", "));
        const auto cursor = links.value(href);
        transcript_->setTextCursor(cursor);
        transcript_->ensureCursorVisible();
        auto* surface = transcript_->viewport();
        const auto point = transcript_->cursorRect(cursor).center();
        const auto global = surface->mapToGlobal(point);
        check(transcript_->anchorAt(point) == href, "Cannot click visible report link " + href);
        QMouseEvent down(QEvent::MouseButtonPress, QPointF(point), QPointF(global),
                         Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent up(QEvent::MouseButtonRelease, QPointF(point), QPointF(global),
                       Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(surface, &down);
        QCoreApplication::sendEvent(surface, &up);
    }
    void openReport(const QString& href, const QString& content) const {
        clickReport(href);
        awaitView([this] { return window_->findChild<QDialog*>("deliveryReportDialog")!=nullptr; },
                  "Report did not open " + href);
        auto* dialog = window_->findChild<QDialog*>("deliveryReportDialog");
        auto* body = dialog ? dialog->findChild<QTextBrowser*>("deliveryReportBody") : nullptr;
        check(body && body->isVisible() && body->toPlainText().simplified().contains(content.simplified()) &&
              !body->toPlainText().contains("Modified workspace copy"), "Wrong archived report for " + href);
        check(dialog->windowTitle().contains("R" + href.section('/', 1, 1)), "Report dialog lacks the correct version: " + href);
        if (href == "report:7/2/1" && pass_ == "restore-results") screenshot(dialog, "signed-report");
        dialog->reject();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
    void verifyNote(bool createOrder) const {
        const QString draft = QStringLiteral("编译器版本仍待确认。\n") +
                              QStringLiteral("记录尚未与构建日志逐项核对。\n").repeated(60) +
                              QStringLiteral("初版末行：等待补充构建日志。");
        const QString signedNote = QStringLiteral("已从构建日志核对编译器版本。\n") +
                                   QStringLiteral("调试版和发布版的编译器标识一致。\n").repeated(60) +
                                   QStringLiteral("签收末行：Windows ARM64 使用 MSVC。");
        if (createOrder) {
            const auto chat = sessions_->Conversation(main_);
            QString turn;
            for (const auto& message : chat.messages)
                if (message.role == "user" && message.text == followUp_) turn = message.turnId;
            check(!turn.isEmpty(), "Missing follow-up request for the delivery note");
            create(8, foundation_, QStringLiteral("核对编译器版本"), {"thread-" + main_, turn, followUp_});
            apply(8, "accept");
            apply(8, "deliver", draft);
            openReport("report:8/1/note", draft);
            apply(8, "return", QStringLiteral("补充版本核对结果。"));
            apply(8, "deliver", signedNote);
            apply(8, "sign");
        }
        const auto text = transcript_->toPlainText();
        const auto nextTurn = text.indexOf(followUp_);
        const auto newCard = text.lastIndexOf(QStringLiteral("任务结果"));
        const auto noteLink = reportLinks().value("report:8/2/note");
        check(text.count(QStringLiteral("任务结果")) == 2 && nextTurn >= 0 && newCard > nextTurn &&
              !noteLink.isNull() && noteLink.position() > newCard && text.sliced(newCard).contains(QStringLiteral("已签收 1/1")) &&
              !text.sliced(newCard).contains("#6") && !text.sliced(newCard).contains("#7") &&
              !reportLinks().contains("report:8/1/note"), "Note-only result is missing or attached to the wrong request");
        openReport("report:8/2/note", signedNote);
    }
    void verify(bool signedBoth) const {
        awaitView([&] {
            const auto current=transcript_->toPlainText();
            return current.contains(QStringLiteral("资源接口保留了现有签名。")) &&
                   (!signedBoth || current.contains(QStringLiteral("调试构建和回归测试已通过。")));
        },"Archived report summaries did not arrive");
        const auto text = transcript_->toPlainText();
        const auto heading = QStringLiteral("任务结果");
        const auto title = transcript_->document()->find(heading);
        check(!title.isNull() && title.charFormat().fontPointSize() >= QFontInfo(transcript_->font()).pointSizeF(),
              "Result title is smaller than the chat text");
        const auto start = text.indexOf(heading), end = text.indexOf(followUp_);
        check(transcript_->isVisible() && text.count(heading) == 1 && text.indexOf(goal_) >= 0 &&
              start > text.indexOf(goal_) && end > start, "Wrong result card placement:\n" + text);
        const auto card = text.sliced(start, end - start);
        check(card.contains("#6") && card.contains("#7") && !card.contains("#5") &&
              !card.contains("Unrelated signed report"), "Wrong tickets in result card:\n" + card);
        const auto links = reportLinks();
        const auto sixth = card.section("#6", 1).section("#7", 0, 0);
        const auto seventh = card.section("#7", 1);
        check(sixth.contains(QStringLiteral("资源接口保留了现有签名。")) &&
              sixth.contains(QStringLiteral("导出符号逐项核对通过。")), "Missing report findings and checks:\n" + sixth);
        if (signedBoth) {
            check(card.contains(QStringLiteral("已签收 2/2")) && !card.contains(QStringLiteral("待签收")) &&
                  sixth.contains(QStringLiteral("已签收")) && seventh.contains(QStringLiteral("已签收")) &&
                  seventh.contains(QStringLiteral("调试构建和回归测试已通过。")) && seventh.contains(QStringLiteral("仅覆盖 Windows。")) &&
                  !seventh.contains(QStringLiteral("前一次构建失败。")) && links.size() == 3 &&
                  !links.contains("report:7/1/0"), "Result did not reflect signed R2:\n" + card);
        } else {
            check(card.contains(QStringLiteral("已签收 0/2")) && sixth.contains(QStringLiteral("待签收")) &&
                  seventh.contains(QStringLiteral("已接单")) && !seventh.contains(QStringLiteral("打开报告")) &&
                  links.size() == 1, "One delivery appeared complete:\n" + card);
        }
        openReport("report:6/1/0", "Archived API findings.");
        if (signedBoth) {
            openReport("report:7/2/0", "Archived build transcript");
            openReport("report:7/2/1", QStringLiteral("本次签收的是第二版报告。"));
        }
        auto cursor = transcript_->document()->find(heading);
        cursor.clearSelection();
        transcript_->setTextCursor(cursor);
        transcript_->ensureCursorVisible();
        auto* scroll = transcript_->verticalScrollBar();
        scroll->setValue(scroll->value() + transcript_->cursorRect(cursor).top() - 60);
        screenshot(window_, signedBoth ? "signed-results" : "partial-results");
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (step_ < 0 || verifying_) return;
        QScopedValueRollback<bool> guard(verifying_,true);
        check(timer_.elapsed() < 15000, "Result card fixture timed out at step " + QString::number(step_));
        QString error;
        if (pass_ == "restore-results" || pass_ == "restore-note") {
            if (!transcript_->toPlainText().contains(followUp_)) return;
            if (pass_ == "restore-results") verify(true);
            verifyNote(pass_ == "restore-results");
        } else if (step_ == 0) {
            check(sessions_->Send(main_, goal_, error), error);
            ++step_;
            return;
        } else if (step_ == 1) {
            const auto chat = sessions_->Conversation(main_);
            if (!chat.canInterrupt) return;
            turn_ = chat.lastTurnId;
            verifyProgress();
            adapter_->Complete(main_, QStringLiteral("将分别核对这两份报告。"));
            check(sessions_->Send(main_, followUp_, error), error);
            ++step_;
            return;
        } else if (step_ == 2) {
            if (!sessions_->Conversation(main_).canInterrupt) return;
            adapter_->Complete(main_, QStringLiteral("编译器信息待核对。"));
            prepare();
            verify(false);
            signBoth();
            verify(true);
        }
        clickReport("report:6/1/0");
        check(sessions_->SelectSession("p", tests_, error), error);
        // The worker is serial. Drain past the clicked report without a timing guess.
        bool drained=false;
        changes_->ReadAsync("p",{},[&](const auto&,const auto&) { drained=true; });
        awaitView([&] { return drained; },"Report load did not drain");
        check(!window_->findChild<QDialog*>("deliveryReportDialog"),"Stale report opened in another session");
        check(!transcript_->toPlainText().contains(QStringLiteral("任务结果")) && reportLinks().isEmpty(),
              "Switching sessions leaked the main request's report card");
        std::printf("Verified automatic collaboration %s\n", pass_.toUtf8().constData());
        step_ = -1;
        window_->close();
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(DispatchResultsView)
