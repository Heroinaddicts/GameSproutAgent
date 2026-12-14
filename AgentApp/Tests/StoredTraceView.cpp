#include "AgentLauncherApi.h"
#include "IAgentHistory.h"
#include "IWorkbenchNavigation.h"
#include "SessionTreeDriver.h"
#include "ToolReceiptPresentation.h"
#include "TracePresentation.h"
#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDockWidget>
#include <QElapsedTimer>
#include <QHash>
#include <QLabel>
#include <QLineEdit>
#include <QMainWindow>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QSlider>
#include <QTextBrowser>
#include <QTextBlock>
#include <QTextDocumentFragment>
#include <QTextLayout>
#include <QTextTable>
#include <QTreeView>
#include <cstdio>

namespace {
void check(bool ok,const char* msg) { if (!ok) throw std::runtime_error(msg); }

void checkOutputPresentation() {
    ProjectToolCall output;
    output.name = "create_file";
    output.arguments = {{"path",QStringLiteral("@output/报告.md")}, {"content","PRIVATE_CONTENT"}};
    const auto title = QStringLiteral("输出文件 · 报告.md");
    const auto actual = QStringLiteral("D:/导出 & <b>测试</b>/报告.md");
    AgentTraceEvent write, saved;
    write.text = "mcp__gamesprout_project__create_file";
    write.toolTarget = AgentToolTarget(output.arguments);
    check(ProjectToolPresentation::action(output) == title && TracePresentation::toolAction(write) == title,
          "Output file title exposed its alias or lost the file name");
    const QJsonObject receipt{{"ok",true}, {"path",output.arguments.value("path")}, {"output_path",actual},
                              {"content","PRIVATE_ECHO"}, {"args",output.arguments}, {"command","PRIVATE_COMMAND"}};
    saved.outcome = "ok";
    saved.text = write.text + QStringLiteral(" ✓\n") + QString::fromUtf8(QJsonDocument(receipt).toJson(QJsonDocument::Compact));
    for (const bool compact : {false,true}) {
        const auto html = ToolReceiptPresentation::render(write,saved,compact);
        const auto text = QTextDocumentFragment::fromHtml(html).toPlainText();
        check(text.contains(title) && text.split('\n').contains(actual) && !html.contains("PRIVATE_") && !html.contains("@output/"),
              "Output receipt lost its standalone path, rendered markup or exposed arguments");
    }
    saved.text = QStringLiteral(R"({"ok":false,"message":"Write failed","output_path":"PRIVATE_PATH","content":"PRIVATE_ECHO"})");
    const auto failure = ToolReceiptPresentation::render(write,saved);
    check(failure.contains("Write failed") && !failure.contains("PRIVATE_"), "Failed output advertised a path or leaked content");
    saved.text = QStringLiteral(R"({"content":"PRIVATE_TRUNCATED)");
    saved.toolTarget["receiptTruncated"] = true;
    check(!ToolReceiptPresentation::render(write,saved).contains("PRIVATE_"), "Truncated output leaked raw input");
    check(ProjectToolPresentation::action("create_file", QJsonObject{{"path","src/new.cpp"}}) == QStringLiteral("创建文件 · src/new.cpp") &&
          ProjectToolPresentation::action("ticket_create_file", write.toolTarget).startsWith(QStringLiteral("创建文件")),
          "Output alias changed ordinary or ticket file creation");
    write.toolTarget = {{"path","src/new.cpp"}};
    saved.toolTarget = {};
    saved.text = QStringLiteral(R"({"ok":true,"path":"src/new.cpp","version":"normal-version"})");
    check(ToolReceiptPresentation::render(write,saved).contains("normal-version"), "Ordinary creation receipt lost its version");
}

void checkCommandExportPresentation() {
    ProjectToolCall call;
    call.name = "export_command";
    call.arguments = {{"path",QStringLiteral("@output/汇总.csv")}, {"cwd","PRIVATE_CWD"},
                      {"command","PRIVATE_PROGRAM PRIVATE_ARGUMENT"}};
    AgentTraceEvent start, result;
    start.text = "mcp__gamesprout_project__export_command";
    start.toolTarget = AgentToolTarget(call.arguments);
    const auto title = QStringLiteral("命令行导出 · 汇总.csv");
    const auto path = QStringLiteral("D:/数据 & 报告/tables/汇总.csv");
    check(ProjectToolPresentation::action(call) == title && TracePresentation::toolAction(start) == title,
          "Command export title lost the file name or exposed command details");
    start.toolTarget["path"] = QStringLiteral("汇总.csv");
    check(TracePresentation::toolAction(start) == title, "Bare export file name missing from the trace title");
    const QJsonObject receipt{{"ok",true}, {"path",call.arguments.value("path")}, {"output_path",path},
        {"exit_code",0}, {"args",call.arguments}, {"stdout","PRIVATE_OUTPUT"}, {"stderr","PRIVATE_ERROR"},
        {"content","PRIVATE_CONTENT"}, {"command","PRIVATE_COMMAND"}};
    result.outcome = "ok";
    result.text = start.text + QStringLiteral(" ✓\n") + QString::fromUtf8(QJsonDocument(receipt).toJson(QJsonDocument::Compact));
    for (const bool compact : {false,true}) {
        const auto html = ToolReceiptPresentation::render(start,result,compact);
        const auto text = QTextDocumentFragment::fromHtml(html).toPlainText();
        check(text.contains(title) && text.split('\n').contains(path) && !html.contains("@output/") && !html.contains("PRIVATE_"),
              "Command export receipt exposed arguments or streams, or lost its destination");
    }
    result.outcome = "error";
    const QHash<QString,QString> failures{
        {"ALREADY_EXISTS",QStringLiteral("文件已存在")}, {"OUT_OF_SCOPE",QStringLiteral("未授权")},
        {"INVALID_PATH",QStringLiteral("文件名无效")}, {"INVALID_ARGUMENT",QStringLiteral("参数无效")},
        {"INVALID_WORKSPACE",QStringLiteral("工作区")}, {"ISOLATION_UNAVAILABLE",QStringLiteral("隔离环境不可用")},
        {"INVALID_OUTPUT",QStringLiteral("输出不完整")}, {"EMPTY_OUTPUT",QStringLiteral("标准输出为空")},
        {"OUTPUT_LIMIT",QStringLiteral("超过 8 MiB")}, {"SIZE_OR_ENCODING",QStringLiteral("超过 8 MiB")},
        {"WRITE_FAILED",QStringLiteral("写入输出文件失败")}, {"CANCELLED",QStringLiteral("已取消")},
        {"TIMEOUT",QStringLiteral("导出超时")}, {"COMMAND_FAILED",QStringLiteral("退出码 7")},
        {"PRIVATE_UNKNOWN_CODE",QStringLiteral("命令行导出失败。")}
    };
    for (auto it = failures.cbegin(); it != failures.cend(); ++it) {
        auto error = receipt;
        error["ok"] = false;
        error["code"] = it.key();
        error["exit_code"] = 7;
        error["message"] = "PRIVATE_DIAGNOSTIC";
        error["output_path"] = "PRIVATE_PATH";
        result.text = start.text + QStringLiteral(" ×\n") + QString::fromUtf8(QJsonDocument(error).toJson(QJsonDocument::Compact));
        for (const bool compact : {false,true}) {
            const auto html = ToolReceiptPresentation::render(start,result,compact);
            check(html.contains(title) && html.contains(it.value()) && !html.contains("PRIVATE_") &&
                  html.contains(QStringLiteral("退出码")) == (it.key() == "COMMAND_FAILED"),
                  "Command export lost its failure reason or exposed an untrusted field");
        }
    }
    result.text = QStringLiteral(R"({"ok":false,"code":"COMMAND_FAILED","exit_code":"PRIVATE_CODE","stderr":"PRIVATE_STDERR"})");
    const auto failure = ToolReceiptPresentation::render(start,result);
    check(failure.contains(QStringLiteral("命令执行失败")) && !failure.contains(QStringLiteral("退出码")) && !failure.contains("PRIVATE_"),
          "Command export printed a non-numeric exit code");
    start.toolTarget = {};
    result.text = "PRIVATE_RAW_ERROR";
    check(!ToolReceiptPresentation::render(start,result,true).contains("PRIVATE_"), "Missing export target exposed command output");
}

void checkWritePresentation() {
    for (const bool stage : {false, true}) {
        ProjectToolCall call;
        call.name = stage ? "ticket_stage_text" : "edit_file";
        call.arguments = stage
            ? QJsonObject{{"path","src/a.cpp"}, {"text","PRIVATE_CHUNK"}, {"kind","more"}, {"previous_id","PRIVATE_PREVIOUS"}}
            : QJsonObject{{"root","Engine"}, {"path","src/a.cpp"}, {"expected_version","PRIVATE_EXPECTED"},
                          {"old_text","PRIVATE_OLD"}, {"new_text","PRIVATE_NEW"}};
        const auto label = stage ? QStringLiteral("暂存草稿 · src/a.cpp") : QStringLiteral("修改文件 · Engine/src/a.cpp");
        check(ProjectToolPresentation::action(call) == label, "Live write action lost its target");
        AgentTraceEvent start, result;
        start.text = "mcp__gamesprout_project__" + call.name;
        start.toolTarget = AgentToolTarget(call.arguments);
        check(TracePresentation::toolAction(start) == label &&
              !QJsonDocument(start.toolTarget).toJson().contains("PRIVATE_"), "Write target exposed input text");
        auto body = stage ? QJsonObject{{"kind","more"}, {"parts",2}, {"bytes",50}, {"draft_id","saved-id"}}
                          : QJsonObject{{"status","modified"}, {"base_version","before"}, {"version","after"}};
        body["ok"] = true;
        body["path"] = "src/a.cpp";
        body["args"] = call.arguments;
        body[stage ? "text" : "new_text"] = "PRIVATE_ECHO";
        result.outcome = "ok";
        result.text = start.text + QStringLiteral(" ✓\n") + QString::fromUtf8(QJsonDocument(body).toJson(QJsonDocument::Compact));
        for (const bool compact : {false, true}) {
            const auto html = ToolReceiptPresentation::render(start,result,compact);
            check(html.contains(label) && html.contains(stage ? "parts" : "modified") && !html.contains("PRIVATE_"),
                  "Write evidence lost its outcome or leaked input text");
        }
        result.text = QStringLiteral(R"({"text":"PRIVATE_TRUNCATED)");
        result.toolTarget["receiptTruncated"] = true;
        check(!ToolReceiptPresentation::render(start,result).contains("PRIVATE_"), "Truncated write receipt exposed raw data");
        result.outcome = "error";
        result.text = QStringLiteral(R"({"ok":false,"message":"Conflict, url: https://service.invalid/?key=PRIVATE_QUERY","args":"PRIVATE_ARGS"})");
        const auto failure = ToolReceiptPresentation::render(start,result);
        check(failure.contains("Conflict") && !failure.contains("PRIVATE_"), "Write failure exposed request parameters");
    }
}

void checkReaPresentation() {
    ProjectToolCall call;
    call.name = "rea_inspect";
    call.arguments = {{"path","Service/sample.bin"},{"view","strings"},{"limit",2}};
    const auto label = ProjectToolPresentation::action(call);
    AgentTraceEvent start, result;
    start.text = "mcp__gamesprout_project__rea_inspect";
    start.toolTarget = AgentToolTarget(call.arguments);
    check(label.contains("REA") && label.contains("Service/sample.bin") && label.contains(QStringLiteral("字符串"))
          && start.toolTarget["view"] == "strings" && TracePresentation::toolAction(start) == label,
          "REA inspection lost its title or target during replay");
    const auto item = QStringLiteral("<b>marker</b> & sample");
    const QJsonObject body{{"ok",true},{"path","Service/sample.bin"},{"view","strings"},{"engine","REA"},
                           {"summary","sample summary"},{"items",QJsonArray{item,"other marker"}},{"truncated",true},
                           {"args","PRIVATE_ARGS"},{"stderr","PRIVATE_DIAGNOSTIC"}};
    result.outcome = "ok";
    result.text = start.text + QStringLiteral(" ✓\n") + QString::fromUtf8(QJsonDocument(body).toJson(QJsonDocument::Compact));
    for (const bool compact : {false,true}) {
        const auto html = ToolReceiptPresentation::render(start,result,compact);
        const auto text = QTextDocumentFragment::fromHtml(html).toPlainText();
        check(text.contains("sample summary") && text.contains(item) && !html.contains("PRIVATE_"),
              "REA receipt lost its summary, interpreted markup or exposed unlisted fields");
    }
    result.outcome = "error";
    result.text = QStringLiteral(R"({"ok":false,"message":"Fixture failed","args":"PRIVATE_ARGS","stderr":"PRIVATE_DIAGNOSTIC"})");
    const auto error = ToolReceiptPresentation::render(start,result);
    check(error.contains("Fixture failed") && !error.contains("PRIVATE_"),"REA error exposed raw parameters or diagnostics");
}

void checkErrorPresentation() {
    const auto native = QStringLiteral("Incomplete response returned, reason: max_output_tokens");
    check(sessionErrorText(native).contains(QStringLiteral("单次回复")) &&
          sessionErrorText("stream disconnected before completion: " + native).contains(QStringLiteral("工具回执")) &&
          sessionErrorText("invalid max_output_tokens") == "invalid max_output_tokens",
          "Native output cutoff should be actionable without reclassifying parameter errors");
    const QString url = "https://service.invalid/responses?key=PRIVATE_QUERY";
    const QString userText = "https://docs.invalid/guide?example=KEEP_QUERY";
    const QString busy = "HTTP 503 Service Unavailable: busy, url: " + url + ", request id: PRIVATE_REQUEST";
    const QString limit = QStringLiteral(R"({"error":{"code":"budget_guard","message":"超出预算 %1"}})").arg(url);
    const QString output = QStringLiteral(R"(unexpected status 400 Bad Request: {"error":{"code":"max_output_tokens","message":"输出超限"}}, url: %1)").arg(url);
    const auto safe = [](const QString& text) {
        return !text.contains("PRIVATE_") && !text.contains("service.invalid");
    };
    const auto result = failedRunText(QStringLiteral("子 Agent 回复\n%1\n\n执行说明\n%2\n\n本机执行证据\n%1")
                                      .arg(userText, busy));
    check(safe(result) && result.contains("503") && result.count(userText) == 2,
          "Failed child run exposed diagnostics or changed answer/evidence");
    AgentTraceEvent start, receipt;
    start.text = "delegate_tasks";
    receipt.outcome = "ok";
    receipt.text = QString::fromUtf8(QJsonDocument(QJsonArray{
        QJsonObject{{"status","failed"}, {"message",limit}, {"agent_answer",userText}},
        QJsonObject{{"status","completed"}, {"message",userText}}}).toJson());
    for (bool compact : {false, true}) {
        const auto text = QTextDocumentFragment::fromHtml(ToolReceiptPresentation::render(start, receipt, compact)).toPlainText();
        check(safe(text) && text.contains(QStringLiteral("超出预算")) && text.count(userText) == 2,
              "Child receipt lost normal content or exposed model error URL");
    }
    start.text = "ticket_read_file";
    receipt.outcome = "error";
    for (const auto& error : {busy, limit, output, "unexpected status 402 Payment Required: Insufficient Balance, url: " + url}) {
        receipt.text = start.text + QStringLiteral(" ×\n") + error;
        const auto summary = TracePresentation::failureReason(receipt.text);
        const auto expanded = QTextDocumentFragment::fromHtml(ToolReceiptPresentation::render(start,receipt)).toPlainText();
        check(safe(summary) && safe(expanded) && !summary.isEmpty() && expanded.contains(summary),
              "Collapsed and expanded failures disagree or expose request details");
    }
    start.text = "commandExecution";
    receipt.text = "exit_code=1\n" + userText;
    check(ToolReceiptPresentation::render(start,receipt).contains(userText), "Command output was treated as an error diagnostic");
}

class StoredTraceView final : public AgentApp::IAgentView {
    QMainWindow* window_=nullptr;
    IWorkspaceTree* nav_=nullptr;
    IAgentHistory* history_=nullptr;
    bool done_=false;
    QElapsedTimer previewClock_;
    int previewStep_=0;
    QList<AgentTraceEvent> originalEvents_;
    template<class T> T* widget(const char* name) {
        auto* w=window_->findChild<T*>(name);
        check(w,name);
        return w;
    }
    void preview(const AgentTraceRef& ref, const QString& mode) {
        const auto draft = QStringLiteral("保留我的原始草稿\n第二行");
        const auto path = QStringLiteral("sample data.bin");
        const auto filter = QStringLiteral("fIXture tWO");
        auto* input = widget<QPlainTextEdit>("messageInput");
        auto* open = widget<QPushButton>("reaAnalysisButton");
        if (!previewStep_) {
            checkReaPresentation();
            originalEvents_ = history_->Timeline(ref);
            check(!originalEvents_.isEmpty() && nav_->OpenSession(qEnvironmentVariable("REPLAY_PROJECT"),ref.sessionId),
                  "Missing preview fixture or session");
            previewClock_.start();
            ++previewStep_;
            return;
        }
        check(previewClock_.elapsed() < 30000,"Timed out waiting for offline REA preview");
        if (previewStep_ == 1) {
            if (!open->isEnabled() || !open->isVisibleTo(window_)) return;
            input->setPlainText(draft);
            open->click();
            check(widget<QDialog>("reaAnalysisDialog")->isVisible(),"REA picker did not open");
            check(widget<QTreeView>("reaFileTree")->editTriggers()==QAbstractItemView::NoEditTriggers,
                  "REA file picker permits editing");
            widget<QLineEdit>("reaFilePath")->setText("../outside.bin");
            widget<QPushButton>("reaPreviewButton")->click();
            auto* error = widget<QLabel>("reaError");
            check(error->isVisible() && !error->text().isEmpty(),"Preview accepted an out-of-project file");
            widget<QPushButton>("reaInsertButton")->click();
            check(error->isVisible() && !error->text().isEmpty(),"Picker accepted an out-of-project file");
            widget<QPushButton>("reaCancelButton")->click();
            check(input->toPlainText() == draft,"Cancelling inspection changed the draft");
        } else if (previewStep_ == 2) {
            // WA_DeleteOnClose defers deletion of the cancelled picker until the next event loop.
            if (window_->findChild<QDialog*>("reaAnalysisDialog")) return;
            open->click();
            auto* views = widget<QComboBox>("reaView");
            check(views->count()==4 && views->currentData()=="overview","Missing REA views or wrong default");
            for (const auto key : {"overview","strings","imports","exports"})
                check(views->findData(QString::fromLatin1(key))>=0,"REA view missing");
            widget<QLineEdit>("reaFilePath")->setText(path);
            views->setCurrentIndex(views->findData("exports"));
            auto* run = widget<QPushButton>("reaPreviewButton");
            check(run->isEnabled(),"Local preview unavailable");
            run->click();
        } else if (previewStep_ == 3) {
            if (!widget<QPushButton>("reaPreviewButton")->isEnabled()) return;
            auto* result = widget<QTextBrowser>("reaPreviewResult");
            check(result->isReadOnly() && !result->openLinks() && !result->openExternalLinks(),
                  "Preview permits editing or link navigation");
            const auto output = result->toPlainText();
            if (mode == "Runtime") {
                check(output.contains("rea-agents 7.1.0") && output.contains("ExampleExport")
                      && !output.contains("ExampleImport"),"Local REA preview did not return the selected exports");
                const auto home = qEnvironmentVariable("REPLAY_EVIDENCE");
                check(!home.isEmpty() && widget<QDialog>("reaAnalysisDialog")->grab().save(home+"/rea-preview.png"),
                      "REA preview capture failed");
            } else {
                check(output.contains(QStringLiteral("分析失败")) && output.contains("REA") && !output.contains("ExampleExport"),
                      "Missing REA runtime was not reported as an error");
            }
            check(input->toPlainText()==draft && widget<QDialog>("reaAnalysisDialog")->isVisible(),
                  "Preview altered the draft or closed the picker");
            auto* views = widget<QComboBox>("reaView");
            views->setCurrentIndex(views->findData("strings"));
            check(result->toPlainText().isEmpty(),"Changing REA view retained stale results");
            auto* query = widget<QLineEdit>("reaQuery");
            check(query->maxLength()==128 && query->isEnabled(),"Incorrect local REA filter limit");
            query->setText(filter);
            if (mode == "Runtime") widget<QPushButton>("reaPreviewButton")->click();
        } else if (previewStep_ == 4) {
            if (!widget<QPushButton>("reaPreviewButton")->isEnabled()) return;
            if (mode == "Runtime") {
                const auto text = widget<QTextBrowser>("reaPreviewResult")->toPlainText();
                check(text.contains("ReaFixture two") && !text.contains("ReaFixture one") && !text.contains("ExampleExport"),
                      "Local REA filtering ignored the query or retained another view");
            }
            check(input->toPlainText()==draft,"Local filtering changed the draft");
            widget<QPushButton>("reaInsertButton")->click();
            const auto updated = input->toPlainText();
            check(updated.startsWith(draft) && updated.contains(path) && updated.contains("REA",Qt::CaseInsensitive)
                  && (updated.contains(QStringLiteral("字符串")) || updated.contains("strings"))
                  && !updated.contains(filter,Qt::CaseInsensitive) && !updated.contains("ReaFixture"),
                  "Inserted request lost the draft or target, or copied local-only filter data");
            nav_->SelectRound(ref);
        } else {
            check(!open->isEnabled() && !open->isVisibleTo(window_),"Read-only Agent page exposes REA");
            open->click();
            for (auto* dialog : window_->findChildren<QDialog*>("reaAnalysisDialog"))
                check(!dialog->isVisible(),"Read-only Agent page opened an inspection");
            check(history_->Timeline(ref)==originalEvents_,"Manual preview altered Agent history");
            std::puts("Verified local REA preview, retained draft, read-only Agent and unchanged timeline");
            done_=true;
            window_->close();
            return;
        }
        ++previewStep_;
    }
    bool Initialize(AgentApp::AgentViewApi* api) override {
        nav_=api->GetAgentView<IWorkspaceTree>("HierarchyUI");
        history_=api->GetAgentModule<IAgentHistory>("AgentRunModule");
        return nav_ && history_;
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        for(auto* w:QApplication::topLevelWidgets()) if ((window_=qobject_cast<QMainWindow*>(w))) {
            window_->setAttribute(Qt::WA_DontShowOnScreen);
            break;
        }
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (done_) return;
        AgentTraceRef ref{qEnvironmentVariable("REPLAY_SESSION"),qEnvironmentVariable("REPLAY_THREAD"),qEnvironmentVariable("REPLAY_TURN"),{}};
        const auto mode = qEnvironmentVariable("AGENT_REA_PREVIEW");
        if (!mode.isEmpty()) { preview(ref,mode); return; }
        done_=true;
        checkOutputPresentation();
        checkCommandExportPresentation();
        checkWritePresentation();
        checkReaPresentation();
        checkErrorPresentation();
        const auto pid=qEnvironmentVariable("REPLAY_PROJECT");
        const auto home=qEnvironmentVariable("REPLAY_EVIDENCE");
        const auto number=qEnvironmentVariableIntValue("REPLAY_TICKET");
        const auto events=history_->Timeline(ref);
        const bool payment=qEnvironmentVariableIntValue("REPLAY_PAYMENT");
        check(!events.isEmpty() && events.first().itemId=="running" && events.last().itemId==(payment ? "failed" : "completed"),"missing native boundaries");
        int calls=0, outputs=0, failed=-1, delivered=-1;
        for(int i=0;i<events.size();++i) {
            const auto& e=events[i];
            if (e.kind=="tool-start") ++calls;
            if (e.kind=="tool-result") ++outputs;
            if (e.ticket!=number) continue;
            if(e.outcome=="error") failed=i;
            if(e.outcome=="delivered") delivered=i;
        }
        const int reference = qEnvironmentVariableIntValue("REPLAY_REFERENCE");
        if (!payment)
            check(calls==(reference ? 8 : 3) && outputs==calls && failed>=0 && delivered>failed,"wrong number or order of calls and receipts");
        check(nav_->OpenSession(pid,ref.sessionId),"cannot select session");
        nav_->SelectRound(ref);
        auto* browser=widget<QTextBrowser>("agentTimeline");
        auto* details=widget<QTextBrowser>("agentDetails");
        auto* picker=widget<QComboBox>("workbenchTurn");
        auto* slider=widget<QSlider>("traceReplay");
        auto* orders=widget<QDockWidget>("CollaborationUI");
        auto* toggle = orders->toggleViewAction();
        toggle->trigger();
        check(picker->currentData()==ref.parentTurnId && orders->isHidden() && !toggle->isEnabled()
              && !widget<QPushButton>("newCollaboration")->isEnabled() && !widget<QPushButton>("withdrawRequest")->isEnabled(),
              "Historical replay exposed live collaboration controls");
        auto end=browser->toPlainText();
        if (payment) {
            const auto cause=QStringLiteral("余额不足（HTTP 402）");
            const auto detail=details->toPlainText();
            auto* row=SessionTreeDriver::row(widget<QTreeWidget>("sessionTree"),ref.sessionId);
            const auto tooltip=row->child(0)->toolTip(0);
            check(tooltip.contains(cause) && !tooltip.contains("private-route"), "Replay tree tooltip lost the failure or exposed its URL");
            for (auto* view : {browser, details}) {
                QTextCursor cursor(view->document());
                cursor.select(QTextCursor::Document);
                const auto copied = cursor.selection();
                check(copied.toPlainText().contains(cause) && !copied.toHtml().contains("private-route"),
                      "Copying replay content exposed request metadata");
            }
            check(end.contains(cause) && detail.contains(cause) && !end.contains("private-route") && !detail.contains("private-route"),
                  "Payment failure missing from terminal event or inspector, or internal route visible");
            slider->setValue(slider->maximum()-1);
            check(!browser->toPlainText().contains(cause) && !details->toPlainText().contains(cause),
                  "Replay exposed the payment failure before it happened");
            std::puts("Verified native replay of payment failure");
            window_->close();
            return;
        }
        if (reference) {
            check(end.contains(QStringLiteral("读取文件 · src/one.go · 已完成")) &&
                  end.contains(QStringLiteral("扫描目录 · tests/Bin · 已完成")) && !end.contains("ticket_read_file"),
                  "Collapsed trace must show target and outcome without protocol names");
            auto resultIndex=[&](const QString& id) {
                int i=0;
                while (i<events.size() && !(events[i].kind=="tool-result" && events[i].itemId==id)) ++i;
                check(i<events.size(),"missing receipt");
                return i;
            };
            auto expand=[&](int i) {
                browser->anchorClicked(QUrl("event:"+QString::number(events[i].sequence)));
                return browser->toPlainText();
            };
            const int index=resultIndex("read");
            slider->setValue(index);
            check(details->toPlainText().contains(QStringLiteral("当前工具调用")) &&
                  details->toPlainText().contains(QStringLiteral("扫描目录 · tests/Bin")) &&
                  !details->toPlainText().contains("ticket:98765"),"Inspector paired the pending scan with a different receipt");
            const auto readText=expand(index);
            const QString markup="    const markup = `<a href=\"ticket:98765\">fixture</a> & value`";
            const auto selected=browser->document()->find(markup);
            check(!selected.isNull() && QTextDocumentFragment(selected).toPlainText()==markup &&
                  readText.contains("    // line 139") && readText.contains(QStringLiteral("下一页从第 140 行开始")) &&
                  readText.contains(QStringLiteral("本行已截断")) && !readText.contains("\"truncated\"") &&
                  !browser->toHtml().contains("<a href=\"ticket:98765\""),"File evidence lost lines, indentation, or escaped markup");
            const auto* table=selected.currentTable();
            check(table && table->columns()==2 && table->rows()==122 && table->cellAt(selected).column()==1,
                  "File lines are not separated from their number gutter");
            const auto gutter=table->cellAt(table->cellAt(selected).row(),0).firstCursorPosition();
            check(gutter.block().text()=="19" && gutter.blockFormat().alignment().testFlag(Qt::AlignRight),
                  "Incorrect or unaligned line number");
            const auto firstLine=browser->document()->find("func renderNotice");
            check(!firstLine.isNull(),"read preview unavailable");
            QCoreApplication::sendPostedEvents(nullptr,QEvent::LayoutRequest);
            auto wrapped=browser->document()->find("// line 27");
            const auto block=wrapped.block();
            check(!wrapped.isNull() && block.layout()->lineCount()>1,"Fixture lacks a wrapped code line");
            wrapped.setPosition(block.position());
            const auto sourceLeft=browser->cursorRect(wrapped).left();
            wrapped.setPosition(block.position()+block.layout()->lineAt(1).textStart());
            check(qAbs(browser->cursorRect(wrapped).left()-sourceLeft)<=1,"Continuation line entered the number gutter");
            auto* scroll=browser->verticalScrollBar();
            scroll->setValue(scroll->value()+browser->cursorRect(firstLine).top()-80);
            check(window_->grab().save(home+"/read-receipt.png"),"read receipt capture failed");
            const int list=resultIndex("list");
            slider->setValue(list);
            check(expand(list).contains(QStringLiteral("目录  tests/Bin/lib")) &&
                  details->toPlainText().contains(QStringLiteral("文件  tests/Bin/main.go")) &&
                  !details->toPlainText().contains("\"entries\""),"Directory receipt missing or unformatted in inspector");
            slider->setValue(resultIndex("find"));
            check(expand(resultIndex("find")).contains("tests/a.go") && details->toPlainText().contains(QStringLiteral("达到搜索上限")),
                  "File search omitted matches or truncation");
            slider->setValue(resultIndex("search"));
            check(expand(resultIndex("search")).contains("src/a.go:37") && details->toPlainText().contains("    set(value)"),
                  "Text search lost the matching location or indentation");
            slider->setValue(resultIndex("partial"));
            const auto partial=expand(resultIndex("partial"));
            check(details->toPlainText().contains(markup) && partial.contains(QStringLiteral("回执不完整")) &&
                  !partial.contains("\"truncated\""),"Partial file receipt displayed as broken JSON");
            check(events.first().ticket == number && events.at(1).ticket == reference, "Missing assignment or inbox reference");
            slider->setValue(2);
            const auto assignment=details->toPlainText().section(QStringLiteral("任务归属"),1).section(QStringLiteral("Agent 上下文"),0,0);
            check(assignment.contains("#"+QString::number(number)) &&
                  !assignment.contains("#"+QString::number(reference)),
                  "Reading another ticket changed the task owner in the inspector");
            slider->setValue(slider->maximum());
        }
        check(end.contains(QStringLiteral("修正后交付成功")) && end.contains(QStringLiteral("已签收")) &&
            details->toPlainText().contains(QStringLiteral("修正后交付成功")), "missing success, later sign or detail");
        slider->setValue(failed);
        check(browser->toPlainText().contains(QStringLiteral("交付失败")) &&
            !browser->toPlainText().contains(QStringLiteral("已签收")) &&
            !details->toPlainText().contains(QStringLiteral("修正后交付成功")), "replay exposed a future event");
        slider->setValue(slider->maximum());
        QCoreApplication::sendPostedEvents(nullptr,QEvent::LayoutRequest);
        check(window_->grab().save(home+"/replay.png"),"capture failed");
        browser->anchorClicked(QUrl("ticket:"+QString::number(number)));
        check(toggle->isEnabled() && orders->isVisibleTo(window_) && widget<QWidget>("showOrderHistory")->isVisibleTo(window_) &&
              widget<QComboBox>("collaborationRequests")->currentData().toLongLong()==number,"ticket opens wrong dock");
        nav_->SelectRound(ref);
        check(!toggle->isEnabled() && orders->isHidden(),"ticket actions leaked into read-only Agent page");
        if (reference) {
            // Exercise paging against the real history provider without changing the replayed turn.
            auto* writer=dynamic_cast<IAgentTraceWriter*>(history_);
            check(writer,"test history missing producer capability");
            auto longTurn=ref;
            longTurn.parentTurnId="trace-page-test";
            for (int i=0;i<65;++i)
                writer->Observe(longTurn,"progress",QString::number(i),QStringLiteral("page-marker-%1.").arg(i));
            nav_->SelectRound(longTurn);
            auto* older=widget<QPushButton>("traceOlder");
            auto* newer=widget<QPushButton>("traceNewer");
            auto* latest=widget<QPushButton>("traceLatest");
            check(slider->maximum()==64 && older->isEnabled() && !newer->isEnabled()
                && browser->toPlainText().contains("page-marker-64.") && !browser->toPlainText().contains("page-marker-0."),
                "Long trace did not start on a bounded latest page");
            older->click();
            check(!browser->toPlainText().contains("page-marker-64.") && newer->isEnabled(),"Older page showed a future row");
            newer->click();
            check(browser->toPlainText().contains("page-marker-64."),"Cannot navigate back to newest page");
            for (int i=0;i<65 && older->isEnabled();++i) older->click();
            check(browser->toPlainText().contains("page-marker-0."),"Oldest evidence inaccessible");
            latest->click();
            check(browser->toPlainText().contains("page-marker-64."),"Follow latest did not resume");
            slider->setValue(1);
            check(browser->toPlainText().contains("page-marker-1.") && !browser->toPlainText().contains("page-marker-2.")
                && !details->toPlainText().contains("page-marker-64."),"Page navigation leaked events beyond replay cursor");
            nav_->SelectRound(ref);
            check(!browser->toPlainText().contains("page-marker-"),"Long trace leaked into previous turn");
        }
        std::printf("Verified native replay %d events, %d calls, %d receipts, span %lld ms\n",
                    int(events.size()),calls,outputs,events.last().observedMs-events.first().observedMs);
        window_->close();
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(StoredTraceView)
