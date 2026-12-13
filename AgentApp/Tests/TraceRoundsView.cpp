#include "SessionTreeDriver.h"
#include "IAgentHistory.h"
#include "IAgentTaskModule.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include <QApplication>
#include <QComboBox>
#include <QGraphicsView>
#include <QSlider>
#include <QScrollBar>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLineEdit>
#include <QLabel>
#include <QMainWindow>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSaveFile>
#include <QSet>
#include <QTextBrowser>
#include <QTextBlock>
#include <QTextTable>
#include <QAbstractTextDocumentLayout>
#include <QTreeWidget>
#include <cstdio>
#include <stdexcept>

namespace {
void require(bool condition, const QString& message) {
    if (!condition) throw std::runtime_error(message.toUtf8().constData());
}
class TraceRoundsView final : public AgentApp::IAgentView {
    enum Phase { Open, First, Second, Done } phase_ = Open;
    QMainWindow* window_ = nullptr;
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    IAgentHistory* history_ = nullptr;
    IAgentTaskModule* tasks_ = nullptr;
    QElapsedTimer elapsed_;
    QString root_ = qEnvironmentVariable("AGENT_TRACE_LAB"), sid_;
    bool restore_ = qEnvironmentVariableIsSet("AGENT_TRACE_RESUME");
    template <class T> T* widget(const char* name) {
        auto* w = window_->findChild<T*>(name);
        require(w, QString("Missing ") + name);
        return w;
    }
    void send(const QString& prompt) {
        auto* input = widget<QPlainTextEdit>("messageInput");
        input->setPlainText(prompt);
        auto* button = widget<QPushButton>("sendButton");
        require(button->isVisibleTo(window_) && button->isEnabled(), "Session send is unavailable");
        button->click();
    }
    void inspect(const AgentTraceRef& ref, const QString& allowed, const QStringList& excluded) {
        auto* nav = widget<QTreeWidget>("sessionTree");
        auto* primary = SessionTreeDriver::row(nav,sid_)->child(0);
        nav->setCurrentItem(primary);
        nav->itemClicked(primary,0);
        auto* picker = widget<QComboBox>("workbenchTurn");
        require(picker->isVisibleTo(window_),"Round navigation is hidden");
        const int i = picker->findData(ref.parentTurnId);
        require(i >= 0, "Missing turn selector entry");
        picker->setCurrentIndex(i);
        QMetaObject::invokeMethod(picker, "activated", Qt::DirectConnection, Q_ARG(int, i));
        auto* tree = widget<QTreeWidget>("sessionTree");
        auto* main = SessionTreeDriver::row(tree, sid_)->child(0);
        require(main && main->childCount() == history_->Agents(ref).size() - 1, "Turn tree contains foreign children");
        auto* row = main;
        if (!ref.taskId.isEmpty()) {
            row = nullptr;
            for (int k = 0; k < main->childCount(); ++k)
                if (main->child(k)->data(0, Qt::UserRole + 2).toString() == ref.taskId) row = main->child(k);
            require(row, "Missing child instance in tree");
        }
        tree->setCurrentItem(row);
        const auto page = widget<QTextBrowser>("agentTimeline");
        QSet<QString> collapsed;
        QTextCursor cursor(page->document());
        while (!(cursor=page->document()->find(QStringLiteral("展开"),cursor)).isNull())
            collapsed.insert(cursor.charFormat().anchorHref());
        for (const auto& e : history_->Timeline(ref)) {
            const auto href="event:"+QString::number(e.sequence);
            if (e.kind == "tool-result" && collapsed.contains(href))
                page->anchorClicked(QUrl(href));
        }
        const auto text = page->toPlainText();
        require(page->isVisibleTo(window_) && !widget<QPlainTextEdit>("messageInput")->isVisibleTo(window_),
                "Agent page is writable");
        if (qEnvironmentVariableIsSet("AGENT_TRACE_PROTOCOL")) {
            const auto first = history_->Turns(sid_).first().root;
            QString label = ref.taskId.isEmpty() ? (ref == first ? "first" : "pair") : row->text(0);
            require(text.contains("published-summary-" + label) && !text.contains("PRIVATE-FIXTURE"),
                    "Wrong summary ownership");
            require(text.contains("public-action-" + label), "Missing actor-provided public tool note");
            if (label!="pair")
                require(text.contains(QStringLiteral("读取文件 · %1.txt").arg(label)), "Missing the actual read target on the agent timeline");
            for (const auto& other : QStringList{"first", "pair", "left", "right"})
                if (label != other) require(!text.contains("published-summary-" + other) && !text.contains("public-action-" + other), "Sibling activity leaked");
        }
        const auto details = widget<QTextBrowser>("agentDetails");
        require(details->isVisibleTo(window_) && details->isReadOnly(), "Inspector is not read-only");
        if (!ref.taskId.isEmpty())
            require(widget<QLabel>("agentTitle")->text() == row->text(0), "Inspector shows another agent");
        require(text.contains(allowed), "Missing own evidence in timeline: " + allowed);
        for (const auto& other : excluded)
            require(!text.contains(other), "Foreign tool result in child timeline");
    }
    QString marker(const QString& name) {
        QFile f(root_ + "/project/" + name + ".txt");
        require(f.open(QIODevice::ReadOnly), "Missing marker");
        return QString::fromUtf8(f.readAll()).trimmed();
    }
    void verifyConversation() {
        require(!window_->findChild<QWidget*>("toolHistory"),"Session shows the cross-turn tool list");
        auto* transcript=widget<QTextBrowser>("messageHistory");
        const auto text=transcript->toPlainText();
        require(text.count(QStringLiteral("Thinking · 思考摘要"))==2 && text.contains("published-summary-pair") &&
                !text.contains("published-summary-first") && !text.contains("PRIVATE-FIXTURE") &&
                !text.contains("public-action-left") && !text.contains("public-action-right"),
                "Conversation exposed a private or unrelated update, or lost its latest summary: "+text.left(420));
        require(text.indexOf(QStringLiteral("第二轮，请作为"))<text.indexOf("published-summary-pair") &&
                text.indexOf("published-summary-pair")<text.indexOf("Checked pair"),"Wrong Thinking placement");
        QStringList links;
        QRectF user,assistant;
        auto* doc=transcript->document();
        for (auto* f : doc->rootFrame()->childFrames()) {
            auto* table=qobject_cast<QTextTable*>(f);
            if (!table) continue;
            const auto cell=table->cellAt(0,table->columns()-1);
            const auto header=cell.firstCursorPosition().block().text();
            const QRectF rect(transcript->cursorRect(cell.firstCursorPosition()).topLeft(),
                              QSizeF(table->format().columnWidthConstraints().last().rawValue(),10));
            if (header==QStringLiteral("你")) user=rect;
            if (header==QStringLiteral("助手")) assistant=rect;
            for (auto it=table->cellAt(0,0).firstCursorPosition().block().begin();!it.atEnd();++it) {
                const auto href=it.fragment().charFormat().anchorHref();
                if (href.startsWith("thinking:") && !links.contains(href)) links<<href;
            }
        }
        require(!user.isEmpty() && !assistant.isEmpty() && user.left()>assistant.left()+8 &&
                user.right()>assistant.right()+8,"User and assistant bubbles do not occupy opposite sides");
        require(links.size()==2,"Missing Thinking disclosures");
        transcript->anchorClicked(QUrl(links[0]));
        require(transcript->toPlainText().contains("published-summary-first"),"Old turn did not expand");
        transcript->anchorClicked(QUrl(links[1]));
        require(!transcript->toPlainText().contains("published-summary-pair") &&
                transcript->toPlainText().contains("published-summary-first"),"Thinking disclosures are not independent");
        transcript->anchorClicked(QUrl(links[0]));
        transcript->anchorClicked(QUrl(links[1]));
        transcript->verticalScrollBar()->setValue(transcript->verticalScrollBar()->maximum());
        require(window_->grab().save(root_+(restore_?"/restored-chat.png":"/fresh-chat.png")),"Chat capture failed");
    }
    void verify() {
        const auto turns = history_->Turns(sid_);
        require(turns.size() == 2, "Expected exactly two parent turns");
        const auto one = turns[0].root, two = turns[1].root;
        require(history_->Agents(one).size() == 1 && history_->Agents(two).size() == 3,
                "Incorrect dynamic delegation counts");
        const auto first = marker("first"), left = marker("left"), right = marker("right");
        if (qEnvironmentVariableIsSet("AGENT_TRACE_PROTOCOL")) verifyConversation();
        else window_->grab().save(root_+(restore_?"/restored-chat.png":"/fresh-chat.png"));
        inspect(one, first, {left, right});
        inspect(two, QStringLiteral("子任务回执"), {first});
        QSet<QString> childMarkers;
        QJsonArray report;
        for (const auto& turn : turns)
            for (const auto& node : history_->Agents(turn.root)) {
                auto ref = turn.root;
                ref.taskId = node.taskId;
                QJsonArray events;
                QString tools;
                for (const auto& e : history_->Timeline(ref)) {
                    events.append(QJsonObject{{"seq", e.sequence},
                                              {"kind", e.kind},
                                              {"item", e.itemId},
                                              {"text", e.text},
                                              {"ms", e.observedMs}});
                    if (e.kind == "tool-result") tools += e.text;
                }
                if (!ref.taskId.isEmpty()) {
                    const bool l = tools.contains(left), r = tools.contains(right);
                    require(l != r, "Expected a single distinct read result per child: " + tools.left(400));
                    childMarkers.insert(l ? left : right);
                    inspect(ref, l ? left : right, {first, l ? right : left});
                    auto* slider = widget<QSlider>("traceReplay");
                    require(slider->maximum()>0,"Missing replay range");
                    slider->setValue(0);
                    require(!widget<QTextBrowser>("agentTimeline")->toPlainText().contains(l?left:right) &&
                            !widget<QTextBrowser>("agentDetails")->toPlainText().contains(l?left:right),"Replay exposed later evidence");
                    slider->setValue(slider->maximum());
                    const auto screenshot =
                        root_ + (restore_ ? "/restored-" : "/fresh-") + (l ? "left.png" : "right.png");
                    QCoreApplication::sendPostedEvents(nullptr,QEvent::LayoutRequest);
                    require(window_->grab().save(screenshot), "Could not capture child inspector");
                }
                report.append(QJsonObject{{"session", sid_},
                                          {"thread", ref.parentThreadId},
                                          {"turn", ref.parentTurnId},
                                          {"actor", ref.taskId},
                                          {"events", events}});
            }
        require(childMarkers == QSet<QString>{left, right}, "Both child reads must be represented");
        // Select a different project through its visible session row, then return.
        const auto activeProject = projects_->ActiveProjectId();
        const auto projects = projects_->Projects();
        require(projects.size() == 2, "All projects should survive restart");
        auto* tree = widget<QTreeWidget>("sessionTree");
        require(tree->topLevelItemCount() == projects.size(), "Missing project in left tree");
        for (const auto& project : projects)
            if (project.id != activeProject) {
                const auto other = sessions_->ActiveSessionId(project.id);
                tree->setCurrentItem(SessionTreeDriver::row(tree, other));
                require(!widget<QTextBrowser>("messageHistory")->toPlainText().contains("published-"),"Another project's conversation leaked");
                require(projects_->ActiveProjectId() == project.id && history_->Turns(other).isEmpty(),
                        "Other project leaked history");
            }
        tree->setCurrentItem(SessionTreeDriver::row(tree, sid_));
        require(projects_->ActiveProjectId() == activeProject &&
                    widget<QPlainTextEdit>("messageInput")->isVisibleTo(window_),
                "Session composer was not restored");
        inspect(one, first, {left, right});
        widget<QPushButton>("workbenchBoard")->click();
        require(widget<QGraphicsView>("relationshipMap")->isVisibleTo(window_), "Map is not visible");
        widget<QPushButton>("ticketsTab")->click();
        require(widget<QTextBrowser>("ticketLanes")->isVisibleTo(window_), "Ticket lanes are not visible");
        widget<QPushButton>("mapTab")->click();
        window_->grab().save(root_+(restore_?"/restored-map.png":"/fresh-map.png"));
        widget<QPushButton>("enterSession")->click();
        require(widget<QPlainTextEdit>("messageInput")->isVisibleTo(window_),"Map did not return to session");
        inspect(one, first, {left, right});
        const auto path = root_ + "/fresh.json";
        if (restore_) {
            QFile f(path);
            require(f.open(QIODevice::ReadOnly) && QJsonDocument::fromJson(f.readAll()).array() == report,
                    "Persisted event identities, ordering or contents changed on restart");
        }
        QSaveFile f(restore_ ? root_ + "/restored.json" : path);
        const auto bytes = QJsonDocument(report).toJson();
        require(f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size() && f.commit(), "Cannot save report");
        window_->grab().save(root_ + (restore_ ? "/restored.png" : "/fresh.png"));
        std::printf("TRACE ROUNDS VERIFIED\n");
        phase_ = Done;
        window_->close();
    }
    bool Initialize(AgentApp::AgentViewApi* api) override {
        elapsed_.start();
        history_ = api->GetAgentModule<IAgentHistory>("AgentRunModule");
        return history_ && AgentGetModule(api, projects_, ProjectModule) &&
               AgentGetModule(api, sessions_, SessionModule) && AgentGetModule(api, tasks_, AgentTaskModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        for (auto* w : QApplication::topLevelWidgets())
            if ((window_ = qobject_cast<QMainWindow*>(w))) break;
    }
    void Update(AgentApp::AgentViewApi*) override {
        require(window_ && elapsed_.elapsed() < 480000, "Two-round acceptance timed out");
        if (phase_ == Done) return;
        if (qEnvironmentVariableIsSet("AGENT_TRACE_PROTOCOL")) {
            QFile failure(root_ + "/protocol-failure");
            if (failure.open(QIODevice::ReadOnly))
                require(false, QString::fromUtf8(failure.readAll()));
        }
        if (phase_ == Open) {
            if (!restore_) {
                require(QDir().mkpath(root_ + "/other"), "Could not create second project");
                widget<QLineEdit>("projectPathEdit")->setText(root_ + "/other");
                widget<QPushButton>("openProjectButton")->click();
                widget<QLineEdit>("projectPathEdit")->setText(root_ + "/project");
                widget<QPushButton>("openProjectButton")->click();
            }
            sid_ = sessions_->ActiveSessionId(projects_->ActiveProjectId());
            require(!sid_.isEmpty(), "Missing project session");
            if (restore_) {
                const auto chat = sessions_->Conversation(sid_);
                if (chat.busy || (qEnvironmentVariableIsSet("AGENT_TRACE_PROTOCOL") && chat.messages.isEmpty())) return;
                require(chat.error.isEmpty(), chat.error);
                verify();
                return;
            }
            send(QStringLiteral(
                "第一轮，请你自己用项目文件读取工具 read_file 读项目根目录的 first.txt。工具参数 public_note "
                "请写一句面向用户的操作说明，然后原样回复其中的唯一一行。这一轮不委派任何子 Agent。"));
            phase_ = First;
            return;
        }
        const auto c = sessions_->Conversation(sid_);
        if (c.busy) {
            if (phase_==First && qEnvironmentVariableIsSet("AGENT_TRACE_PROTOCOL")) {
                const auto text=widget<QTextBrowser>("messageHistory")->toPlainText();
                if (text.contains("Checked first")) {
                    auto* transcript=widget<QTextBrowser>("messageHistory");
                    auto hit=transcript->document()->find("Checked first");
                    require(hit.currentTable() && hit.currentTable()->cellAt(0,0).firstCursorPosition().block().text()==QStringLiteral("助手"),
                            "Streaming answer escaped its left bubble");
                    QFile marker(root_+"/qt-saw-streamed-answer");
                    if (!marker.exists()) require(marker.open(QIODevice::WriteOnly),"Could not acknowledge streaming answer");
                } else if (text.contains("published-")) {
                    require(text.contains(QStringLiteral("Thinking · 思考摘要")) && text.contains(QStringLiteral("公开摘要"))
                            && !text.contains("Checked first") && !text.contains("PRIVATE-FIXTURE"),"Invalid live Thinking");
                    const bool completed=text.contains("published-summary-first");
                    QFile marker(root_+(completed?"/qt-saw-live-summary":"/qt-saw-live-delta"));
                    if (!marker.exists()) {
                        require(marker.open(QIODevice::WriteOnly),"Could not acknowledge live Thinking");
                        if (completed) require(window_->grab().save(root_+"/live-thinking.png"),"Cannot capture live Thinking");
                    }
                }
            }
            return;
        }
        require(c.error.isEmpty(), c.error);
        if (phase_ == First) {
            require(tasks_->Records(sid_).isEmpty() && history_->Turns(sid_).size() == 1,
                    "First turn did not run alone");
            QCoreApplication::sendPostedEvents(nullptr,QEvent::LayoutRequest);
            require(window_->grab().save(root_+"/first-chat.png"),"Cannot capture first conversation round");
            send(QStringLiteral(
                "第二轮，请作为主 Agent 一次调用 delegate_tasks，tasks 数组恰好放两项，kind 均为 read，预算各 8192。"
                "左任务只能实际调用 read_file 读项目根目录 left.txt，右任务只能实际调用 read_file 读项目根目录 "
                "right.txt。"
                "这次派单和两个子任务的 read_file 均在工具参数 public_note "
                "写一句简短的公开操作说明。把此要求写进两个任务目标。验收是返回各自文件唯一一行的完整内容。主 Agent "
                "不自行读取这两个文件。收到两个回执后报告结果。"));
            phase_ = Second;
        } else
            verify();
    }
    void Release(AgentApp::AgentViewApi*) noexcept override {}
};
} // namespace
AgentViewInstance(TraceRoundsView)
