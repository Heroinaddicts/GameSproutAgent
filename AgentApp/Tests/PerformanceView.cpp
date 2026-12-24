#include "IModelSettings.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include "ReplayFont.h"
#include <QCryptographicHash>
#include <QFile>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QMainWindow>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QScrollBar>
#include <QTextBlock>
#include <QTextBrowser>
#include <QTreeWidget>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <thread>
#ifdef Q_OS_WIN
#include <psapi.h>
#endif

namespace {
using namespace std::chrono;
qint64 micros() { return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count(); }
void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}
QString digest(const QString& text) {
    return QString::fromLatin1(QCryptographicHash::hash(text.toUtf8(), QCryptographicHash::Sha256).toHex());
}

// A producer independent of the GUI event loop timestamps delivery of a real key
// to the draft editor. Paint events and forced viewport grabs are counted separately.
class Monitor final : public QObject {
    QPointer<QPlainTextEdit> input_;
    std::jthread sender_;
    QFile log_;
    qint64 origin_ = 0;
    qint64 lastSample_ = 0;
public:
    int paints = 0;
    int changes = 0;
    int notifications = 0;

    void write(const char* stage, QJsonObject fields = {}) {
        fields["atUs"] = micros() - origin_;
        fields["event"] = stage;
        fields["paints"] = paints;
        fields["changes"] = changes;
        fields["notifications"] = notifications;
#ifdef Q_OS_WIN
        PROCESS_MEMORY_COUNTERS_EX mem{};
        if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&mem), sizeof(mem))) {
            fields["workingSet"] = qint64(mem.WorkingSetSize);
            fields["peakWorkingSet"] = qint64(mem.PeakWorkingSetSize);
            fields["privateBytes"] = qint64(mem.PrivateUsage);
        }
#endif
        log_.write(QJsonDocument(fields).toJson(QJsonDocument::Compact) + '\n');
        log_.flush();
    }
    void begin(const QDir& root, QTextBrowser* view, QPlainTextEdit* editor) {
        input_ = editor;
        origin_ = micros();
        log_.setFileName(root.filePath("metrics.jsonl"));
        check(log_.open(QIODevice::WriteOnly|QIODevice::NewOnly), "metrics output unavailable");
        view->viewport()->installEventFilter(this);
        connect(view->document(), &QTextDocument::contentsChanged, this, [this]{ ++changes; });
        write("launch", {{"font", view->font().family()}, {"qt", qVersion()}});
        sender_ = std::jthread([this](std::stop_token stop) {
            while (!stop.stop_requested()) {
                QMetaObject::invokeMethod(this, [this, sent = micros()] {
                    if (!input_ || !log_.isOpen()) return;
                    const auto received = micros();
                    QKeyEvent press(QEvent::KeyPress, Qt::Key_Right, Qt::NoModifier);
                    QKeyEvent release(QEvent::KeyRelease, Qt::Key_Right, Qt::NoModifier);
                    QApplication::sendEvent(input_, &press);
                    QApplication::sendEvent(input_, &release);
                    const auto end = micros();
                    log_.write("{\"event\":\"key\",\"atUs\":" + QByteArray::number(sent-origin_)
                        + ",\"lagUs\":" + QByteArray::number(received-sent)
                        + ",\"dispatchUs\":" + QByteArray::number(end-received) + "}\n");
                    if (end-lastSample_ > 1000000) {
                        lastSample_ = end;
                        write("sample");
                    }
                }, Qt::QueuedConnection);
                std::this_thread::sleep_for(20ms);
            }
        });
    }
    void stop() {
        if (sender_.joinable()) { sender_.request_stop(); sender_.join(); }
        log_.close();
    }
    bool eventFilter(QObject*, QEvent* event) override {
        if (event->type() == QEvent::Paint) ++paints;
        return false;
    }
};

class PerformanceView final : public AgentApp::IAgentView {
    enum Phase { Start, Saving, Open, Loading, Switching, Paging, Reading, Streaming, Terminal, Done };
    Phase phase_ = Start;
    QDir root_;
    QJsonObject plan_;
    QMainWindow* window_ = nullptr;
    QTreeWidget* tree_ = nullptr;
    QTextBrowser* browser_ = nullptr;
    QPlainTextEdit* editor_ = nullptr;
    QPushButton* steer_ = nullptr;
    IProjectModule* projects_ = nullptr;
    IModelSettings* models_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    Monitor monitor_;
    quint64 token_ = 0;
    QString failure_, selected_;
    int switched_ = 0, y_ = 0, anchor_ = 0;
    qint64 switchAt_ = 0;
    bool acknowledged_ = false;

