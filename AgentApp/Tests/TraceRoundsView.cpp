#include "SessionTreeDriver.h"
#include "IAgentHistory.h"
#include "IAgentRunModule.h"
#include "IAgentTaskModule.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include <QAbstractScrollArea>
#include <QApplication>
#include <QComboBox>
#include <QGraphicsView>
#include <QSlider>
#include <QScrollBar>
#include <QDir>
#include <QDockWidget>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLineEdit>
#include <QLabel>
#include <QLayout>
#include <QMainWindow>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSaveFile>
#include <QScopedValueRollback>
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
    enum Phase { Open, First, Second, Dragging, Done } phase_ = Open;
    QPoint dragEnd_;
    int beforeDrag_ = 0;
    bool updating_ = false;
    QMainWindow* window_ = nullptr;
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    IAgentHistory* history_ = nullptr;
    IAgentTaskModule* tasks_ = nullptr;
    IAgentRunModule* runs_ = nullptr;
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
        const bool receiptOnly = restore_ && !ref.taskId.isEmpty();
        const auto details = widget<QTextBrowser>("agentDetails");
        require(details->isVisibleTo(window_) && details->isReadOnly(), "Inspector is not read-only");
        const auto evidence = receiptOnly ? details->toPlainText() : text;
        require(page->isVisibleTo(window_) && !widget<QPlainTextEdit>("messageInput")->isVisibleTo(window_),
                "Agent page is writable");
        if (qEnvironmentVariableIsSet("AGENT_TRACE_PROTOCOL")) {
            const auto first = history_->Turns(sid_).first().root;
            QString label = ref.taskId.isEmpty() ? (ref == first ? "first" : "pair") : row->text(0);
            require(!text.contains("PRIVATE-FIXTURE") && !details->toPlainText().contains("PRIVATE-FIXTURE"),
                    "Private reasoning became visible");
            if (receiptOnly) {
                require(!text.contains("published-summary-") && !text.contains("public-action-") &&
                        evidence.contains("Checked "+label) && evidence.contains(label+".txt"),
                        "Ephemeral child must show its own preserved receipt without invented native history");
            } else {
                require(text.contains("published-summary-" + label), "Wrong summary ownership");
                require(text.contains("public-action-" + label), "Missing actor-provided public tool note");
                if (label!="pair")
                    require(text.contains(QStringLiteral("读取文件 · %1.txt").arg(label)), "Missing the actual read target on the agent timeline");
            }
            for (const auto& other : QStringList{"first", "pair", "left", "right"})
                if (label != other) require(!text.contains("published-summary-" + other) && !text.contains("public-action-" + other), "Sibling activity leaked");
        }
        if (!ref.taskId.isEmpty())
            require(widget<QLabel>("agentTitle")->text() == row->text(0), "Inspector shows another agent");
        require(evidence.contains(allowed), "Missing own evidence in selected view: " + allowed);
        for (const auto& other : excluded)
            require(!text.contains(other) && !evidence.contains(other), "Foreign tool result in child timeline");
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
        QSet<QString> traceLinks;
        QRectF user,assistant;
        auto* doc=transcript->document();
        for (auto* f : doc->rootFrame()->childFrames()) {
            auto* table=qobject_cast<QTextTable*>(f);
            if (!table) continue;
            const auto cell=table->cellAt(0,table->columns()-1);
            const auto header=cell.firstCursorPosition().block();
            QString speaker,trace;
            for (auto it=header.begin();!it.atEnd();++it) {
                const auto fragment=it.fragment();
                const auto format=fragment.charFormat();
                if (!format.isAnchor()) speaker+=fragment.text();
                else if (format.anchorHref().startsWith("trace:")) {
                    require(trace.isEmpty() && fragment.text()==QStringLiteral("查看执行过程"),
                            "Invalid or duplicate execution link on a message");
                    trace=format.anchorHref();
                }
            }
            const QRectF rect(transcript->cursorRect(cell.firstCursorPosition()).topLeft(),
                              QSizeF(table->format().columnWidthConstraints().last().rawValue(),10));
            if (speaker.trimmed()==QStringLiteral("你")) {
                bool valid=false;
                const int row=trace.section('/',-1).toInt(&valid);
                require(trace.indexOf('/')>QStringLiteral("trace:").size() && valid && row>=0 &&
                        !traceLinks.contains(trace),
                        "Missing or reused execution link on a user message");
                traceLinks.insert(trace);
                user=rect;
            } else {
                require(trace.isEmpty(),"Execution link attached to a non-user message");
                if (speaker==QStringLiteral("助手")) assistant=rect;
            }
            for (auto it=table->cellAt(0,0).firstCursorPosition().block().begin();!it.atEnd();++it) {
                const auto href=it.fragment().charFormat().anchorHref();
                if (href.startsWith("thinking:") && !links.contains(href)) links<<href;
            }
        }
        require(traceLinks.size()==2,"Expected a distinct execution link on each of the two user requests");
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
    void layout() {
        QCoreApplication::sendPostedEvents(window_,QEvent::MetaCall);
        QCoreApplication::sendPostedEvents(nullptr,QEvent::LayoutRequest);
    }
    void mouse(QEvent::Type type,QPoint pos,Qt::MouseButton button,Qt::MouseButtons down) {
        QMouseEvent event(type,QPointF(pos),QPointF(window_->mapToGlobal(pos)),button,down,Qt::NoModifier);
        event.ignore();
        QCoreApplication::sendEvent(window_,&event);
        require(event.isAccepted(),QString("Inspector divider rejected mouse event %1 at (%2,%3)")
                .arg(int(type)).arg(pos.x()).arg(pos.y()));
    }
    void beginLayoutCheck() {
        auto* left=widget<QDockWidget>("HierarchyUI");
        auto* middle=window_->centralWidget();
        auto* right=widget<QDockWidget>("AgentInspectorUI");
        window_->resize(2048,1050);
        layout();
        require(window_->grab().save(root_+"/execution-wide.png"),"Wide execution capture failed");
        const auto near=[this](int width,int percent) {
            return qAbs(100*width-percent*window_->width())<=window_->width();
        };
        require(window_->width()==2048 && near(left->width(),15) && near(middle->width(),48) && near(right->width(),37),
                QString("Unexpected execution widths %1 / %2 / %3 of %4")
                    .arg(left->width()).arg(middle->width()).arg(right->width()).arg(window_->width()));
        window_->resize(1120,768);
        layout();
        if (window_->width()!=1120) {
            const auto widths=[](auto&& self, QLayout* layout) -> QString {
                QStringList parts;
                for (int i=0;i<layout->count();++i) {
                    auto* item=layout->itemAt(i);
                    const auto width=item->minimumSize().width();
                    if (!width) continue;
                    auto* w=item->widget();
                    const auto name=w ? w->objectName() : QString{};
                    const auto line=(name.isEmpty() ? QString::number(i) : name)+"="+QString::number(width);
                    parts.append(item->layout() ? line+"("+self(self,item->layout())+")" : line);
                }
                return parts.join(' ');
            };
            std::fprintf(stderr,"Replay minimum widths: %s\n",qPrintable(widths(widths,widget<QWidget>("traceWorkspace")->layout())));
        }
        require(window_->width()==1120 && left->width()>=left->minimumWidth() && right->width()>=right->minimumWidth() &&
                middle->width()*3>=window_->width(),
                QString("Narrow window squeezed the execution panes: window %1, widths %2 / %3 / %4, minima %5 / %6 / %7, chat %8, trace %9")
                    .arg(window_->width()).arg(left->width()).arg(middle->width()).arg(right->width())
                    .arg(left->minimumWidth()).arg(middle->minimumSizeHint().width()).arg(right->minimumWidth())
                    .arg(widget<QWidget>("SessionUIPanel")->minimumSizeHint().width())
                    .arg(widget<QWidget>("traceWorkspace")->minimumSizeHint().width()));
        for (auto name : {"sessionTree","agentTimeline","workbenchTurn","traceReplay","agentDetails"}) {
            auto* item=widget<QWidget>(name);
            if (auto* area=qobject_cast<QAbstractScrollArea*>(item)) item=area->viewport();
            require(item->isVisibleTo(window_) && !item->visibleRegion().isEmpty() &&
                    window_->rect().contains(QRect(item->mapTo(window_,QPoint()),item->size())),
                    QString("Narrow execution control clipped: ")+name);
        }
        window_->resize(2048,1050);
        layout();
        beforeDrag_=right->width();
        const QPoint start((middle->geometry().right()+right->x()+1)/2,right->geometry().center().y());
        require(window_->isSeparator(start),QString("No divider at (%1,%2), middle ends at %3, inspector starts at %4")
                .arg(start.x()).arg(start.y()).arg(middle->geometry().right()).arg(right->x()));
        dragEnd_=start+QPoint(100,0);
        mouse(QEvent::MouseButtonPress,start,Qt::LeftButton,Qt::LeftButton);
        mouse(QEvent::MouseMove,dragEnd_,Qt::NoButton,Qt::LeftButton);
        // Leave the button held across the host frame.
        phase_=Dragging;
    }
    int finishLayoutCheck() {
        auto* middle=window_->centralWidget();
        auto* right=widget<QDockWidget>("AgentInspectorUI");
        // A pending host tick can precede Qt's zero timer for the separator.
        // Dispatch pending events once, without waiting for any width change.
        const int onEntry=right->width();
        QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
        const int held=right->width();
        mouse(QEvent::MouseButtonRelease,dragEnd_,Qt::LeftButton,Qt::NoButton);
        layout();
        const int adjusted=right->width();
        require(held<beforeDrag_-50 && adjusted<beforeDrag_-50,
                QString("Inspector divider did not move (before %1, next frame %2, held %3, released %4)")
                    .arg(beforeDrag_).arg(onEntry).arg(held).arg(adjusted));
        window_->resize(1120,768);
        layout();
        require(window_->width()==1120 && right->width()<adjusted,"Narrow window did not constrain the adjusted inspector");
        window_->resize(2048,1050);
        layout();
        require(window_->width()==2048 && qAbs(right->width()-adjusted)<=1,
                QString("Resizing reset the adjusted inspector (%1 -> %2)").arg(adjusted).arg(right->width()));
        auto* tree=widget<QTreeWidget>("sessionTree");
        tree->setCurrentItem(SessionTreeDriver::row(tree,sid_));
        layout();
        require(SessionTreeDriver::row(tree,sid_)->child(0)->childCount()==2,
                "Leaving the first replay did not restore the latest turn's children");
        require(!right->isVisibleTo(window_) && widget<QTextBrowser>("messageHistory")->isVisibleTo(window_) &&
                middle->geometry().right()==window_->contentsRect().right(),"Conversation retained empty inspector space");
        return adjusted;
    }
    void verify() {
        const auto turns = history_->Turns(sid_);
        require(turns.size() == 2, "Expected exactly two parent turns");
        const auto one = turns[0].root, two = turns[1].root;
        require(history_->Agents(one).size() == 1 && history_->Agents(two).size() == 3,
                "Incorrect dynamic delegation counts");
        const auto first = marker("first"), left = marker("left"), right = marker("right");
        int adjusted=0;
        if (phase_==Dragging) {
            adjusted=finishLayoutCheck();
        } else {
            const bool offline=qEnvironmentVariableIsSet("AGENT_TRACE_PROTOCOL");
            if (offline) verifyConversation();
            else window_->grab().save(root_+(restore_?"/restored-chat.png":"/fresh-chat.png"));
            inspect(one, first, {left, right});
            if (!restore_ && offline) return beginLayoutCheck();
        }
        inspect(two, QStringLiteral("子任务回执"), {first});
        if (adjusted) {
            layout();
            require(qAbs(widget<QDockWidget>("AgentInspectorUI")->width()-adjusted)<=1,
                    "Opening another round reset the manually adjusted inspector");
        }
        QSet<QString> childMarkers;
        QJsonArray report;
        QJsonObject proof;
        const auto runs = runs_->Records(sid_);
        require(runs.size()==2, "Delegation repeated or lost a child run");
        for (const auto& turn : turns)
            for (const auto& node : history_->Agents(turn.root)) {
                auto ref = turn.root;
                ref.taskId = node.taskId;
                QJsonArray events, nativeItems;
                QString tools;
                qint64 lastSequence = 0;
                for (const auto& e : history_->Timeline(ref)) {
                    require(e.sequence>lastSequence && e.observedMs>0 && e.taskId==ref.taskId, "Invalid trace identity or ordering");
                    lastSequence=e.sequence;
                    events.append(QJsonObject{{"seq", e.sequence},
                                              {"kind", e.kind},
                                              {"item", e.itemId},
                                              {"text", e.text},
                                              {"ms", e.observedMs}});
                    if (e.kind == "tool-result") tools += e.text;
                    if (ref.taskId.isEmpty()) {
                        // Receipt order relative to native items is different when the run ledger loads first.
                        if (e.kind=="receipt") {
                            const auto key="receipt/"+e.itemId;
                            require(!proof.contains(key), "Duplicate child receipt");
                            proof[key]=QJsonObject{{"turn",ref.parentTurnId},{"text",e.text},{"ms",e.observedMs}};
                        } else {
                            nativeItems.append(QJsonObject{{"kind",e.kind},{"item",e.itemId},{"text",e.text},
                                                           {"target",e.toolTarget},{"outcome",e.outcome}});
                        }
                    }
                }
                if (ref.taskId.isEmpty()) {
                    proof["turn/"+ref.parentTurnId]=QJsonObject{{"session",sid_},{"thread",ref.parentThreadId},{"items",nativeItems}};
                } else {
                    AgentRunRecord run;
                    for (const auto& r : runs) if (r.taskId==ref.taskId) run=r;
                    require(run.status=="completed" && run.parentThreadId==ref.parentThreadId &&
                            !run.threadId.isEmpty() && !run.turnId.isEmpty() &&
                            run.receipt["task_id"]==ref.taskId && run.receipt["status"]==run.status &&
                            proof.contains("receipt/"+ref.taskId), "Child receipt not bound to parent");
                    proof["child/"+ref.taskId]=QJsonObject{{"thread",run.threadId},{"turn",run.turnId},
                        {"parent",ref.parentTurnId},{"receipt",run.receipt},{"started",run.startedMs},{"ended",run.updatedMs}};
                    if (restore_) {
                        require(tools.isEmpty() && events.size()==2 && events.first().toObject()["kind"]=="created" &&
                                events.last().toObject()["item"]=="completed", "Temporary thread replayed live operations");
                        tools = run.result;
                    }
                    const bool l = tools.contains(left), r = tools.contains(right);
                    require(l != r, "Expected a single distinct read result per child: " + tools.left(400));
                    const auto evidence=QString::fromUtf8(QJsonDocument(run.receipt["evidence"].toArray()).toJson());
                    require(evidence.contains(l ? left : right) && !evidence.contains(l ? right : left) &&
                            !evidence.contains(first), "Bound child evidence differs from tool result");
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
        // Compare native items in order and the entire durable child receipts.
        // Live arrival times and ephemeral streams are not stored in an app-side mirror.
        const auto path = root_ + "/trace-proof.json";
        if (restore_) {
            QFile f(path);
            require(f.open(QIODevice::ReadOnly) && QJsonDocument::fromJson(f.readAll()).object() == proof,
                    "Native item identities, ordering or child receipts changed on restart");
        } else {
            QSaveFile f(path);
            const auto bytes=QJsonDocument(proof).toJson();
            require(f.open(QIODevice::WriteOnly) && f.write(bytes)==bytes.size() && f.commit(),"Cannot save trace proof");
        }
        QSaveFile f(root_ + (restore_ ? "/restored.json" : "/fresh.json"));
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
               AgentGetModule(api, sessions_, SessionModule) && AgentGetModule(api, tasks_, AgentTaskModule) &&
               AgentGetModule(api, runs_, AgentRunModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        for (auto* w : QApplication::topLevelWidgets())
            if ((window_ = qobject_cast<QMainWindow*>(w))) break;
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (phase_ == Done || updating_) return;
        QScopedValueRollback<bool> guard(updating_,true);
        try {
            advance();
        } catch (const std::exception& error) {
            phase_ = Done;
            std::fprintf(stderr, "TraceRounds %s failed: %s\n", restore_ ? "restored" : "fresh", error.what());
            std::fflush(stderr);
            QApplication::exit(1);
        }
    }
    void advance() {
        require(window_ && elapsed_.elapsed() < 480000, "Two-round acceptance timed out");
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
                    const auto status=widget<QLabel>("sessionStatus")->text();
                    require(status.contains("first.txt") && status.contains(QStringLiteral("已用时")) &&
                            !status.contains("PRIVATE-FIXTURE"), "Instant tool receipt lost before the end of the turn");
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
                        const auto status=widget<QLabel>("sessionStatus")->text();
                        require(status.contains(QStringLiteral("等待模型响应")) && status.contains(QStringLiteral("已用时")),
                                "Model wait or elapsed time missing during public progress");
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
            if (qEnvironmentVariableIsSet("AGENT_TRACE_PROTOCOL")) {
                auto* tree=widget<QTreeWidget>("sessionTree");
                auto* session=SessionTreeDriver::row(tree,sid_);
                auto* primary=session->child(0);
                tree->setCurrentItem(primary);
                auto* picker=widget<QComboBox>("workbenchTurn");
                const auto previous=history_->Turns(sid_).first().root.parentTurnId;
                const int index=picker->findData(previous);
                require(index>=0,"Prior round unavailable during the new request");
                picker->setCurrentIndex(index);
                QMetaObject::invokeMethod(picker,"activated",Qt::DirectConnection,Q_ARG(int,index));
                const auto live=[&] {
                    return primary->text(0).contains(QStringLiteral("第二轮")) &&
                           !primary->text(1).contains(QStringLiteral("本轮已结束"));
                };
                require(live() && picker->currentData()==previous && primary->childCount()==0,
                        "Historical selection replaced the current goal or active status");
                tree->setCurrentItem(session);
                require(live(),"Leaving a replay restored a stale goal or terminal status");
            }
            phase_ = Second;
        } else
            verify();
    }
    void Release(AgentApp::AgentViewApi*) noexcept override {}
};
} // namespace
AgentViewInstance(TraceRoundsView)
