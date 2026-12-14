#include "DispatchFixtureAdapter.h"
#include "ISessionModule.h"

#include <QApplication>
#include <QDesktopServices>
#include <QDialog>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QMainWindow>
#include <QMessageBox>
#include <QMouseEvent>
#include <QSet>
#include <QTextBlock>
#include <QTextBrowser>
#include <QUrl>
#include <cstdio>
#include <stdexcept>

class ReplyFolderProbe final : public QObject {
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
    QMainWindow* window_ = nullptr;
    QTextBrowser* chat_ = nullptr;
    ReplyFolderProbe folders_;
    QElapsedTimer clock_;
    const QString pass_ = qEnvironmentVariable("AGENT_DISPATCH_PASS");
    const QStringList files_{"LOGIC_LAYER_GAP.md", "modules.csv", "interfaces.csv", "checks.csv", "totals.csv"};
    const QString heading_ = QStringLiteral("相关文件");
    const QString folder_ = QStringLiteral("打开文件夹");
    const QString copy_ = QStringLiteral("复制路径");
    QString main_, child_, directory_, stale_;
    int step_ = 0, preview_ = 0;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        adapter_ = api->GetAgentModule<DispatchFixtureAdapter>("CodexAdapterModule");
        return adapter_ && AgentGetModule(api, sessions_, SessionModule);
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
        QDesktopServices::setUrlHandler("file", &folders_, "capture");
        const auto profile = qEnvironmentVariable("AGENTAPP_DATA_DIR");
        check(QDir::isAbsolutePath(profile) && sessions_->Sessions("p").size() == 1, "Expected isolated main session");
        main_ = sessions_->Sessions("p").first().id;
        directory_ = QDir::cleanPath(profile + "/../report files");
        if (pass_ == "reply-documents") {
            check(QDir().mkpath(directory_), "Cannot create external report directory");
            for (const auto& name : files_ + QStringList{"user-only.md", "stream-only.csv"}) {
                QFile file(directory_ + "/" + name);
                QByteArray bytes = name.endsWith(".md") ? "# Gap report\n\n" : "name,value\n";
                bytes += QString("fixture,%1\n").arg(name).toUtf8();
                check(file.open(QIODevice::WriteOnly | QIODevice::NewOnly) && file.write(bytes) == bytes.size(),
                      "Cannot prepare " + name);
            }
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
        return result + "\n" + quoted(files_.last()) +
            "\n\n`../report files/user-only.md`  `https://example.invalid/remote.csv`"
            "\n\n```text\n" + quoted("fenced.csv") + "\n```\n\n" + quoted("ignored.exe") +
            "\n\n`\\\\server.invalid\\share\\unc.md`  `\\\\?\\C:\\fixture\\device.csv`"
            "\n\n[forged](replydoc:preview/invalid)\n\nEND-OF-REPLY";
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
    void click(const QString& caption) const {
        const auto targets = links(caption);
        check(!targets.isEmpty() && caption != copy_, "Missing or unsafe action " + caption);
        const auto& f = targets.first();
        check(f.charFormat().anchorHref().startsWith(caption == folder_ ? "replydoc:folder/" : "replydoc:preview/"),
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
        check(text.count(heading_) == 1 && card > text.indexOf("END-OF-REPLY") &&
              QDir::fromNativeSeparators(text.sliced(card)).contains(directory_), "Wrong card placement or external directory");
        for (const QString name : {"fenced.csv", "unc.md", "ignored.exe", "device.csv"})
            check(!text.sliced(card).contains(name), "Unexpected document in card " + name);
        QSet<QString> previews, copies;
        for (const auto& name : files_) {
            const auto entries = links(name);
            check(entries.size() == 1 && entries.first().position() > card, "Missing or duplicated file link " + name);
            previews.insert(entries.first().charFormat().anchorHref());
        }
        for (const auto& f : links(copy_)) {
            check(f.charFormat().anchorHref().startsWith("replydoc:copy/"), "Wrong copy action");
            copies.insert(f.charFormat().anchorHref());
        }
        check(links(folder_).size() == 1, "Expected one folder link, got " + QString::number(links(folder_).size()));
        check(previews.size() == files_.size() && copies.size() == files_.size() && links().size() == 2 * files_.size() + 1,
              "Missing, duplicate or untrusted document actions");
        stale_ = links(files_.first()).first().charFormat().anchorHref();
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (step_ < 0) return;
        check(clock_.elapsed() < 20000, "Reply document timeout at step " + QString::number(step_));
        if (auto* error = window_->findChild<QMessageBox*>("replyDocumentWarning"))
            check(false, error->text() + " " + error->informativeText());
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
            auto* dialog = window_->findChild<QDialog*>("deliveryReportDialog");
            if (!dialog || !dialog->isVisible()) return;
            auto* body = dialog->findChild<QTextBrowser*>("deliveryReportBody");
            check(body && body->isReadOnly() && !body->openExternalLinks() && !body->openLinks() &&
                  body->toPlainText().contains("fixture," + files_[preview_]), "Wrong preview for " + files_[preview_]);
            dialog->reject();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            if (++preview_ < files_.size()) { click(files_[preview_]); return; }
            check(folders_.requests.isEmpty(), "Preview launched a local file");
            click(folder_);
        } else if (step_ == 5) {
            if (folders_.requests.isEmpty()) return;
            check(folders_.requests.size() == 1 && folders_.requests.first().isLocalFile() &&
                  QFileInfo(folders_.requests.first().toLocalFile()) == QFileInfo(directory_), "Wrong folder URL");
            check(adapter_->Turns(main_).size() == 1, "Preview or restore sent another turn");
            if (pass_ == "reply-documents") { finish(); return; }
            check(adapter_->ResumeCount(main_) > 0, "No main session replay");
            check(sessions_->CreateChildSession("p", "Other", "Other", ".", error), error);
            for (const auto& s : sessions_->Sessions("p"))
                if (s.parentSessionId == main_) child_ = s.id;
            check(!child_.isEmpty() && sessions_->SelectSession("p", child_, error), error);
        } else if (step_ == 6) {
            if (text.contains("END-OF-REPLY")) return;
            check(links().isEmpty() && !text.contains(heading_), "Reply documents leaked into another session");
            chat_->anchorClicked(QUrl(stale_));
            check(sessions_->Send(child_, "Where is the local log?", error), error);
        } else if (step_ == 7) {
            if (!sessions_->Conversation(child_).canInterrupt) return;
            adapter_->Complete(child_, "`GFoundation/log-result.txt`");
        } else if (step_ == 8) {
            if (!text.contains(heading_)) return;
            check(!QDir::fromNativeSeparators(text).contains(directory_) && links().size() == 3 &&
                  !window_->findChild<QDialog*>("deliveryReportDialog"), "Stale document in another session");
            click("log-result.txt");
        } else {
            auto* dialog = window_->findChild<QDialog*>("deliveryReportDialog");
            if (!dialog || !dialog->isVisible()) return;
            auto* body = dialog->findChild<QTextBrowser*>("deliveryReportBody");
            check(body && body->toPlainText().contains("Fixture artifact for the delivery snapshot."),
                  "Relative file did not resolve inside the new session's project");
            dialog->reject();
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
    void Release(AgentApp::AgentViewApi*) override { QDesktopServices::unsetUrlHandler("file"); }
};
}
AgentViewInstance(ReplyDocumentsView)
#include "ReplyDocumentsView.moc"
