#include "DispatchFixtureAdapter.h"
#include "ISessionModule.h"
#include "IToolRunModule.h"

#include <QVariant>
#include <QApplication>
#include <QDesktopServices>
#include <QDialog>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QMainWindow>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPixmap>
#include <QScrollBar>
#include <QSet>
#include <QUuid>
#include <QTextBlock>
#include <QTextBrowser>
#include <QUrl>
#include <cstdio>
#include <optional>
#include <stdexcept>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

class ReplyUrlProbe final : public QObject {
    Q_OBJECT
public:
    QList<QUrl> requests;
public slots:
    void capture(const QUrl& url) { requests.append(url); }
};

namespace {
void check(bool ok, const QString& message) {
    if (!ok) throw std::runtime_error(message.toStdString());
}

class ReplyDocumentsView final : public AgentApp::IAgentView {
    DispatchFixtureAdapter* adapter_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    IToolRunModule* tools_ = nullptr;
    bool published_ = false;
    QMainWindow* window_ = nullptr;
    QTextBrowser* chat_ = nullptr;
    ReplyUrlProbe urls_;
    QElapsedTimer clock_;
    const QString pass_ = qEnvironmentVariable("AGENT_DISPATCH_PASS");
    const QStringList textFiles_{"LOGIC_LAYER_GAP.md", "modules.csv", "interfaces.csv", "checks.csv", "totals.csv"};
    const QStringList files_ = textFiles_ + QStringList{QStringLiteral("角色模型.fbx"), QStringLiteral("数据.zip"), "model-data"};
    const QString heading_ = QStringLiteral("相关文件");
    const QString folder_ = QStringLiteral("打开文件夹");
    const QString copy_ = QStringLiteral("复制路径");
    const QString html_ = QStringLiteral("模块关系图.html");
    const QString open_ = QStringLiteral("打开文件");
    const QString previewLink_ = QStringLiteral("预览");
    const QString request_ = QStringLiteral("画一张可以点开具体策划的模块关系图");
    QString main_, child_, directory_, stale_;
    std::optional<QDir> mapped_;
    QString publishedName_ = "asset.customformat";
    int step_ = 0, opened_ = 0, preview_ = 0;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        adapter_ = api->GetAgentModule<DispatchFixtureAdapter>("CodexAdapterModule");
        return adapter_ && AgentGetModule(api, sessions_, SessionModule) && AgentGetModule(api, tools_, ToolRunModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        for (auto* w : QApplication::topLevelWidgets())
            if ((window_ = qobject_cast<QMainWindow*>(w))) break;
        check(window_, "Missing desktop");
        window_->setAttribute(Qt::WA_DontShowOnScreen);
        window_->resize(1360, 940);
        chat_ = window_->findChild<QTextBrowser*>("messageHistory");
        check(chat_ && !chat_->openExternalLinks() && !chat_->openLinks(), "Unsafe or missing transcript");
        QDesktopServices::setUrlHandler("file", &urls_, "capture");
        const auto profile = QCoreApplication::instance()->property("agentapp.dataDirectory").toString();
        check(QDir::isAbsolutePath(profile) && sessions_->Sessions("p").size() == 1, "Expected isolated main session");
        main_ = sessions_->Sessions("p").first().id;
        directory_ = QDir::cleanPath(profile + "/../report files");
        if (pass_ == "reply-documents") {
            check(QDir().mkpath(directory_), "Cannot create external report directory");
            for (const auto& name : files_ + QStringList{"user-only.md", "stream-only.csv"}) {
                QFile file(directory_ + "/" + name);
                QByteArray bytes = name.endsWith(".md") ? "# Gap report\n\n" : "name,value\n";
                bytes += QString("fixture,%1\n").arg(name).toUtf8();
                if (files_.contains(name) && !textFiles_.contains(name)) bytes = QByteArray::fromHex("0001ff0200");
                check(file.open(QIODevice::WriteOnly | QIODevice::NewOnly) && file.write(bytes) == bytes.size(),
                      "Cannot prepare " + name);
            }
            QFile html(directory_ + "/" + html_);
            const QByteArray page("<!doctype html><meta charset=utf-8><title>Map</title>");
            check(html.open(QIODevice::WriteOnly | QIODevice::NewOnly) && html.write(page) == page.size(),
                  "Cannot create HTML fixture");
        } else {
            check(pass_ == "restore-documents", "Unexpected fixture pass");
            step_ = 3;
        }
        clock_.start();
    }
    QString quoted(const QString& name) const {
        return "`" + QDir::toNativeSeparators(directory_ + "/" + name) + "`";
    }
    QString answer() const {
        auto result = QStringLiteral("## 核对结果\n\n") +
            QStringLiteral("本轮只核对模块职责和调用关系，未修改源文件。\n\n").repeated(60) +
            QStringLiteral("## 报告与数据\n\n");
        result += QStringLiteral("- 完整报告：") + quoted(files_.first()) + "\n";
        const auto csv = QUrl::toPercentEncoding(directory_ + "/" + files_[1], "/:");
        result += QStringLiteral("- [模块数据](") + QString::fromLatin1(csv) + ")\n";
        for (const auto& name : files_.mid(2)) result += "- " + quoted(name) + "\n";
        result += QStringLiteral("\n结果：全部通过\n\n输出：成功\n\n");
        result += QStringLiteral("附件：") + directory_ + "/" + files_.last() + "\n";
        result += QStringLiteral("已检查源文件：") + quoted("ignored.cpp") + "\n";
        result += QStringLiteral("暂存路径：`@output/unfinished.bin`\n");
        return result + "\n" + quoted(files_.last()) +
            "\n\n`../report files/user-only.md`  `https://example.invalid/remote.csv`"
            "\n\n```text\n" + quoted("fenced.csv") + "\n" + quoted("ignored.exe") + "\n```" +
            "\n\n`\\\\server.invalid\\share\\unc.md`  `\\\\?\\C:\\fixture\\device.csv`"
            "\n\n[forged](replydoc:preview/invalid)\n\n[remote](https://example.invalid/r.html)"
            "\n\n[forged](replydoc:open/invalid)\n\nEND-OF-REPLY";
    }
    QList<QTextFragment> links(const QString& caption = {}) const {
        QList<QTextFragment> found;
        for (auto b = chat_->document()->begin(); b.isValid(); b = b.next()) {
            for (auto i = b.begin(); !i.atEnd(); ++i) {
                const auto f = i.fragment();
                if (f.charFormat().anchorHref().startsWith("replydoc:") &&
                    (caption.isEmpty() || f.text().trimmed() == caption)) found.append(f);
            }
        }
        return found;
    }
    void click(const QString& caption, qsizetype index = 0) const {
        const auto targets = links(caption);
        check(index >= 0 && index < targets.size() && caption != copy_, "Missing or unsafe action " + caption);
        const auto& f = targets[index];
        const auto prefix = caption == folder_ ? "replydoc:folder/" :
                            caption == previewLink_ ? "replydoc:preview/" : "replydoc:open/";
        check(f.charFormat().anchorHref().startsWith(prefix),
              "Unexpected action for " + caption);
        QTextCursor cursor(chat_->document());
        cursor.setPosition(f.position() + 1);
        chat_->setTextCursor(cursor);
        chat_->ensureCursorVisible();
        const auto point = chat_->cursorRect(cursor).center();
        auto* surface = chat_->viewport();
        const auto global = surface->mapToGlobal(point);
        check(surface->rect().contains(point) && chat_->anchorAt(point) == f.charFormat().anchorHref(),
              "Card link not clickable " + caption);
        QMouseEvent down(QEvent::MouseButtonPress, QPointF(point), QPointF(global), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent up(QEvent::MouseButtonRelease, QPointF(point), QPointF(global), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(surface, &down);
        QCoreApplication::sendEvent(surface, &up);
    }
    void checkCard(const QString& text) {
        const auto card = text.indexOf(heading_);
        const auto extra = pass_ == "restore-documents" ? 1 : 0;
        check(text.section(request_, 0, 0).count(heading_) == 1 && card > text.indexOf("END-OF-REPLY") &&
              QDir::fromNativeSeparators(text.sliced(card)).contains(directory_), "Wrong card placement or external directory");
        for (const QString name : {"fenced.csv", "unc.md", "ignored.exe", "device.csv"})
            check(!text.sliced(card).contains(name), "Unexpected document in card " + name);
        QSet<QString> opens, copies;
        for (const auto& name : files_) {
            const auto entries = links(name);
            check(entries.size() == 1 && entries.first().position() > card, "Missing or duplicated file link " + name);
            opens.insert(entries.first().charFormat().anchorHref());
        }
        for (const auto& f : links(copy_)) {
            check(f.charFormat().anchorHref().startsWith("replydoc:copy/"), "Wrong copy action");
            copies.insert(f.charFormat().anchorHref());
        }
        check(links(folder_).size() == 1 + extra, "Unexpected number of folder links");
        check(opens.size() == files_.size() && links(open_).size() == files_.size() + extra &&
              copies.size() == files_.size() + extra && links(previewLink_).size() == textFiles_.size() &&
              links().size() == 3 * files_.size() + textFiles_.size() + 1 + 4 * extra,
              "Missing, duplicate or untrusted document actions");
        stale_ = links(files_.first()).first().charFormat().anchorHref();
    }
    void checkHtml(const QString& text) const {
        const auto start = chat_->document()->find(request_);
        check(!start.isNull() && text.count(html_) == 1 && links(html_).size() == 1 &&
              links(previewLink_).size() == textFiles_.size(),
              "HTML reply missing its file card or repeating the raw path");
        for (const auto& caption : {html_, open_, folder_, copy_}) {
            const auto actions = links(caption);
            check(actions.size() == (caption == folder_ ? 2 : caption == html_ ? 1 : files_.size() + 1) &&
                  actions.last().position() >= start.selectionEnd(), "Missing HTML action " + caption);
        }
        check(links(copy_).last().charFormat().anchorHref().startsWith("replydoc:copy/"), "Wrong HTML copy link");
        const auto capture = qEnvironmentVariable("AGENT_REPLY_CARD_CAPTURE");
        if (!capture.isEmpty() && pass_ == "reply-documents") {
            chat_->verticalScrollBar()->setValue(chat_->verticalScrollBar()->maximum());
            check(chat_->viewport()->grab().save(capture), "Cannot save offscreen transcript");
        }
    }
    bool received(const QString& path) {
        if (urls_.requests.isEmpty()) return false;
        // Compare the URL spelling, since a UNC alias can refer to the same file.
#ifdef Q_OS_WIN
        constexpr auto pathCase = Qt::CaseInsensitive;
#else
        constexpr auto pathCase = Qt::CaseSensitive;
#endif
        check(urls_.requests.size() == 1 && urls_.requests.first().isLocalFile() &&
              QDir::fromNativeSeparators(urls_.requests.first().toLocalFile()).compare(path, pathCase) == 0,
              "Unexpected file URL for " + path);
        urls_.requests.clear();
        return true;
    }
    void prepareMappedOutput() {
#ifdef Q_OS_WIN
        const auto base = QDir::fromNativeSeparators(qEnvironmentVariable("AGENTAPP_TEST_MAPPED_OUTPUT"));
        if (base.isEmpty()) return;
        const auto root = QDir::toNativeSeparators(base.left(3));
        check(base.mid(1, 2) == ":/" && GetDriveTypeW(reinterpret_cast<LPCWSTR>(root.utf16())) == DRIVE_REMOTE,
              "AGENTAPP_TEST_MAPPED_OUTPUT must point to a mapped network drive");
        // A network share may not accept QTemporaryDir's local owner ACL.
        const auto leaf = "agent-reply-" + QUuid::createUuid().toString(QUuid::WithoutBraces);
        check(QDir(base).mkdir(leaf), "Cannot create isolated mapped fixture");
        mapped_.emplace(QDir(base).filePath(leaf));
        publishedName_ = QStringLiteral("输出 报告.md");
#endif
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (step_ < 0) return;
        check(clock_.elapsed() < 20000, "Reply document timeout at step " + QString::number(step_));
        auto* warning = window_->findChild<QMessageBox*>("replyDocumentWarning");
        if (warning && step_ != 12) check(false, warning->text() + " " + warning->informativeText());
        const auto text = chat_->toPlainText();
        QString error;
        if (step_ == 0) {
            check(sessions_->Send(main_, QStringLiteral("请核对这份材料 ") + quoted("user-only.md"), error), error);
        } else if (step_ == 1) {
            if (!sessions_->Conversation(main_).canInterrupt || !text.contains("user-only.md")) return;
            check(links().isEmpty() && !text.contains(heading_), "User text produced a card");
            adapter_->AddAssistantReply(main_, quoted("stream-only.csv"));
        } else if (step_ == 2) {
            if (!text.contains("stream-only.csv")) return;
            check(sessions_->Conversation(main_).busy && links().isEmpty() && !text.contains(heading_),
                  "In-progress reply produced a card");
            adapter_->Complete(main_, answer());
        } else if (step_ == 3) {
            if (!text.contains("END-OF-REPLY") || !text.contains(heading_)) return;
            checkCard(text);
            click(files_.first());
        } else if (step_ == 4) {
            // Exercise both entry points of every linked file. Even unknown
            // formats must reach the exact local URL without starting a viewer.
            if (opened_ < 2 * files_.size()) {
                if (!received(directory_ + "/" + files_[opened_ / 2])) return;
                ++opened_;
                if (opened_ == 2 * files_.size()) click(previewLink_);
                else if (opened_ % 2) click(open_, opened_ / 2);
                else click(files_[opened_ / 2]);
                return;
            }
            auto* dialog = window_->findChild<QDialog*>("deliveryReportDialog");
            if (!dialog || !dialog->isVisible()) return;
            auto* body = dialog->findChild<QTextBrowser*>("deliveryReportBody");
            check(body && body->isReadOnly() && !body->openExternalLinks() && !body->openLinks() &&
                  body->toPlainText().contains("fixture," + textFiles_[preview_]), "Wrong preview for " + textFiles_[preview_]);
            dialog->reject();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            if (++preview_ < textFiles_.size()) { click(previewLink_, preview_); return; }
            check(urls_.requests.isEmpty(), "Preview launched a local file");
            click(folder_);
        } else if (step_ == 5) {
            if (!received(directory_)) return;
            if (pass_ == "restore-documents") { step_ = 8; return; }
            check(adapter_->Turns(main_).size() == 1, "Preview sent another turn");
            check(sessions_->Send(main_, request_, error), error);
        } else if (step_ == 6) {
            if (!sessions_->Conversation(main_).canInterrupt) return;
            adapter_->Complete(main_, "`" + directory_ + "/" + html_ + "`");
        } else if (step_ == 7) {
            if (!text.contains(html_) || sessions_->Conversation(main_).busy) return;
        } else if (step_ == 8) {
            checkHtml(text);
            check(urls_.requests.isEmpty(), "Rendering a card launched the file");
            click(html_);
        } else if (step_ == 9) {
            if (!received(directory_ + "/" + html_)) return;
            click(open_, files_.size());
        } else if (step_ == 10) {
            if (!received(directory_ + "/" + html_)) return;
            click(folder_, 1);
        } else if (step_ == 11) {
            if (!received(directory_)) return;
            check(adapter_->Turns(main_).size() == 2, "Opening a document or replay sent another turn");
            if (pass_ == "reply-documents") { finish(); return; }
            check(adapter_->ResumeCount(main_) > 0, "No main session replay");
            check(QFile::remove(directory_ + "/" + html_), "Cannot remove the temporary HTML fixture");
            click(html_);
        } else if (step_ == 12) {
            check(urls_.requests.isEmpty(), "A missing HTML file was launched");
            if (!warning || !warning->isVisible()) return;
            check(warning->informativeText().contains(html_), "Missing-file warning points to the wrong document");
            warning->accept();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            check(sessions_->CreateChildSession("p", "Other", "Other", ".", error), error);
            for (const auto& s : sessions_->Sessions("p"))
                if (s.parentSessionId == main_) child_ = s.id;
            check(!child_.isEmpty() && sessions_->SelectSession("p", child_, error), error);
        } else if (step_ == 13) {
            if (text.contains("END-OF-REPLY")) return;
            check(links().isEmpty() && !text.contains(heading_), "Reply documents leaked into another session");
            chat_->anchorClicked(QUrl(stale_));
            check(sessions_->Send(child_, "Where is the local log?", error), error);
        } else if (step_ == 14) {
            if (!sessions_->Conversation(child_).canInterrupt) return;
            adapter_->Complete(child_, "`GFoundation/log-result.txt`");
        } else if (step_ == 15) {
            if (links("log-result.txt").isEmpty()) return;
            check(!QDir::fromNativeSeparators(text).contains(directory_) && !text.contains(heading_) &&
                  links().size() == 5 && links(copy_).size() == 1 && links(folder_).size() == 1 &&
                  urls_.requests.isEmpty() &&
                  !window_->findChild<QDialog*>("deliveryReportDialog"), "Stale document in another session");
            click("log-result.txt");
        } else if (step_ == 16 || step_ == 17) {
            if (!received(QDir::cleanPath(directory_ + "/../project/GFoundation/log-result.txt"))) return;
            click(step_ == 16 ? open_ : previewLink_);
        } else if (step_ == 18) {
            auto* dialog = window_->findChild<QDialog*>("deliveryReportDialog");
            if (!dialog || !dialog->isVisible()) return;
            auto* body = dialog->findChild<QTextBrowser*>("deliveryReportBody");
            check(body && body->toPlainText().contains("Fixture artifact for the delivery snapshot."),
                  "Relative file did not resolve inside the new session's project");
            dialog->reject();
            check(sessions_->Send(child_, QStringLiteral("请导出文件"), error), error);
        } else if (step_ == 19) {
            const auto state = sessions_->Conversation(child_);
            if (!state.canInterrupt || state.lastTurnId.isEmpty()) return;
            prepareMappedOutput();
            ProjectToolCall call{child_, "thread-" + child_, state.lastTurnId, "publish",
                                 QDir::cleanPath(directory_ + "/../project"), "create_file",
                                 {{"path","@output/" + publishedName_},{"content","fixture"}}};
            call.outputDirectory = mapped_ ? mapped_->path() : directory_;
            tools_->Execute(call, [this](bool ok, const QString& message) {
                check(ok, message);
                published_ = true;
            });
        } else if (step_ == 20) {
            if (!published_) return;
            adapter_->Complete(child_, QStringLiteral("已完成。"));
        } else if (step_ == 21) {
            if (links(publishedName_).isEmpty()) return;
            check(links(publishedName_).size() == 1 && links(open_).size() == 2 &&
                  links(previewLink_).size() == (mapped_ ? 2 : 1), "Publication missing or duplicated");
            click(publishedName_);
        } else if (step_ == 22) {
            if (!received((mapped_ ? mapped_->path() : directory_) + "/" + publishedName_)) return;
            if (!mapped_) { finish(); return; }
            click(folder_, 1);
        } else if (step_ == 23) {
            if (!received(mapped_->path())) return;
            click(previewLink_, 1);
        } else {
            auto* dialog = window_->findChild<QDialog*>("deliveryReportDialog");
            if (!dialog || !dialog->isVisible()) return;
            auto* body = dialog->findChild<QTextBrowser*>("deliveryReportBody");
            check(body && body->toPlainText() == "fixture" && urls_.requests.isEmpty(), "Wrong mapped output preview");
            dialog->reject();
            check(cleanupMapped(), "Cannot remove isolated mapped fixture");
            finish();
            return;
        }
        ++step_;
    }
    void finish() {
        step_ = -1;
        std::printf("Verified automatic collaboration %s\n", pass_.toUtf8().constData());
        window_->close();
    }
    bool cleanupMapped() {
        if (!mapped_) return true;
        const auto file = mapped_->filePath(publishedName_);
        if (QFile::exists(file) && !QFile::remove(file)) return false;
        if (!QDir().rmdir(mapped_->path())) return false;
        mapped_.reset();
        return true;
    }
    void Release(AgentApp::AgentViewApi*) override {
        QDesktopServices::unsetUrlHandler("file");
        cleanupMapped();
    }
};
}
AgentViewInstance(ReplyDocumentsView)
#include "ReplyDocumentsView.moc"
