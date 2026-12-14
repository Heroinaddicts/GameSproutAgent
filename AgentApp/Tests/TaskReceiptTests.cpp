#include "ReaViews.h"
#include "TaskReceipt.h"
#include "ProjectToolPresentation.h"
#include <QCoreApplication>
#include <QJsonDocument>
#include <cstdio>
#include <stdexcept>

namespace {
void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}
void checkReceipts() {
    AgentTaskRecord task;
    task.id = "read-task";
    task.spec.kind = "read";
    task.spec.title = "Read the proof";
    ProjectToolRecord read;
    read.call = {"session", "child", "turn", "read-call", "root", "read_file", {{"path", "proof.txt"}}};
    read.status = "completed";
    const auto label=[](const QString& tool, const QJsonObject& args) {
        return ProjectToolPresentation::action(tool,AgentToolTarget(args));
    };
    check(label("ticket_find_files",{{"path","src"},{"pattern","*.go"}})==QStringLiteral("查找文件 · src 中的「*.go」") &&
          label("ticket_search_text",{{"path","src"},{"query","Flush"}}).contains(QStringLiteral("src 中的「Flush」")),
          "Discovery label omitted its query or scope");
    check(label("ticket_read_file",{{"path","src/file.go"},{"start_line",81}})==QStringLiteral("读取文件 · src/file.go（从第 81 行起）") &&
          label("ticket_list_directory",{{"path","."}})==QStringLiteral("扫描目录 · 工单根目录"),
          "File and directory labels lost the requested location");
    check(label("ticket_build",{{"system","go"},{"cwd","tests"}})==QStringLiteral("编译 Go 包 · tests") &&
          label("run_isolated_command",{{"command","go version"},{"cwd","src"}})==QStringLiteral("运行隔离命令 · go · src"),
          "Build and shell operations lack a concrete target");
    check(label("run_project_command",{{"command","go test ."},{"root","Engine"},{"cwd","src"}})
          ==QStringLiteral("在临时副本中运行命令 · go · Engine/src"),"Managed shell lost its temporary scope");
    check(!AgentToolTarget({{"path","src/file.go"},{"new_text","private body"}}).contains("new_text"),
          "File replacement content was copied into a display label");
    read.summary = "proof.txt:1: B3-SXHDDW3JLLNX\n";
    auto foreign = read;
    foreign.call.threadId = "other-child";
    foreign.summary = "UNRELATED";
    const auto r = TaskReceipt::Build(task, "child", "turn", "completed", "proof.", {}, {read, foreign}, {}, 2048);
    const auto evidence = r.json["evidence"].toArray();
    check(r.status == "completed" && r.json["agent_answer"].toString() == "proof.", "Lost actual child answer");
    check(evidence.size() == 1 && evidence.first().toObject()["excerpt"].toString() == read.summary
          && evidence.first().toObject()["call_id"].toString() == "read-call" && r.text.contains(read.summary),
          "The child's incorrect summary hid the real file evidence");
    check(!QJsonDocument(r.json).toJson().contains("UNRELATED"), "Evidence from a sibling entered this receipt");
    auto secondary = read;
    secondary.call.arguments["root"] = "EditorTests";
    const auto secondaryResult = TaskReceipt::Build(task, "child", "turn", "completed", "proof.", {}, {secondary}, {}, 2048);
    const auto evidencePath = secondaryResult.json["evidence"].toArray().first().toObject()["path"].toString();
    check(evidencePath == "EditorTests/proof.txt" && ProjectToolPresentation::action(secondary.call).contains(evidencePath)
          && !ProjectToolPresentation::action(read.call).contains("EditorTests"),
          "The child receipt and desktop activity must identify the selected directory");
    const auto missing = TaskReceipt::Build(task, "child", "turn", "completed", "I checked it.", {}, {foreign}, {}, 1024);
    check(missing.status == "failed", "A read with no child evidence was accepted");

    auto inspect = read;
    inspect.call.name = "rea_inspect";
    inspect.call.callId = "inspect-call";
    inspect.summary = "INDEX_ONLY";
    for (const auto view : {"catalog","inventory","inspect_analysis_settings"}) {
        inspect.call.arguments = {{"view",view}};
        const auto index = TaskReceipt::Build(task,"child","turn","completed","checked",{}, {inspect},{},1024);
        check(index.status=="failed" && index.json["evidence"].toArray().isEmpty() && !index.text.contains("INDEX_ONLY"),
              "A REA index query counted as project file evidence");
        const auto mixed = TaskReceipt::Build(task,"child","turn","completed","checked",{}, {read,inspect},{},1024);
        check(mixed.status=="completed" && mixed.json["evidence"].toArray().size()==1 && mixed.text.contains(read.summary),
              "A REA index query displaced actual project file evidence");
    }
    inspect.call.arguments = {{"path","old/Calculator.dll"}};
    inspect.summary = "sample file details";
    const auto overview = TaskReceipt::Build(task,"child","turn","completed","checked",{}, {inspect},{},1024);
    check(overview.status=="completed" && overview.json["evidence"].toArray().first().toObject()["view"]=="overview",
          "The default REA file view was lost");
    for (const QString view : {"compare","compare_artifacts","compare_managed_members"}) {
        inspect.call.arguments = {{"path","old/Calculator.dll"}};
        inspect.call.arguments["view"] = view;
        const auto incomplete = TaskReceipt::Build(task,"child","turn","completed","checked",{}, {inspect},{},1024);
        check(incomplete.status=="failed" && incomplete.json["evidence"].toArray().isEmpty(),
              "A REA comparison without a second file counted as read evidence");
        inspect.call.arguments["other"] = "new/Calculator.dll";
        inspect.call.arguments["query"] = "PRIVATE_FILTER";
        const auto compared = TaskReceipt::Build(task,"child","turn","completed","checked",{}, {inspect},{},1024);
        const auto comparison = compared.json["evidence"].toArray().first().toObject();
        check(compared.status=="completed" && comparison["view"]==view && comparison["path"]=="old/Calculator.dll" &&
              comparison["other"]=="new/Calculator.dll" && compared.text.contains("old/Calculator.dll") &&
              compared.text.contains("new/Calculator.dll") && compared.text.contains(ReaViews::label(view)) &&
              !QJsonDocument(compared.json).toJson().contains("PRIVATE_FILTER"),
              "A REA comparison lost its view, direction or second file, or exposed the filter");
        inspect.call.arguments["other"] = QString("long/").repeated(25)+"Calculator.dll";
        const auto bounded = TaskReceipt::Build(task,"child","turn","completed","checked",{}, {inspect},{},1024);
        const auto cut = bounded.json["evidence"].toArray().first().toObject();
        check(cut["truncated"].toBool() && cut["other"].toString().size()==120 &&
              QJsonDocument(bounded.json).toJson(QJsonDocument::Compact).size()<=1024,
              "The comparison target bypassed the receipt path or byte limit");
    }

    task.spec.kind = "test";
    ProjectToolRecord managed;
    managed.call = {"session","child","turn","managed","root","run_project_command",
                    {{"cwd","src"},{"command","go test ."}}};
    managed.status = "completed";
    managed.summary = "exit_code=0\nPASS";
    const auto checked = TaskReceipt::Build(task,"child","turn","completed","done",{}, {managed},{},1024);
    check(checked.status == "completed" && checked.json["evidence"].toArray().size()==1,
          "Managed command was not recognized as test evidence");
    const auto result = checked.json["evidence"].toArray().first().toObject();
    check(result["command"]=="go test ." && result["exit_code"].toInt(-1)==0 && result["excerpt"]=="PASS",
          "Managed test lost the actual exit status or output");
    managed.status = "failed";
    managed.summary = "exit_code=21\nexit_code=0\nPASS";
    const auto bad = TaskReceipt::Build(task,"child","turn","completed","OK",{}, {managed},{},1024);
    check(bad.status=="failed" && bad.json["evidence"].toArray().first().toObject()["exit_code"].toInt()==21,
          "Failed managed command was incorrectly accepted");
    ProjectCommandRecord command;
    command.sessionId = "session";
    command.threadId = "child";
    command.turnId = "turn";
    command.callId = "command-call";
    command.requestId = "approval";
    command.command = {"ctest", "-R", "proof"};
    command.native = true;
    auto review = command;
    review.kind = "autoReview";
    review.status = "approved";
    const auto onlyReview = TaskReceipt::Build(task,"child","turn","completed","it ran",{}, {},{review},1024);
    check(onlyReview.status == "failed" && onlyReview.json["evidence"].toArray().isEmpty(),
          "An automatic approval was counted as command execution");
    command.status = "failed";
    command.exitCode = 42;
    command.output = QStringLiteral("错误：目标缺失\n") + QStringLiteral("🪴\n\"出错\"").repeated(300);
    const auto failure = TaskReceipt::Build(task, "child", "turn", "completed", QStringLiteral("通过").repeated(1000), {},
                                            {}, {command}, 1024);
    const auto row = failure.json["evidence"].toArray().first().toObject();
    check(failure.status == "failed" && row["tool"] == "commandExecution" && row["status"] == "failed" && row["exit_code"].toInt() == 42
          && row["approval_id"] == "approval", "An assistant claim overrode the actual command failure");
    const auto excerpt = row["excerpt"].toString();
    check(excerpt.startsWith(QStringLiteral("错误：目标缺失")) && command.output.startsWith(excerpt)
          && !excerpt.back().isHighSurrogate() && row["truncated"].toBool() && failure.json["answer_truncated"].toBool(),
          "Missing command output or incorrect UTF-8 truncation");
    check(QJsonDocument(failure.json).toJson(QJsonDocument::Compact).size() <= 1024, "Receipt exceeds serialized byte limit");
    const auto args = QStringLiteral("ctest --test-dir checks -R proof --output-on-failure");
    const auto full = QStringLiteral("\"C:/Program Files/WindowsApps/") + QStringLiteral("runtime/").repeated(23)
                    + QStringLiteral("pwsh.exe\" -Command ") + args;
    command.command = {full};
    const auto longCommand = TaskReceipt::Build(task,"child","turn","failed",{}, {}, {},{command},1024);
    const auto commandRow = longCommand.json["evidence"].toArray().first().toObject();
    const auto preview = commandRow["command"].toString();
    check(commandRow["command_truncated"].toBool() && preview.startsWith(full.left(20)) && preview.endsWith(args)
          && preview.size() <= 160 && longCommand.text.contains(args), "Long shell path hid the actual command or arguments");
}
}
int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    try { checkReceipts(); }
    catch (const std::exception& error) { std::fprintf(stderr, "%s\n", error.what()); return 1; }
    return 0;
}