    int count() const { return plan_["messages"].toInt(); }
    static QString history(int n) {
        return QStringLiteral("历史 t0 record %1 / stable text").arg(n,5,10,QChar('0'));
    }
    void mark(const char* event, QJsonObject fields = {}) {
        fields["width"] = window_->width();
        fields["height"] = window_->height();
        fields["characters"] = browser_->document()->characterCount();
        monitor_.write(event, fields);
    }
    void select(const QString& id) {
        auto* project = tree_->topLevelItem(0);
        for (int i=0; project && i<project->childCount(); ++i) {
            auto* row = project->child(i);
            if (row->data(0,Qt::UserRole) != id) continue;
            switchAt_ = micros();
            tree_->setCurrentItem(row);
            return;
        }
        throw std::runtime_error("missing navigation row");
    }
    void verify(const QJsonArray& messages, bool final) {
        check(messages.size() == count()+4, "lost or duplicated row");
        const auto start = micros();
        const auto frame = browser_->viewport()->grab();
        const auto grabUs = micros()-start;
        check(!frame.isNull(), "transcript viewport not painted");
        const auto plain = browser_->toPlainText();
        qsizetype pos = 0;
        QJsonArray hashes;
        for (int i=0; i<messages.size(); ++i) {
            const auto row = messages.at(i).toObject();
            auto text = row["text"].toString();
            if (i<count()) {
                check(row["id"] == "m"+QString::number(i) && row["role"]=="user" &&
                      row["turnId"] == (i<count()/2?"older":"recent") && text==history(i), "history order changed");
            } else {
                static const QStringList ids{"prompt", "tool0", "tool1", "answer"};
                static const QStringList roles{"user","tool","tool","assistant"};
                const auto index=i-count();
                check(row["turnId"]=="live" && row["id"]==ids[index] && row["role"]==roles[index], "live row order changed");
                hashes.append(digest(text));
            }
            // Each A-line ends in exactly one Markdown soft break. This
            // fixture has no hard breaks, blank lines or other markup.
            if (final && row["role"]=="assistant") text.replace('\n',' ');
            const auto found=plain.indexOf(text,pos);
            if (found < pos) {
                const auto begin=plain.indexOf(text.left(32),pos);
                qsizetype n=0;
                while (begin>=0 && n<text.size() && n+begin<plain.size() && text[n]==plain[n+begin]) ++n;
                monitor_.write("mismatch",{{"row",i},{"prefixAt",begin},{"firstDifference",n},
                    {"expectedSize",text.size()},{"plainSize",plain.size()},
                    {"expectedCode",n<text.size()?int(text[n].unicode()):-1},
                    {"actualCode",begin>=0 && n+begin<plain.size()?int(plain[n+begin].unicode()):-1},
                    {"rawHash",digest(row["text"].toString())}});
            }
            check(!text.isEmpty() && found>=pos, "visible body lost, reordered or truncated");
            pos=found+text.size();
        }
        check(browser_->textCursor().selectedText()==selected_, "selection lost while reading");
        check(browser_->verticalScrollBar()->value()<browser_->verticalScrollBar()->maximum(), "forced tail following");
        const auto visible = browser_->cursorForPosition(QPoint(30, 10)).blockNumber();
        check(qAbs(visible-anchor_)<=1 && qAbs(browser_->verticalScrollBar()->value()-y_)<=browser_->fontMetrics().height(),
              "reader anchor moved");
        monitor_.write(final?"verified":"preview-verified",{{"rowHashes",hashes},{"plainHash",digest(plain)},{"grabUs",grabUs},
                       {"selection",selected_},{"topBlock",visible},{"scroll",browser_->verticalScrollBar()->value()}});
    }
    void step() {
        if (!window_) {
            for (auto* w : QApplication::topLevelWidgets())
                if (w->isVisible() && qobject_cast<QMainWindow*>(w)) window_ = qobject_cast<QMainWindow*>(w);
            if (!window_) return;
            window_->resize(1506,952);
            tree_ = window_->findChild<QTreeWidget*>("sessionTree");
            browser_ = window_->findChild<QTextBrowser*>("messageHistory");
            editor_ = window_->findChild<QPlainTextEdit*>("messageInput");
            steer_ = window_->findChild<QPushButton*>("steerNowButton");
            check(tree_ && browser_ && editor_ && steer_, "missing desktop controls");
            monitor_.begin(root_,browser_,editor_);
            token_=sessions_->Subscribe([this] { ++monitor_.notifications; });
        }
        if (!failure_.isEmpty()) throw std::runtime_error(failure_.toStdString());
        // Do not pull or scan snapshots while the long stream is in flight.
        if (phase_==Streaming || phase_==Terminal) {
            // Workspace updates this control after applying the transcript.
            // The Session snapshot can become idle before that UI pass.
            if (steer_->isVisible() != (phase_==Streaming)) return;
            const auto last = browser_->document()->lastBlock();
            if (!last.text().endsWith("END-OF-STREAM")) return;
        }
        const auto state = sessions_->Snapshot();
        const auto rows = state["messages"].toArray();
        const auto owner = state["threadId"].toString();
        if (phase_==Start) {
            if (!projects_->ProjectsReady() || !state["ready"].toBool()) return;
            phase_=Saving;
            const AgentModelSettings models{{{"replay","Replay","http://127.0.0.1:9/fixture","fixture-model",{},0}}, "replay"};
            QString error;
            check(models_->SaveModelSettings(models, error, [this](QString e){failure_=e;phase_=Open;}),
                  "cannot configure offline provider");
        } else if (phase_==Open) {
            phase_=Loading;
            monitor_.write("open");
            projects_->OpenProject(root_.filePath("work"),{},[this](QString e){failure_=e;});
        } else if (phase_==Loading || phase_==Switching) {
            if (!state["canSend"].toBool() || state["busy"].toBool() ||
                state["threads"].toArray().size()!=plan_["threads"].toInt() ||
                !tree_->topLevelItemCount() || tree_->topLevelItem(0)->childCount()!=plan_["threads"].toInt()) return;
            const bool other=switched_%2;
            if (owner!=(other?"t1":"t0") || rows.size()!=(other?1:count()-count()/2)) return;
            const auto last = rows.last().toObject()["text"].toString();
            if (!browser_->document()->lastBlock().text().endsWith(last)) return;
            if (phase_==Loading) mark("loaded");
            else monitor_.write("switch",{{"elapsedUs",micros()-switchAt_},{"owner",owner}});
            if (switched_<plan_["switches"].toInt()) {
                ++switched_;
                phase_=Switching;
                return select(other?"t0":"t1");
            }
            check(!other && state["hasMore"].toBool(), "history cursor missing");
            const auto* bar=browser_->verticalScrollBar();
            check(bar->maximum()>0 && bar->value()==bar->maximum(), "latest history not following tail");
            phase_=Paging;
            monitor_.write("more");
            sessions_->More();
        } else if (phase_==Paging) {
            if (state["hasMore"].toBool() || rows.size()!=count()) return;
            auto cursor=browser_->document()->find(history(count()/2));
            if (cursor.isNull() || browser_->document()->find(history(0)).isNull()) return;
            mark("history");
            browser_->setTextCursor(cursor);
            browser_->ensureCursorVisible();
            selected_=cursor.selectedText();
            phase_=Reading;
        } else if (phase_==Reading) {
            check(selected_==history(count()/2),"failed to select stable row");
            y_=browser_->verticalScrollBar()->value();
            anchor_=browser_->cursorForPosition(QPoint(30,10)).blockNumber();
            check(y_<browser_->verticalScrollBar()->maximum(),"not reading history");
            phase_=Streaming;
            monitor_.write("send");
            sessions_->Send(QStringLiteral("开始测试"),{},[this](QJsonObject receipt,QString error) {
                if (acknowledged_ || receipt["clientUserMessageId"].toString().isEmpty()) failure_="invalid submission receipt";
                else { failure_=error; acknowledged_=true; }
            });
        } else if (phase_==Streaming || phase_==Terminal) {
            const bool final=phase_==Terminal;
            if (!acknowledged_ || state["busy"].toBool()==final || rows.size()!=count()+4 ||
                !rows.last().toObject()["text"].toString().endsWith("END-OF-STREAM")) return;
            if (final && browser_->document()->find("verified-0").isNull()) return;
            mark(final?"completed":"preview");
            verify(rows,final);
            if (!final) {
                phase_=Terminal;
                QFile done(root_.filePath("stream-checked"));
                check(done.open(QIODevice::WriteOnly|QIODevice::NewOnly),"stream handshake");
                return;
            }
            check(state["queued"].toArray().isEmpty() && editor_->toPlainText().isEmpty(), "unexpected input");
            for (auto v : state["threads"].toArray())
                check(v.toObject()["status"]!="active", "unfinished thread");
            phase_=Done;
            monitor_.write("done");
            QCoreApplication::quit();
        }
    }
    bool Initialize(AgentApp::AgentViewApi* api) override {
        if (!AgentGetModule(api, projects_, ProjectModule) || !AgentGetModule(api, sessions_, SessionModule)) return false;
        models_=dynamic_cast<IModelSettings*>(projects_);
        return models_!=nullptr;
    }
    bool Launch(AgentApp::AgentViewApi*) override {
        root_=QDir(qEnvironmentVariable("AGENT_FIXTURE_ROOT"));
        QFile plan(root_.filePath("plan.json"));
        if (!root_.isAbsolute() || QFileInfo(projects_->DataDirectory())!=QFileInfo(root_.filePath("profile")) ||
            QGuiApplication::platformName()!="offscreen" || !plan.open(QIODevice::ReadOnly)) return false;
        plan_=QJsonDocument::fromJson(plan.readAll()).object();
#ifdef Q_OS_WIN
        installOffscreenFont(check);
#endif
        return !plan_.isEmpty();
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (phase_==Done) return;
        try { step(); }
        catch (const std::exception& error) {
            monitor_.write("failure",{{"phase",int(phase_)},{"reason",QString::fromUtf8(error.what())}});
            std::fprintf(stderr,"PerformanceView phase %d: %s\n",int(phase_),error.what());
            phase_=Done;
            QCoreApplication::exit(1);
        }
    }
    void Release(AgentApp::AgentViewApi*) override {
        monitor_.stop();
        if (token_) sessions_->Unsubscribe(token_);
    }
};
}
AgentViewInstance(PerformanceView)
