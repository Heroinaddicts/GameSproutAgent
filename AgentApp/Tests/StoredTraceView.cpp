#include "AgentLauncherApi.h"
#include "IAgentHistory.h"
#include "ISessionModule.h"
#include "IWorkbenchNavigation.h"
#include "ReaViews.h"
#include "SessionTreeDriver.h"
#include "ToolReceiptPresentation.h"
#include "TracePresentation.h"
#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDockWidget>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QHash>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QMainWindow>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRadioButton>
#include <QRegularExpression>
#include <QCryptographicHash>
#include <QScrollBar>
#include <QSlider>
#include <QSplitter>
#include <QTextBrowser>
#include <QTextBlock>
#include <QTextDocumentFragment>
#include <QTextLayout>
#include <QTextTable>
#include <QThreadPool>
#include <QTimer>
#include <QTreeView>
#include <QUuid>
#include <atomic>
#include <cstdio>
#include <memory>
#include <string>

namespace {
void check(bool ok,const char* msg) { if (!ok) throw std::runtime_error(msg); }

void checkOutputPresentation() {
    ProjectToolCall output;
    output.name = "create_file";
    output.arguments = {{"path",QStringLiteral("@output/报告.md")}, {"content","PRIVATE_CONTENT"}};
    const auto title = QStringLiteral("输出文件 · 报告.md");
    const auto actual = QStringLiteral("D:/导出 & <b>测试</b>/报告.md");
    AgentTraceEvent write, saved;
    write.text = "create_file";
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
    auto draft = write;
    draft.toolTarget = AgentToolTarget({{"path","@output/plan.html"},{"part",2},{"final",false},{"content","PRIVATE_DRAFT"}});
    check(TracePresentation::toolAction(draft).contains(QStringLiteral("暂存第 2 段")) &&
          !draft.toolTarget.contains("content"), "Part action does not distinguish staging from publication");
    AgentTraceEvent staged;
    staged.outcome = "ok";
    staged.text = QStringLiteral(R"({"ok":true,"staged":true,"part":2,"next_part":3,"path":"@output/plan.html","content":"PRIVATE_DRAFT","output_path":"PRIVATE_PATH"})");
    for (const bool compact : {false,true}) {
        const auto html = ToolReceiptPresentation::render(draft,staged,compact);
        check(html.contains(QStringLiteral("尚未生成文件")) && html.contains("plan.html") &&
              !html.contains("PRIVATE_") && !html.contains("@output/"), "Staged text advertised a published file or leaked content");
    }
    draft.toolTarget["final"] = true;
    check(TracePresentation::toolAction(draft).contains(QStringLiteral("合并 2 段")), "Final part action lost its segment count");
    write.toolTarget = {{"path","src/new.cpp"}};
    saved.toolTarget = {};
    saved.text = QStringLiteral(R"({"ok":true,"path":"src/new.cpp","version":"normal-version"})");
    check(ToolReceiptPresentation::render(write,saved).contains("normal-version"), "Ordinary creation receipt lost its version");
}

void checkCommandExportPresentation() {
    ProjectToolCall call;
    call.name = "export_command";
    call.arguments = {{"path",QStringLiteral("@output/汇总.csv")}, {"cwd","PRIVATE_CWD"},
                      {"inputs",QJsonArray{"PRIVATE_INPUT"}},
                      {"command","PRIVATE_PROGRAM PRIVATE_ARGUMENT"}};
    AgentTraceEvent start, result;
    start.text = "export_command";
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
        {"WORKSPACE_TOO_LARGE",QStringLiteral("只选择导出所需的文件")},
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
        start.text = call.name;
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
    start.text = "rea_inspect";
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
    call.arguments = {{"path","Calculator.dll"},{"view","il"},{"query","PRIVATE_FILTER"},{"method","0x06000003"}};
    start.toolTarget = AgentToolTarget(call.arguments);
    check(start.toolTarget["view"]=="il" && !start.toolTarget.contains("query") && !start.toolTarget.contains("method")
          && TracePresentation::toolAction(start).contains(".NET IL"), "IL replay omitted the view or leaked preview data");
    auto il = body;
    il["view"] = "il";
    il["path"] = "Calculator.dll";
    il["items"] = QJsonArray{"0x06000001 Type::<b>Answer</b>", "<a href='other'>ignored</a>"};
    result.outcome = "ok";
    result.text = QString::fromUtf8(QJsonDocument(il).toJson(QJsonDocument::Compact));
    const auto methods = ToolReceiptPresentation::render(start,result);
    check(!methods.contains("<a ") && methods.contains("&lt;b&gt;Answer") && !methods.contains("PRIVATE_"),
          "IL history exposed links or interpreted method names as markup");
    il["items"] = QJsonArray{"IL_0000: call <b>Operand</b>"};
    il["method"] = "0x06000001";
    il["next_offset"] = 64;
    result.text = QString::fromUtf8(QJsonDocument(il).toJson(QJsonDocument::Compact));
    for (const bool compact : {false,true}) {
        const auto html = ToolReceiptPresentation::render(start,result,compact);
        const auto text = QTextDocumentFragment::fromHtml(html).toPlainText();
        check(text.contains("IL_0000:") && text.contains("call") && text.contains("<b>Operand</b>")
              && text.contains("offset=64") && !html.contains("PRIVATE_"), "Unreadable IL instruction replay");
    }

    for (const auto& view : ReaViews::all()+ReaViews::official()) {
        call.arguments = {{"view",view.id},{"query","PRIVATE_FILTER"}};
        if (ReaViews::needsFile(view.id)) call.arguments["path"] = ReaViews::needsDirectory(view.id) ? "app-fixture" : "Calculator.dll";
        if (ReaViews::needsOther(view.id)) call.arguments["other"] = "CalculatorV2.dll";
        start.toolTarget = AgentToolTarget(call.arguments);
        const auto title = ProjectToolPresentation::action(call);
        check(title.contains(view.label) && TracePresentation::toolAction(start)==title &&
              !start.toolTarget.contains("query") && start.toolTarget["view"]==view.id,
              "REA view lost its replay title or kept a local filter");
        if (ReaViews::officialEntry(view.id)) check(title.contains(view.id),"Official tool ID missing in replay");
        if (ReaViews::needsOther(view.id)) check(title.contains("Calculator.dll") && title.contains("CalculatorV2.dll"),
                                     "API comparison lost one of the two files");
    }
    auto page = body;
    page["view"] = "compare";
    page["path"] = "Calculator.dll";
    page["other"] = "CalculatorV2.dll";
    page["offset"] = 8;
    page["next_offset"] = 16;
    page["cache_hit"] = true;
    page["items"] = QJsonArray{"method <b>Added</b>", "method Removed"};
    page["directions"] = QJsonArray{"added","removed"};
    start.toolTarget = {};
    result.text = QString::fromUtf8(QJsonDocument(page).toJson(QJsonDocument::Compact));
    for (const bool compact : {false,true}) {
        const auto html = ToolReceiptPresentation::render(start,result,compact);
        const auto text = QTextDocumentFragment::fromHtml(html).toPlainText();
        check(text.contains("Calculator.dll") && text.contains("CalculatorV2.dll") &&
              text.contains("+ method <b>Added</b>") && text.contains("- method Removed") && text.contains("offset=16") &&
              text.contains(QStringLiteral("本地缓存")) && html.contains(">9　") && !html.contains("PRIVATE_"),
              "Paged comparison lost its targets, next offset, cache state, row numbers or escaping");
    }
    page["view"] = "catalog";
    page["items"] = QJsonArray{QStringLiteral("types · .NET · 类型 · <b>test</b>"),
                               QStringLiteral("other · test · <a href='file:test'> · ignored")};
    result.text = QString::fromUtf8(QJsonDocument(page).toJson(QJsonDocument::Compact));
    const auto catalog = ToolReceiptPresentation::reaResult({},result.text,false,false,false,true);
    check(catalog.count("<a ")==1 && catalog.contains("rea-view:types") && catalog.contains("&lt;b&gt;test") &&
          !catalog.contains("Calculator") && !ToolReceiptPresentation::render(start,result).contains("<a "),
          "Catalog rendered an unregistered link, a stale path, active markup or an interactive history row");
    page["view"] = "inventory";
    result.text = QString::fromUtf8(QJsonDocument(page).toJson(QJsonDocument::Compact));
    check(!ToolReceiptPresentation::reaResult({},result.text,false,false,false,true).contains("<a "),
          "Arbitrary inventory text became executable");
    page["items"] = QJsonArray{QStringLiteral("artifact · inspect_artifact"), QStringLiteral("sample · index_only"),
                               QStringLiteral("sample · overview"),QStringLiteral("sample · <b>inspect_artifact</b>"),
                               QStringLiteral("sample · inspect_artifact · extra"),QStringLiteral("<a href='file:test'> · inspect_artifact")};
    result.text = QString::fromUtf8(QJsonDocument(page).toJson(QJsonDocument::Compact));
    const auto inventory = ToolReceiptPresentation::reaResult({},result.text,false,false,false,true);
    check(inventory.count("<a ")==1 && inventory.contains("rea-official:inspect_artifact") &&
          inventory.contains(ReaViews::label("inspect_artifact")) && inventory.contains(QStringLiteral("仅索引")) &&
          inventory.contains(ReaViews::officialEntry("inspect_artifact")->description) &&
          inventory.contains(QStringLiteral("已接入")) && inventory.contains("&lt;b&gt;inspect_artifact") &&
          !ToolReceiptPresentation::render(start,result).contains("<a "),
          "Official index linked an unregistered tool, markup or a history row");
    page["view"] = "strings";
    result.text = QString::fromUtf8(QJsonDocument(page).toJson(QJsonDocument::Compact));
    check(!ToolReceiptPresentation::reaResult({},result.text,false,false,false,true).contains("<a "),
          "An artifact string became an official tool shortcut");
    page["view"] = "inventory";
    page["items"] = QJsonArray{};
    result.text = QString::fromUtf8(QJsonDocument(page).toJson(QJsonDocument::Compact));
    const auto empty = ToolReceiptPresentation::reaResult({{"query","available:PRIVATE_FILTER"}},result.text,false,false,false,true);
    check(empty.contains(QStringLiteral("取消勾选")) && empty.contains(QStringLiteral("只看可调用")) &&
          !empty.contains("PRIVATE_FILTER") && !empty.contains("<a "),
          "Empty official search lacked guidance or exposed its filter");
}

void clickPreviewLink(QTextBrowser* result, const QString& label, const QString& link) {
    auto cursor = result->document()->find(label);
    check(!cursor.isNull(),"Preview link text missing");
    cursor.setPosition(cursor.selectionStart()+1);
    result->setTextCursor(cursor);
    result->ensureCursorVisible();
    auto* surface = result->viewport();
    const auto point = result->cursorRect(cursor).center();
    check(result->anchorAt(point)==link,"Preview row has no valid local link");
    const auto global = surface->mapToGlobal(point);
    QMouseEvent down(QEvent::MouseButtonPress,QPointF(point),QPointF(global),Qt::LeftButton,Qt::LeftButton,Qt::NoModifier);
    QMouseEvent up(QEvent::MouseButtonRelease,QPointF(point),QPointF(global),Qt::LeftButton,Qt::NoButton,Qt::NoModifier);
    QCoreApplication::sendEvent(surface,&down);
    QCoreApplication::sendEvent(surface,&up);
}

void checkErrorPresentation() {
    const auto blocked = QStringLiteral(R"(stream disconnected before completion: {"error":{"code":"tool_unavailable","message":"not available"}})");
    const auto network = QStringLiteral("stream disconnected before completion: request timed out");
    check(sessionErrorText(blocked) == QStringLiteral("当前任务未开放此操作，未执行工具调用。") &&
          sessionErrorText(network) == network,
          "Distinguish a structured tool rejection from transport problems");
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
    qint64 previewStepStart_=0, lastUpdate_=0, longestGap_=0;
    int previewUpdates_=0;
    std::atomic_int failedCaptureStep_{-1};
    std::unique_ptr<QThreadPool> captures_;
    QList<AgentTraceEvent> originalEvents_;
    template<class T> T* widget(const char* name) {
        auto* w=window_->findChild<T*>(name);
        check(w,name);
        return w;
    }
    void selectOfficial(const QString& id) {
        const auto* tool = ReaViews::officialEntry(id);
        check(tool,"Missing official tool registration");
        auto* groups = widget<QComboBox>("reaViewGroup");
        groups->setCurrentIndex(groups->findData(tool->group));
        auto* views = widget<QComboBox>("reaView");
        views->setCurrentIndex(views->findData(id));
        check(views->currentData()==id,"Official selector lost its tool");
    }
    bool chooseEntry(const QString& name) {
        auto* tree = widget<QTreeView>("reaFileTree");
        const auto root = tree->rootIndex();
        for (int i=0; i<tree->model()->rowCount(root); ++i) {
            const auto index = tree->model()->index(i,0,root);
            if (index.data().toString()!=name) continue;
            tree->setCurrentIndex({});
            tree->setCurrentIndex(index);
            return true;
        }
        return false; // QFileSystemModel loads asynchronously.
    }
    void checkCaptures() const {
        const int step=failedCaptureStep_.load();
        if (step>=0)
            throw std::runtime_error("REA preview capture failed at step "+std::to_string(step));
    }
    void preview(const AgentTraceRef& ref, const QString& mode) {
        // Each phase includes waiting for the previous action's observable result.
        static constexpr const char* phases[] = {
            "open_session", "reject_outside", "open_exports", "exports", "strings",
            "cancel_il", "il_methods", "il_first", "il_last", "il_previous", "il_back", "il_insert",
            "open_catalog", "catalog", "catalog_next", "catalog_previous", "sections", "inventory",
            "choose_other", "compare", "compare_narrow", "open_official", "official_tools",
            "official_index", "official_empty", "official_search", "official_artifact", "official_pair",
            "open_directory", "choose_directory", "official_directory", "open_settings",
            "official_settings", "read_only", "screenshots"
        };
        const bool runtime = mode=="Runtime";
        const auto now = [this] { return previewClock_.isValid() ? previewClock_.elapsed() : 0; };
        const auto report = [&](int step, const char* event) {
            const auto elapsed = now();
            const auto* cancel = window_ ? window_->findChild<QPushButton*>("reaCancelPreviewButton") : nullptr;
            std::fprintf(stderr, "AgentApp preview mode=%s step=%d phase=%s event=%s elapsed_ms=%lld "
                         "step_ms=%lld updates=%d max_gap_ms=%lld busy=%d\n",
                         runtime ? "Runtime" : "Offline",step,!runtime && step==5 ? "read_only" : phases[step],
                         event,elapsed,elapsed-previewStepStart_,previewUpdates_,longestGap_,cancel && cancel->isVisible());
            std::fflush(stderr);
        };
        const int step = previewStep_;
        if (!step) report(step,"begin");
        const auto elapsed = now();
        longestGap_=qMax(longestGap_,elapsed-lastUpdate_);
        lastUpdate_=elapsed;
        ++previewUpdates_;
        const auto enforceBudget = [&](qint64 ms) {
            if (ms<45000) return;
            report(step,"timeout");
            throw std::runtime_error("REA preview exceeded its 45000 ms total budget");
        };
        enforceBudget(elapsed);
        try {
            checkCaptures();
            advancePreview(ref,mode);
        } catch (...) {
            report(step,"failed");
            throw;
        }
        if (previewStep_==step && !done_) return;
        const auto finished=now();
        longestGap_=qMax(longestGap_,finished-lastUpdate_);
        enforceBudget(finished);
        report(step,"end");
        if (done_) {
            std::puts("Verified local REA preview, retained draft, read-only Agent and unchanged timeline");
            window_->close();
            return;
        }
        lastUpdate_=previewStepStart_=now();
        longestGap_=0;
        previewUpdates_=0;
        report(previewStep_,"begin");
    }
    void advancePreview(const AgentTraceRef& ref, const QString& mode) {
        const auto draft = QStringLiteral("保留我的原始草稿\n第二行");
        const auto path = QStringLiteral("sample data.bin");
        const auto filter = QStringLiteral("fIXture tWO");
        auto* input = widget<QPlainTextEdit>("messageInput");
        auto* open = widget<QPushButton>("reaAnalysisButton");
        const auto capture = [this](const QString& file) {
            const auto home = qEnvironmentVariable("REPLAY_EVIDENCE");
            // Snapshot the exact UI state here. Encode all PNGs on a single fixture
            // worker so that tool completions and deferred deletes can be dispatched.
            const QImage image = widget<QDialog>("reaAnalysisDialog")->grab().toImage();
            check(!home.isEmpty() && !image.isNull(),"REA preview capture failed");
            if (!captures_) {
                captures_=std::make_unique<QThreadPool>();
                captures_->setMaxThreadCount(1);
            }
            captures_->start([this,image,path=home+"/"+file,step=previewStep_] {
                if (!image.save(path) && failedCaptureStep_.load()<0) failedCaptureStep_.store(step);
            });
        };
        if (!previewStep_) {
            checkReaPresentation();
            originalEvents_ = history_->Timeline(ref);
            check(!originalEvents_.isEmpty() && nav_->OpenSession(qEnvironmentVariable("REPLAY_PROJECT"),ref.sessionId),
                  "Missing preview fixture or session");
            previewClock_.start();
            ++previewStep_;
            return;
        }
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
            check(views->count()==ReaViews::all().size() && views->currentData()=="overview","Missing REA views or wrong default");
            for (const auto key : {"overview","strings","imports","exports","il","assembly","types","references","fields",
                                  "resources","compare","sections","pe_resources","elf_notes","wasm","archive","packages",
                                  "catalog","inventory"})
                check(views->findData(QString::fromLatin1(key))>=0,"REA view missing");
            for (const auto& entry : ReaViews::all()) {
                const auto index = views->findData(entry.id);
                check(views->itemText(index).contains(entry.label) && !views->itemData(index,Qt::ToolTipRole).toString().isEmpty(),
                      "REA view has no usable label or description");
            }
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
                capture("rea-preview.png");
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
            if (mode!="Runtime") nav_->SelectRound(ref);
        } else if (mode=="Runtime" && previewStep_==5) {
            if (window_->findChild<QDialog*>("reaAnalysisDialog")) return;
            open->click();
            widget<QLineEdit>("reaFilePath")->setText("Calculator.dll");
            auto* views = widget<QComboBox>("reaView");
            views->setCurrentIndex(views->findData("il"));
            auto* run = widget<QPushButton>("reaPreviewButton");
            auto* query = widget<QLineEdit>("reaQuery");
            query->setText("AlsoAnswer");
            run->click();
            query->setText("longAns");
            check(run->isEnabled(),"Changing IL filter did not cancel in-flight preview");
            run->click();
        } else if (mode=="Runtime" && (previewStep_==6 || previewStep_==10)) {
            if (!widget<QPushButton>("reaPreviewButton")->isEnabled()) return;
            auto* result = widget<QTextBrowser>("reaPreviewResult");
            check(!result->toPlainText().contains("AlsoAnswer") &&
                  widget<QLineEdit>("reaQuery")->text()=="longAns", "IL filter or return to method list failed");
            if (previewStep_==6) capture("rea-il-methods.png");
            clickPreviewLink(result,"LongAnswer","rea-method:0x06000003");
        } else if (mode=="Runtime" && previewStep_>=7 && previewStep_<=9) {
            if (!widget<QPushButton>("reaPreviewButton")->isEnabled()) return;
            const auto text = widget<QTextBrowser>("reaPreviewResult")->toPlainText();
            auto* back = widget<QPushButton>("reaBackToMethods");
            auto* prev = widget<QPushButton>("reaPreviousPage");
            auto* next = widget<QPushButton>("reaNextPage");
            check(back->isVisible() && text.contains(QStringLiteral("操作码")) && !input->toPlainText().contains("Calculator.dll"),
                  "IL method selection failed or changed the draft");
            if (previewStep_==8) {
                check(prev->isEnabled() && !next->isEnabled() && text.contains("IL_0040:") &&
                      text.contains("ldc.i4.s") && text.contains("42") && text.contains("ret"),"Missing final IL page");
                capture("rea-il-operands.png");
                prev->click();
            } else {
                check(!prev->isEnabled() && next->isEnabled() && text.contains("IL_0000:") &&
                      text.contains("nop") && !text.contains("IL_0040:"),"Incorrect first IL page");
                if (previewStep_==7) {
                    capture("rea-il-instructions.png");
                    next->click();
                }
                else back->click();
            }
        } else if (mode=="Runtime" && previewStep_==11) {
            if (!widget<QPushButton>("reaPreviewButton")->isEnabled()) return;
            widget<QPushButton>("reaInsertButton")->click();
            const auto updated = input->toPlainText();
            QFile assembly(qEnvironmentVariable("REPLAY_EVIDENCE")+"/project/Calculator.dll");
            check(assembly.open(QIODevice::ReadOnly),"Missing assembly for the IL draft");
            const auto expected=QString::fromLatin1(QCryptographicHash::hash(assembly.readAll(),QCryptographicHash::Sha256).toHex());
            check(updated.startsWith(draft) && updated.contains("Calculator.dll") && updated.contains("0x06000003")
                  && updated.contains("expected_sha256="+expected)
                  && !updated.contains("longAns",Qt::CaseInsensitive) && !updated.contains("IL_0000"),
                  "Inserted IL draft lost the target or copied private preview data");
        } else if (mode=="Runtime" && previewStep_==12) {
            if (window_->findChild<QDialog*>("reaAnalysisDialog")) return;
            open->click();
            auto* limit = widget<QComboBox>("reaPageSize");
            check(limit->currentData()==64 && limit->findData(8)>=0,"Unexpected REA page size options");
            limit->setCurrentIndex(limit->findData(8));
            widget<QPushButton>("reaCatalogButton")->click();
        } else if (mode=="Runtime" && previewStep_>=13 && previewStep_<=15) {
            if (!widget<QPushButton>("reaPreviewButton")->isEnabled()) return;
            auto* result = widget<QTextBrowser>("reaPreviewResult");
            auto* prev = widget<QPushButton>("reaPreviousPage");
            auto* next = widget<QPushButton>("reaNextPage");
            auto* views = widget<QComboBox>("reaView");
            auto* file = widget<QLineEdit>("reaFilePath");
            const bool second = previewStep_==14;
            check(views->currentData()=="catalog" && !file->isVisible() && file->text().isEmpty() &&
                  !widget<QTreeView>("reaFileTree")->isVisible() && !widget<QLineEdit>("reaOtherPath")->isVisible() &&
                  next->isVisible() && next->isEnabled() && prev->isEnabled()==second &&
                  result->toPlainText().contains(ReaViews::label(second ? "compare" : "sections")),
                  "Pathless REA catalog or paging outside IL failed");
            if (previewStep_==13) {
                capture("rea-catalog.png");
                next->click();
            } else if (second) prev->click();
            else {
                clickPreviewLink(result,ReaViews::label("sections"),"rea-view:sections");
                check(views->currentData()=="sections" && file->isVisible() && !next->isVisible() &&
                      result->toPlainText().isEmpty() && !widget<QLabel>("reaViewDescription")->text().isEmpty(),
                      "Catalog selection retained old results or ran a view without consent");
                file->setText(path);
                widget<QPushButton>("reaPreviewButton")->click();
            }
        } else if (mode=="Runtime" && previewStep_==16) {
            if (!widget<QPushButton>("reaPreviewButton")->isEnabled()) return;
            check(widget<QTextBrowser>("reaPreviewResult")->toPlainText().contains(".rdata"),
                  "Section table did not show the data section");
            auto* views = widget<QComboBox>("reaView");
            views->setCurrentIndex(views->findData("inventory"));
            widget<QPushButton>("reaPreviewButton")->click();
        } else if (mode=="Runtime" && previewStep_==17) {
            if (!widget<QPushButton>("reaPreviewButton")->isEnabled()) return;
            auto* result = widget<QTextBrowser>("reaPreviewResult");
            check(!result->toPlainText().contains(path) && widget<QCheckBox>("reaAvailableOnly")->isVisible() &&
                  widget<QPushButton>("reaNextPage")->isVisible() && widget<QPushButton>("reaNextPage")->isEnabled(),
                  "Official directory used a file or omitted its filter or pagination");
            capture("rea-inventory.png");
            auto* views = widget<QComboBox>("reaView");
            views->setCurrentIndex(views->findData("compare"));
            auto* file = widget<QLineEdit>("reaFilePath");
            auto* other = widget<QLineEdit>("reaOtherPath");
            check(file->isVisible() && other->isVisible() && file->text()==path && other->text().isEmpty(),
                  "Comparison picker lost the original file or omitted the second file");
            file->setText("Calculator.dll");
            widget<QPushButton>("reaPreviewButton")->click();
            check(widget<QLabel>("reaError")->isVisible(),"Comparison accepted a missing second file");
            other->setText("../outside.bin");
            widget<QPushButton>("reaInsertButton")->click();
            check(widget<QLabel>("reaError")->isVisible() && !input->toPlainText().contains("outside.bin"),
                  "Comparison draft accepted an out-of-project second file");
            widget<QRadioButton>("reaOtherTarget")->click();
        } else if (mode=="Runtime" && previewStep_==18) {
            if (!chooseEntry("CalculatorV2.dll")) return;
            check(widget<QLineEdit>("reaOtherPath")->text()=="CalculatorV2.dll" &&
                  widget<QLineEdit>("reaFilePath")->text()=="Calculator.dll",
                  "Project tree wrote the selected file to the wrong comparison target");
            widget<QPushButton>("reaPreviewButton")->click();
        } else if (mode=="Runtime" && previewStep_==19) {
            if (!widget<QPushButton>("reaPreviewButton")->isEnabled()) return;
            const auto text = widget<QTextBrowser>("reaPreviewResult")->toPlainText();
            check(text.contains("Calculator.dll") && text.contains("CalculatorV2.dll") && text.contains("LongAnswer") &&
                  text.contains("NextAnswer") && !input->toPlainText().contains("CalculatorV2.dll"),
                  "Public API comparison lost a target, missed the renamed method or changed the draft");
            capture("rea-compare.png");
            auto* dialog = widget<QDialog>("reaAnalysisDialog");
            dialog->resize(550,dialog->height());
            widget<QLineEdit>("reaQuery")->setText("nExtAns");
            widget<QPushButton>("reaPreviewButton")->click();
        } else if (mode=="Runtime" && previewStep_==20) {
            if (!widget<QPushButton>("reaPreviewButton")->isEnabled()) return;
            auto* result = widget<QTextBrowser>("reaPreviewResult");
            auto* split = qobject_cast<QSplitter*>(result->parentWidget());
            check(split && split->orientation()==Qt::Vertical && result->toPlainText().contains("NextAnswer") &&
                  !result->toPlainText().contains("LongAnswer"),"Narrow layout or comparison filter failed");
            capture("rea-compare-narrow.png");
            widget<QPushButton>("reaInsertButton")->click();
            const auto updated = input->toPlainText();
            check(updated.startsWith(draft) && updated.contains("Calculator.dll") && updated.contains("CalculatorV2.dll") &&
                  updated.contains("API") && !updated.contains("nExtAns",Qt::CaseInsensitive) && !updated.contains("LongAnswer"),
                  "Comparison draft lost a file, a previous edit or included local results");
        } else if (mode=="Runtime" && previewStep_==21) {
            if (window_->findChild<QDialog*>("reaAnalysisDialog")) return;
            open->click();
            auto* groups = widget<QComboBox>("reaViewGroup");
            auto* views = widget<QComboBox>("reaView");
            check(groups->count()>1 && views->maxVisibleItems()<=10,"Official tools were not grouped");
            for (const auto& tool : ReaViews::official()) {
                const int group = groups->findData(tool.group);
                check(group>0,"Registered tool has no selectable group");
                groups->setCurrentIndex(group);
                const int index = views->findData(tool.id);
                check(index>=0 && views->itemText(index).contains(tool.label),"Official tool has no localized selector");
            }
            selectOfficial("inspect_artifact");
            widget<QLineEdit>("reaFilePath")->setText(path);
            widget<QPushButton>("reaInventoryButton")->click();
        } else if (mode=="Runtime" && previewStep_==22) {
            if (!widget<QPushButton>("reaPreviewButton")->isEnabled()) return;
            auto* available = widget<QCheckBox>("reaAvailableOnly");
            auto* result = widget<QTextBrowser>("reaPreviewResult");
            const auto limit = widget<QComboBox>("reaPageSize")->currentData().toInt();
            check(available->isVisible() && available->isChecked() && widget<QComboBox>("reaView")->currentData()=="inventory" &&
                  result->toHtml().count("rea-official:")==qMin<qsizetype>(limit,ReaViews::official().size()) &&
                  !result->toPlainText().contains(QStringLiteral("仅索引")) && result->toPlainText().contains(QStringLiteral("用途")),
                  "Official directory did not open with callable tools and descriptions");
            capture("rea-official-tools.png");
            available->click();
        } else if (mode=="Runtime" && previewStep_==23) {
            if (!widget<QPushButton>("reaPreviewButton")->isEnabled()) return;
            auto* available = widget<QCheckBox>("reaAvailableOnly");
            check(!available->isChecked() && widget<QTextBrowser>("reaPreviewResult")->toPlainText().contains(QStringLiteral("仅索引")) &&
                  widget<QPushButton>("reaNextPage")->isEnabled(),"Unchecking callable-only did not show the full tool index");
            capture("rea-official-index.png");
            widget<QLineEdit>("reaQuery")->setText("no-such-tool-example");
            available->click();
        } else if (mode=="Runtime" && previewStep_==24) {
            if (!widget<QPushButton>("reaPreviewButton")->isEnabled()) return;
            check(widget<QTextBrowser>("reaPreviewResult")->toPlainText().contains(QStringLiteral("取消勾选")) &&
                  !widget<QPushButton>("reaNextPage")->isVisible(),"Empty official search retained paging or lost its hint");
            widget<QLineEdit>("reaQuery")->setText(ReaViews::label("inspect_artifact"));
        } else if (mode=="Runtime" && previewStep_==25) {
            if (!widget<QPushButton>("reaPreviewButton")->isEnabled()) return;
            auto* result = widget<QTextBrowser>("reaPreviewResult");
            if (result->toPlainText().isEmpty()) return; // Wait for the live directory search.
            check(result->toHtml().contains("rea-official:inspect_artifact") && !result->toPlainText().contains(path),
                  "Localized available-only tool search lost inspect_artifact");
            capture("rea-official-filter.png");
            clickPreviewLink(result,ReaViews::label("inspect_artifact"),"rea-official:inspect_artifact");
            check(widget<QComboBox>("reaView")->currentData()=="inspect_artifact" && result->toPlainText().isEmpty() &&
                  widget<QLineEdit>("reaFilePath")->text()==path && widget<QLineEdit>("reaFilePath")->isVisible() &&
                  widget<QLineEdit>("reaQuery")->text().isEmpty() && !widget<QCheckBox>("reaAvailableOnly")->isVisible() &&
                  !widget<QLineEdit>("reaOtherPath")->isVisible() && !input->toPlainText().contains("inspect_artifact"),
                  "Official tool selection ran prematurely or lost the chosen file");
            widget<QPushButton>("reaPreviewButton")->click();
        } else if (mode=="Runtime" && previewStep_==26) {
            if (!widget<QPushButton>("reaPreviewButton")->isEnabled()) return;
            const auto text = widget<QTextBrowser>("reaPreviewResult")->toPlainText();
            const QRegularExpression pe(QStringLiteral("(?<![a-z])pe(?![a-z])"),QRegularExpression::CaseInsensitiveOption);
            check(text.contains("inspect_artifact") && text.contains(path) && pe.match(text).hasMatch() &&
                  (text.contains("SHA-256",Qt::CaseInsensitive) || text.contains("sha256",Qt::CaseInsensitive)) &&
                  !input->toPlainText().contains("inspect_artifact"),"Real official artifact inspection failed");
            capture("rea-official-artifact.png");
            const auto before=input->toPlainText();
            check(before.startsWith(draft) && before.contains("expected_sha256="),"Earlier IL draft lost its version");
            widget<QPushButton>("reaInsertButton")->click();
            const auto updated = input->toPlainText();
            const auto added=updated.mid(before.size());
            check(updated.startsWith(before) && added.contains("inspect_artifact") && !added.contains("available:") &&
                  !added.contains("SHA-256",Qt::CaseInsensitive) && !added.contains("sha256",Qt::CaseInsensitive) &&
                  !QRegularExpression("[a-fA-F0-9]{64}").match(added).hasMatch(),
                  "Official draft omitted the tool ID or copied preview content");
        } else if (mode=="Runtime" && previewStep_==27) {
            if (window_->findChild<QDialog*>("reaAnalysisDialog")) return;
            open->click();
            const auto* tool = ReaViews::officialEntry("compare_managed_members");
            check(tool && ReaViews::needsOther(tool->id),"Official managed comparison is unavailable");
            selectOfficial(tool->id);
            check(widget<QLineEdit>("reaOtherPath")->isVisible(),"Official comparison lacks a second file selector");
            widget<QLineEdit>("reaFilePath")->setText("Calculator.dll");
            widget<QLineEdit>("reaOtherPath")->setText("CalculatorV2.dll");
            widget<QLineEdit>("reaQuery")->setText("PRIVATE_FILTER");
            const auto before = input->toPlainText();
            widget<QPushButton>("reaInsertButton")->click();
            const auto added = input->toPlainText().mid(before.size());
            check(added.contains(tool->id) && added.contains("Calculator.dll") && added.contains("CalculatorV2.dll") &&
                  !added.contains("PRIVATE_FILTER"),"Official comparison draft lost a file or exposed a filter");
        } else if (mode=="Runtime" && previewStep_==28) {
            if (window_->findChild<QDialog*>("reaAnalysisDialog")) return;
            open->click();
            auto* field = widget<QLineEdit>("reaFilePath");
            field->setText(path);
            selectOfficial("inspect_desktop_application");
            check(field->isVisible() && field->text().isEmpty(),"Directory view reused a file selection");
            for (const auto& invalid : QStringList{".","../outside.bin",path}) {
                field->setText(invalid);
                widget<QPushButton>("reaPreviewButton")->click();
                check(widget<QLabel>("reaError")->isVisible(),"Directory operation accepted a file or invalid root");
            }
        } else if (mode=="Runtime" && previewStep_==29) {
            if (!chooseEntry("app-fixture")) return;
            check(widget<QLineEdit>("reaFilePath")->text()=="app-fixture" &&
                  widget<QTextBrowser>("reaPreviewResult")->toPlainText().isEmpty(),
                  "Tree selection lost the subdirectory or ran before confirmation");
            widget<QPushButton>("reaPreviewButton")->click();
        } else if (mode=="Runtime" && previewStep_==30) {
            if (!widget<QPushButton>("reaPreviewButton")->isEnabled()) return;
            const auto text = widget<QTextBrowser>("reaPreviewResult")->toPlainText();
            check(text.contains("inspect_desktop_application") && text.contains("app-fixture") &&
                  text.contains(QStringLiteral("桌面程序目录")) && !text.contains(QStringLiteral("分析失败")) &&
                  !text.contains(QStringLiteral("回执不完整")),"Official app directory inspection failed");
            capture("rea-official-directory.png");
            auto* field = widget<QLineEdit>("reaFilePath");
            selectOfficial("inspect_oci_image_layout");
            check(field->text()=="app-fixture","OCI layout did not retain the subdirectory selection");
            selectOfficial("inspect_artifact");
            check(field->text()==path,"Switching back to a file lost the previous selection");
            field->setText("app-fixture");
            widget<QPushButton>("reaInsertButton")->click();
            check(widget<QLabel>("reaError")->isVisible(),"A file-only operation accepted a directory");
            selectOfficial("inspect_desktop_application");
            const auto before = input->toPlainText();
            widget<QPushButton>("reaInsertButton")->click();
            const auto added = input->toPlainText().mid(before.size());
            check(added.contains("inspect_desktop_application") && added.contains("app-fixture") &&
                  added.contains(QStringLiteral("子目录")) && !added.contains("App.exe"),"Directory draft lost its scope");
        } else if (mode=="Runtime" && previewStep_==31) {
            if (window_->findChild<QDialog*>("reaAnalysisDialog")) return;
            open->click();
            widget<QLineEdit>("reaFilePath")->setText(path);
            selectOfficial("inspect_analysis_settings");
            check(!widget<QLineEdit>("reaFilePath")->isVisible() && !widget<QTreeView>("reaFileTree")->isVisible() &&
                  !widget<QLineEdit>("reaOtherPath")->isVisible() && !widget<QCheckBox>("reaAvailableOnly")->isVisible(),
                  "Settings inspection requires an unexpected file or inventory option");
            widget<QPushButton>("reaPreviewButton")->click();
        } else if (mode=="Runtime" && previewStep_==32) {
            if (!widget<QPushButton>("reaPreviewButton")->isEnabled()) return;
            const auto text = widget<QTextBrowser>("reaPreviewResult")->toPlainText();
            check(text.contains("inspect_analysis_settings") && text.contains(QStringLiteral("运行参数")) &&
                  !text.contains(QStringLiteral("分析失败")) && !text.contains(QStringLiteral("回执不完整")) &&
                  !text.contains(path),"Pathless official settings returned an error or retained a file");
            capture("rea-official-settings.png");
            const auto before = input->toPlainText();
            widget<QPushButton>("reaInsertButton")->click();
            const auto added = input->toPlainText().mid(before.size());
            check(added.contains("inspect_analysis_settings") && !added.contains("inventory") && !added.contains(path),
                  "Settings draft exposed a previous file or selected inventory");
            nav_->SelectRound(ref);
        } else if (mode=="Runtime" && previewStep_==34) {
            // Keep every write and its assertion inside the same 45 s deadline.
            check(bool(captures_),"No REA preview captures were queued");
            if (!captures_->waitForDone(0)) return;
            checkCaptures();
            done_=true;
            return;
        } else {
            check(!open->isEnabled() && !open->isVisibleTo(window_),"Read-only Agent page exposes REA");
            open->click();
            for (auto* dialog : window_->findChildren<QDialog*>("reaAnalysisDialog"))
                check(!dialog->isVisible(),"Read-only Agent page opened an inspection");
            check(history_->Timeline(ref)==originalEvents_,"Manual preview altered Agent history");
            if (mode!="Runtime") {
                done_=true;
                return;
            }
        }
        ++previewStep_;
    }
    void checkLivePages(IAgentTraceWriter& writer, const QString& project, const QString& parent,
                        const AgentTraceRef& original, int pageSize) {
        check(pageSize>6 && pageSize<65 && !parent.isEmpty() && parent!=original.sessionId &&
              nav_->OpenSession(project,parent),"Cannot open independent parent timeline");
        const AgentTraceRef live{parent,"page-thread",QUuid::createUuid().toString(QUuid::WithoutBraces),{}};
        auto* browser=widget<QTextBrowser>("agentTimeline");
        auto* slider=widget<QSlider>("traceReplay");
        auto* older=widget<QPushButton>("traceOlder");
        auto* latest=widget<QPushButton>("traceLatest");
        QStringList rows;
        auto append=[&](int count) {
            for (int i=0;i<count;++i) {
                const auto id=QString::number(rows.size());
                rows.append("live-row-"+id+".");
                writer.Observe(live,"progress",id,rows.last());
            }
        };
        auto expect=[&](const QStringList& wanted) {
            const auto text=browser->toPlainText();
            QStringList shown;
            auto matches=QRegularExpression(QStringLiteral(R"(live-row-(?:\d+|proof)\.)")).globalMatch(text);
            while (matches.hasNext()) shown.append(matches.next().captured());
            if (shown!=wanted)
                std::fprintf(stderr,"Expected %s, saw %s\n",qPrintable(wanted.join(' ')),qPrintable(shown.join(' ')));
            check(shown==wanted && !text.contains("page-marker-"),"Missing, repeated, stale or foreign timeline rows");
            if (wanted.contains("live-row-proof."))
                check(text.count(QStringLiteral("收起"))==1,"Expanded receipt duplicated or folded during refresh");
        };
        auto advance=[&](int count) {
            append(count);
            // Wait for the normal trace subscription, without selecting the turn again.
            // The tool start and its receipt occupy two slider positions but one visible row.
            QEventLoop loop;
            QTimer poll;
            QObject::connect(&poll,&QTimer::timeout,&loop,[&] {
                if (slider->maximum()==rows.size()) loop.quit();
            });
            poll.start(10);
            QTimer::singleShot(5000,&loop,&QEventLoop::quit);
            if (slider->maximum()!=rows.size()) loop.exec();
            check(slider->maximum()==rows.size() && slider->value()==slider->maximum(),"Live trace did not advance");
        };
        append(pageSize-2);
        writer.Observe(live,"tool-start","proof","read_file",0,{},{},-1,{{"path","sample.txt"}});
        writer.Observe(live,"tool-result","proof",
                       R"({"ok":true,"path":"sample.txt","lines":[{"number":1,"text":"live-row-proof."}]})",0,{},"ok");
        nav_->SelectRound(live);
        expect(rows);
        const auto link=browser->document()->find(QStringLiteral("展开"));
        check(!link.isNull() && link.charFormat().anchorHref().startsWith("event:"),"Missing live receipt link");
        browser->anchorClicked(QUrl(link.charFormat().anchorHref()));
        rows.append("live-row-proof.");
        expect(rows);
        advance(1);
        expect(rows);
        advance(3);
        expect(rows.mid(3));
        older->click();
        const auto pinned=rows.mid(0,3);
        expect(pinned);
        advance(2);
        expect(pinned);
        check(latest->isEnabled() && !browser->toPlainText().contains("sample.txt"),
              "Pinned page followed a new receipt without a click");
        latest->click();
        expect(rows.mid(rows.size()-pageSize));
        advance(1);
        expect(rows.mid(rows.size()-pageSize));
        older->click();
        expect(rows.mid(0,6));
        latest->click();
        const auto reading=rows.mid(rows.size()-pageSize);
        expect(reading);
        auto* scroll=browser->verticalScrollBar();
        check(scroll->maximum()>0 && scroll->value()==scroll->maximum(),"Timeline has no scrollable tail");
        QKeyEvent up(QEvent::KeyPress,Qt::Key_PageUp,Qt::NoModifier);
        QCoreApplication::sendEvent(browser,&up);
        const int offset=scroll->value();
        check(offset<scroll->maximum(),"Page Up did not leave the live timeline tail");
        advance(2);
        expect(reading);
        check(scroll->value()==offset && latest->isEnabled(),"New progress displaced the timeline being read");
        latest->click();
        expect(rows.mid(rows.size()-pageSize));
        advance(1);
        expect(rows.mid(rows.size()-pageSize));
        check(scroll->value()==scroll->maximum(),"Following new progress did not return to the timeline tail");
        check(nav_->OpenSession(project,original.sessionId),"Cannot return to the replayed session");
        nav_->SelectRound(original);
        check(browser->toPlainText().contains("page-marker-64.") && !browser->toPlainText().contains("live-row-") &&
              !widget<QTextBrowser>("agentDetails")->toPlainText().contains("live-row-"),
              "Backtracking leaked the other session's page or receipt");
    }
    bool Initialize(AgentApp::AgentViewApi* api) override {
        nav_=api->GetAgentView<IWorkspaceTree>("HierarchyUI");
        history_=api->GetAgentModule<IAgentHistory>("AgentRunModule");
        return nav_ && history_;
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        auto* writer=dynamic_cast<IAgentTraceWriter*>(history_);
        QFile input(qEnvironmentVariable("REPLAY_EVIDENCE")+"/trace-input.json");
        check(writer && input.open(QIODevice::ReadOnly),"Missing replay input");
        const auto source=QJsonDocument::fromJson(input.readAll()).object();
        check(source["source"]=="offline" && source["version"]==1,"Unexpected fixture source");
        for (const auto value : source["events"].toArray()) {
            const auto row=value.toObject();
            const AgentTraceRef ref{source["session"].toString(),source["thread"].toString(),
                                    source["turn"].toString(),row["actor"].toString()};
            writer->Observe(ref,row["kind"].toString(),row["item"].toString(),row["text"].toString(),
                            row["ticket"].toInteger(),row["action"].toString(),row["outcome"].toString(),
                            row["ms"].toInteger(),row["toolTarget"].toObject());
        }
        for(auto* w:QApplication::topLevelWidgets()) if ((window_=qobject_cast<QMainWindow*>(w))) {
            window_->setAttribute(Qt::WA_DontShowOnScreen);
            break;
        }
    }
    void Update(AgentApp::AgentViewApi* api) override {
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
        const auto* sessionRow=SessionTreeDriver::row(widget<QTreeWidget>("sessionTree"),ref.sessionId);
        check(sessionRow && sessionRow->childCount(),"Missing live agent row");
        const auto liveState=sessionRow->child(0)->text(1);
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
            const auto tooltip=sessionRow->child(0)->toolTip(0);
            check(sessionRow->child(0)->text(1)==liveState && tooltip.contains(QStringLiteral("回放")),
                  "Historical payment failure replaced or obscured the live session state");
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
            const int pageSize=int(browser->toPlainText().count("page-marker-"));
            slider->setValue(1);
            check(browser->toPlainText().contains("page-marker-1.") && !browser->toPlainText().contains("page-marker-2.")
                && !details->toPlainText().contains("page-marker-64."),"Page navigation leaked events beyond replay cursor");
            auto* sessions=api->GetAgentModule<ISessionModule>("SessionModule");
            check(sessions,"Missing session directory");
            QString parent;
            for (const auto& session:sessions->Sessions(pid))
                if (session.id==ref.sessionId) parent=session.parentSessionId;
            checkLivePages(*writer,pid,parent,longTurn,pageSize);
            nav_->SelectRound(ref);
            check(!browser->toPlainText().contains("page-marker-"),"Long trace leaked into previous turn");
        }
        std::printf("Verified native replay %d events, %d calls, %d receipts, span %lld ms\n",
                    int(events.size()),calls,outputs,events.last().observedMs-events.first().observedMs);
        window_->close();
    }
    void Release(AgentApp::AgentViewApi*) override {
        // Also join outstanding writes on the assertion/timeout path before DLL unload.
        captures_.reset();
    }
};
}
AgentViewInstance(StoredTraceView)
