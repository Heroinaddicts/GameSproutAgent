#include "../Modules/Shared/TaskIntent.h"
#include "../Modules/Shared/OutputIntent.h"

#include <QTemporaryDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <cstdio>

// Keep assertions active in Release builds used by the desktop test runner.
int main(int argc, char** argv) {
    // The offline replay passes only original user requests by pipe. Do not
    // echo their contents or write an input fixture to disk.
    if (argc == 2 && QByteArray(argv[1]) == "--document-intent") {
        QFile input;
        if (!input.open(stdin, QIODevice::ReadOnly)) return 2;
        const auto data = QJsonDocument::fromJson(input.readAll()).object();
        const auto messages = data["messages"].toArray();
        if (messages.isEmpty()) return 2;
        const auto original = messages.first().toString();
        for (qsizetype i = 1; i < messages.size(); ++i)
            if (!TaskIntent::continuation(messages[i].toString())) return 3;
        const auto output = QDir::fromNativeSeparators(data["directory"].toString());
        const auto plan = OutputIntent::resolve(original, QDir::currentPath(), output);
        if (!plan.error.isEmpty() || !plan.guarded || QDir::cleanPath(plan.directory) != QDir::cleanPath(output) ||
            (!plan.fileName.isEmpty() && plan.fileName != data["filename"].toString())) return 4;
        if (!OutputIntent::requiresParts(original,plan.fileName)) return 5;
        std::puts(OutputIntent::pathOnlyReply(original) ? "path" : "model");
        return 0;
    }
    using namespace TaskIntent;
    int failures = 0;
    auto expect = [&](const QString& input, const QString& actual, const QString& expected) {
        if (actual == expected) return;
        std::fprintf(stderr, "Task intent for '%s': expected %s, got %s\n",
                     input.toUtf8().constData(), expected.toUtf8().constData(), actual.toUtf8().constData());
        ++failures;
    };
    const struct { QString input, mode; } cases[] = {
        {"", "standard"},
        {"你好，介绍一下这个项目。", "standard"},
        {"这个项目如何实现线程切换？", "standard"},
        {"Explain how to fix a failed build.", "standard"},
        {"Address, prefix, an investigator and the implementation.", "standard"},
        {"修改 README.md 并整理安装说明", "standard"},
        {"帮我写一篇介绍 Go 编译器的文章", "standard"},
        {"Update the documentation for the CMake build.", "standard"},
        {"修改 rule.py 中的占位实现，附上快照。", "standard"},
        {"把接口版本更新为 v2，版本文件 contract.txt 只保留新版本号。", "standard"},
        {"请实际编译当前 Rust 项目。如果编译失败，请报告诊断。", "standard"},
        {"运行已有测试并报告结果。", "standard"},
        {"Only run the existing tests, no code changes.", "standard"},
        {"分析项目并生成报告", "standard"},
        {"分析项目并导出报告", "standard"},
        {"分析代码并保存成文档", "standard"},
        {"分析项目，将结果保存为一份分析报告。", "standard"},
        {"分析项目并将分析结果保存到文件", "standard"},
        {"Analyze and export a report.", "standard"},
        {"Review the project and save the findings as a document.", "standard"},
        {"分析项目并报告一下", "explore"},
        {"分析代码，输出结论", "explore"},
        {"分析项目的导出报告功能", "explore"},
        {"分析项目，不要保存报告", "explore"},
        {"Analyze and report your findings in chat.", "explore"},
        {"Explain how to analyze and export a report.", "explore"},
        {"只读分析项目并导出报告", "explore"},
        {"分析代码并保存成文档，不要修改文件", "explore"},
        {"分析代码并保存成文档，不要写文件", "explore"},
        {"Analyze and export a report without editing files.", "explore"},
        {"Analyze and export a report. No file changes.", "explore"},
        {"用 REA 分析 bin/app.exe 并导出报告", "explore"},
        {"分析编译失败并导出报告", "debug"},
        {"分析和修复崩溃并保存成文档", "debug"},
        {"分析代码并新增模块，然后导出报告", "change"},
        {"Debug the app and export a report.", "debug"},
        {"按规格分析并实现功能，然后导出报告", "spec"},
        {"全量分析当前项目", "explore"},
        {"梳理当前项目的调用链和现有实现", "explore"},
        {"Inspect the project and trace the request.", "explore"},
        {"只分析如何修复崩溃，不要修改文件。", "explore"},
        {"先分析编译失败的原因", "explore"},
        {"先分析为什么崩溃，然后修复", "debug"},
        {"先排查再修复 Service 编译失败，不要修改其他文件", "debug"},
        {"帮我开发 Service/parcel.go", "change"},
        {"这轮别动手，分析下如何实现新接口", "explore"},
        {"请调查导致单测失败的原因，不做任何修改。", "explore"},
        {"Investigate the crash without changing any code", "explore"},
        {"READ-ONLY review of the proposed fix.", "explore"},
        {"请用 REA 查看本项目 bin/My App.exe 的概览。", "explore"},
        {"用 REA 看这个程序集的 IL，按方法名找 Calculate", "explore"},
        {"Use REA to list CIL methods in this managed assembly", "explore"},
        {"请用 REA 查看 Demo.dll 的 IL 方法 0x06000001", "explore"},
        {"给 AgentApp 的 REA 分析增加 IL 视图", "change"},
        {"用REA列出“输出 目录/Crash Fix.dll”的导入表", "explore"},
        {"通过 REA 在 build/debug/foo.bin 里查找字符串 fix 和 crash。", "explore"},
        {"用 REA 读取本项目可执行文件的导出符号", "explore"},
        {"用 REA 看开发版/Crash Fix.exe 的导入表", "explore"},
        {"请用REA查 bin/My App.dll 里的字符串 crash", "explore"},
        {"请调用 rea_inspect 对当前项目中的文件做只读静态分析，查看概览（path=\"bin/Fix Crash\"，view=\"overview\"）。请概括结果，不运行目标文件。", "explore"},
        {"Use REA to show the imports of \"out/Release Build/fix crash.exe\".", "explore"},
        {"List exports in bin\\Crash Fix.dll with ReA.", "explore"},
        {"Using REA, find the string 'fix' in the project binary.", "explore"},
        {"Use REA to view the strings in \"build/add fix/crash.so\".", "explore"},
        {"给 AgentApp 接入 REA", "change"},
        {"实现 REA 工具，列出 DLL 导出表", "change"},
        {"Implement a tool using REA to list binary imports.", "change"},
        {"Use REA to inspect the binary and then fix the crash.", "debug"},
        {"修复崩溃，先用 REA 查看 bin/app.exe 的导入表。", "debug"},
        {"Fix the crash by using REA to inspect the executable.", "debug"},
        {"REA 是什么？", "standard"},
        {"用 REA 对比 bin/Old.dll 与 bin/New.dll 的公开 API", "explore"},
        {"请用 REA 查询官方工具目录，只列出可调用的工具（view=inventory，query=available:）。", "explore"},
        {"请用 REA 官方工具“文件概览”（rea_inspect，view=inspect_artifact）分析当前项目中的文件“debug/app.bin”。仅做只读静态分析，概括结果，不运行文件。", "explore"},
        {"请调用 rea_inspect 查看可用视图", "explore"},
        {"Use REA to list the catalog.", "explore"},
        {"用 REA 列出项目下 sample.zip 的文件", "explore"},
        {"REA 可以查看 DLL 的导入表吗？", "standard"},
        {"REA 能分析 crash.exe 吗？", "standard"},
        {"Can I use REA to inspect an ELF binary?", "standard"},
        {"How do I use REA to inspect a binary?", "standard"},
        {"请问如何用 REA 分析程序的导入表？", "standard"},
        {"Use AREA to list imports for sample.dll.", "standard"},
        {"Show the REA sales overview.", "standard"},
        {"查看 REA.dll 的版本号", "standard"},
        {"请实现查询接口并构建验证", "change"},
        {"修改代码并报告构建是否通过", "change"},
        {"编辑 lookup.go，修改公开方法，并运行 go test", "change"},
        {"新增菜单项，并编译 CMake 项目", "change"},
        {"Implement a new cache API and run the tests.", "change"},
        {"Update src/main.cpp and build with CMake.", "change"},
        {"排查构建失败", "debug"},
        {"重现失败并复测。", "debug"},
        {"请修复 Capacity 的编译错误，构建 Go 包。", "debug"},
        {"Debug the failing tests and rerun them", "debug"},
        {"Reproduce and fix a crash.", "debug"},
        {"Fix the failed build and explain why it broke.", "debug"},
        {"按规格实现空查询保护并逐项验收", "spec"},
        {"请实现以下两项需求，1.增加搜索 2.增加筛选", "spec"},
        {"先写提案和设计，再实施改动。", "spec"},
        {"Implement multiple features and verify each.", "spec"},
        {"Propose a design and implement it.", "spec"},
    };
    for (const auto& example : cases) expect(example.input, classify(example.input), example.mode);

    const struct { QString input; bool next; } followUps[] = {
        {"开始", true}, {"继续", true}, {" 请继续。 ", true}, {"接着做", true},
        {"KEEP GOING!", true}, {"Please continue.", true},
        {"刚出错了，你继续", true}, {"出错了你继续", true}, {"刚才失败了，请继续", true},
        {"刚刚又报错了！！  麻烦你接着做吧。", true}, {"你刚才中断了，\n请继续。", true},
        {"没写完，接着写", true}, {"还没有写完，你继续写完吧", true}, {"又被截断了，继续写", true},
        {"重试", true}, {"请重试一次", true}, {"失败了，再试一下", true}, {"你继续", true},
        {"It failed, please continue.", true}, {"You got cut off. Keep going!", true},
        {"The previous attempt failed. Please retry.", true}, {"It didn't finish, continue writing.", true},
        {"Something went wrong. Try again.", true}, {"Retry", true}, {"Resume, please.", true},
        {"", false}, {"继续修复上次的编译错误", false}, {"不要继续", false},
        {"Continue with a different task", false}, {"discontinue", false},
        {"刚出错了", false}, {"没写完", false}, {"刚出错了，别继续", false},
        {"刚才失败了，请不要重试", false}, {"请继续？", false}, {"这次只读，继续", false},
        {"刚出错了，你继续分析原因", false}, {"刚出错了，你继续，但不要写文件", false},
        {"刚才失败了，请继续。另写一份报告。", false}, {"没写完，接着写另一个任务", false},
        {"失败了，继续输出到 Other/report.md", false}, {"刚出错了，你继续\nD:/New/result.html", false},
        {"“刚出错了，你继续”", false}, {"新任务：重试", false}, {"重试.md", false},
        {"It failed. Do not retry.", false}, {"It failed, please retry with a new path.", false},
        {"Failed. Retry.\nWrite another file.", false}, {"Retry?", false}, {"error.retry", false},
        {"Please continue read-only.", false}, {"Retry in D:/Reports", false},
        {"It failed. Continue but don't save anything.", false},
    };
    for (const auto& example : followUps)
        expect(example.input, continuation(example.input) ? "yes" : "no", example.next ? "yes" : "no");

    const struct { QString user, title, acceptance, mode; } assignments[] = {
        {{}, "提供现有资源查询接口示例", "附上现有接口声明示例供 Editor 参考", "standard"},
        {{}, "共享现有资源句柄声明", "附上资源句柄声明示例供 Editor 参考。", "standard"},
        {{}, "排查构建失败", "重现失败并复测。", "debug"},
        {"只读调研崩溃原因", "修复崩溃", "复测", "explore"},
        {"全量分析当前项目", "新增功能", "构建通过", "explore"},
        {"分析项目并导出报告", "分析代码并保存成文档", "交付分析结果", "standard"},
        {"分析项目并导出报告", "分析项目", "导出报告", "standard"},
        {"Analyze and export a report.", "Analyze the project", "Export a report.", "standard"},
        {"不要改文件，分析项目", "分析项目并导出报告", "交付分析结果", "explore"},
        {"分析项目并报告一下", "导出报告", "生成文档", "explore"},
        {"Do not edit files", "Implement the change", "Build", "explore"},
        {"用 REA 查看 bin/fix crash.exe 的字符串", "修复崩溃", "更新代码并通过构建", "explore"},
        {"List imports of 'build/My App.dll' using REA.", "Implement a fix", "Run the tests", "explore"},
        {{}, "用 REA 查看 Samples/crash.bin 的导入表", "列出结果", "explore"},
        {"修复崩溃", "使用 REA 查看 bin/My App.exe", "列出包含 fix 的字符串", "explore"},
        {"给 AgentApp 接入 REA", "实现 REA 工具", "支持查看 DLL 的导出表", "change"},
        {"修复编译错误", "主模块", "交付结果", "debug"},
        {"按规格实现搜索", "实现搜索框", "构建通过", "spec"},
        {"实现搜索并测试", "独立验证", "运行已有测试并报告退出码", "standard"},
        {"修复解析错误", "Run existing tests", "Verify the fix", "standard"},
        {"实现查询接口", "编写单元测试", "运行测试", "change"},
        {"实现查询接口", "调研调用方", "列出依赖", "explore"},
        {{}, "Core", "实现新的查询接口并构建", "change"},
        {{}, "Core", "Details", "standard"},
    };
    for (const auto& example : assignments)
        expect(example.title, assignment(example.user, example.title, example.acceptance), example.mode);

    QTemporaryDir temp;
    if (!temp.isValid()) return 1;
    const auto project = temp.filePath("project");
    const auto configured = temp.filePath("Default Output");
    auto output = [&](const QString& text, bool guarded, const QString& directory, const QString& name = {}) {
        const auto plan = OutputIntent::resolve(text, project, configured);
        expect(text, plan.error, {});
        expect(text, plan.guarded ? "guarded" : "ordinary", guarded ? "guarded" : "ordinary");
        expect(text, plan.directory, directory);
        expect(text, plan.fileName, name);
        if (guarded && OutputIntent::allowsProjectCommand(text)) expect(text, "project command", "restricted");
    };
    auto parts = [&](const QString& text, const QString& name, bool required) {
        const auto plan = OutputIntent::resolve(text, project, configured);
        expect(text, plan.guarded && OutputIntent::requiresParts(text, name) ? "parts" : "default",
               required ? "parts" : "default");
    };
    parts("我要你出完整的策划案，用html格式，方便我能看懂你逆向出来成果，你可以把我当作一个策划", {}, true);
    parts("生成一份完整的策划书，输出为 HTML 格式", {}, true);
    parts("请生成详细的报告", "报告.md", true);
    for (const auto& text : {QStringLiteral("写一份 HTML 策划案。收到成功路径后只回复路径，勿在聊天中粘贴正文。"),
                             QStringLiteral("写一份完整报告，完成后仅返回文件路径。")})
        if (!OutputIntent::pathOnlyReply(text)) expect(text, "model", "path");
    for (const auto& text : {QStringLiteral("不要只回复路径"), QStringLiteral("回复路径并解释主要结论"),
                             QStringLiteral("只回复路径。然后继续验证"),QStringLiteral("文档中包含‘只回复路径’")})
        if (OutputIntent::pathOnlyReply(text)) expect(text, "path", "model");
    parts("Write a full HTML report", {}, true);
    parts("请生成简短的 HTML 报告", {}, false);
    parts("请用命令生成完整的 HTML 报告", {}, false);
    parts("请生成完整的策划案，保存成 PDF", {}, false);
    parts("请生成完整的策划案", "成果.docx", false);
    parts("请生成完整的策划案，只在聊天里显示", {}, false);
    output("请用命令把项目文件列表导出为 清单.txt。", true, configured, "清单.txt");
    output("请把报告保存到 Common/报告.md。", true, project + "/Common", "报告.md");
    output("请导出摘要。", true, configured);
    output("请用命令行导出项目文件清单", true, configured);
    output("导出接口文档", true, configured);
    output("导出表格", true, configured);
    output("我要你出完整的策划案，用html格式，方便我能看懂你整理出来成果，你可以把我当作一个策划", true, configured);
    output("请给我一份 HTML 策划案，保存到 Common/玩法.html", true, project + "/Common", "玩法.html");
    output("生成一份完整的策划书，输出为 HTML 格式", true, configured);
    output("请生成一份名为“季度 计划.html”的策划案", true, configured, "季度 计划.html");
    output("准备一份策划案，文件名为 Plan.htm", true, configured, "Plan.htm");
    output("Write a design document in HTML", true, configured);
    output("帮我写一份策划案，只在聊天里回答，不要写文件", false, configured);
    output("不要出完整的策划案，只解释 HTML 格式", false, configured);
    output("看一下已有的策划案，修复 src/index.html 的布局", false, configured);
    output("如何生成 HTML 策划案？", false, configured);
    output("用 HTML 格式回答", false, configured);
    output("不要给我写策划案，先看看情况", false, configured);
    output("帮我看看已有的策划案", false, configured);
    output("出错了，帮我看看策划案", false, configured);
    output("请解释这份策划案", false, configured);
    output("创建 index.html", false, configured);
    output("提取并列出策划案的标题", false, configured);
    output("把接口列表导出到 Common/", true, project + "/Common");
    output("导出接口文档到 Common/接口文档.md", true, project + "/Common", "接口文档.md");
    output("导出表格为 数据.xlsx", true, configured, "数据.xlsx");
    output("请用命令行导出项目文件清单到 Common/功能清单.csv", true, project + "/Common", "功能清单.csv");
    output("导出项目清单", true, configured);
    for (const auto& text : {
             "分析项目并生成一份报告", "制作项目文档", "请帮我写一份周报", "用命令行导出图片",
             "保存结果", "分析代码并保存成文档", "导出为 CSV", "请导出日志到默认输出目录",
             "导出为中文分析报告", "保存为一份项目文档", "导出为CSV格式", "输出到用户指定的输出目录",
             "请将数据导出为一份季度统计表", "Export as a Chinese analysis report",
             "请导出一份报告，输入文件名为 Original/data.csv", "制作文档，模板：保存到 Other/path.md",
             "请导出数据，不要把结果保存到 Other/old.csv", "导出文件，不要放到 tmp/report.csv",
             "Generate a report.", "Create a document", "Export the images via the command line",
             "Save the results", "Analyze and export a report.", "Save as a PDF",
             "读取 Common/input.txt，导出报告", "Export data from \"input/source.csv\"",
             "导出报告，示例：保存到 wrong/example.md", "请导出数据，不要保存到 other/old.csv"})
        output(text, true, configured);
    output("将分析结果保存为“项目  报告.md”", true, configured, "项目  报告.md");
    output("请导出到“中文 目录/本次 结果.csv”", true, project + "/中文 目录", "本次 结果.csv");
    output("保存结果至 ./Records/", true, project + "/Records");
    output("导出报告到 ./project.md", true, project, "project.md");
    output("将结果写入 " + temp.filePath("交付/报告.md"), true, temp.filePath("交付"), "报告.md");
#ifdef Q_OS_WIN
    output("将结果写入 D:/交付/报告.md", true, "D:/交付", "报告.md");
#endif
    output("导出图片到 assets/render", true, project + "/assets/render");
    output("请生成报告，文件名为 final.md，输出目录为 Common", true, project + "/Common", "final.md");
    output("导出结果，输出路径：Common/数据.csv", true, project + "/Common", "数据.csv");
    output("请生成一份名为“年度 总结.pdf”的报告", true, configured, "年度 总结.pdf");
    output("请在“中文 目录”下创建报告", true, project + "/中文 目录");
    output("Generate report.csv", true, configured, "report.csv");
    output("输出到 Common/table.csv", true, project + "/Common", "table.csv");
    output("生成报告，保存到“" + temp.filePath("Other Folder/季度 报告.pdf") + "”。",
           true, temp.filePath("Other Folder"), "季度 报告.pdf");
    output("Export the report to 'My Reports/Q1.json'.", true, project + "/My Reports", "Q1.json");
    output("Save the results as \"Final Report.docx\"", true, configured, "Final Report.docx");
    output("Use the CLI to export data --input in.csv --output=dist/result.csv", true, project + "/dist", "result.csv");
    output("export --output \"My Folder/Final.csv\" --input in.csv --format csv", true, project + "/My Folder", "Final.csv");
    output("tool --input inputs/in.csv -o result.csv --verbose", true, configured, "result.csv");
    output("export --output-dir Reports --output-file latest.csv --type csv", true, project + "/Reports", "latest.csv");
    output("python list_files.py -o \"File List.csv\"", true, configured, "File List.csv");
    output("dir > Inventory.txt", true, configured, "Inventory.txt");
    for (const auto& text : {
             "", "分析项目，报告一下", "只在聊天里输出结论", "如何导出报告到 Test/a.pdf？",
             "讨论导出功能的设计", "修改业务代码，增加导出报告功能", "修复保存文档失败的问题",
             "分析导出表", "讨论导出功能", "查看 DLL 的导出项", "分析现有的导出接口", "实现导出表格功能",
             "编译项目并输出错误", "用 REA 查看 bin/test.dll 的导出表", "请不要导出报告",
             "请把当前项目编译成 Windows Release 可执行文件，再运行生成的 exe，告诉我它实际输出的完整一行和可执行文件在哪里。",
             "读取输入文件 Input/data.csv", "示例：导出报告到 Other/report.txt",
             "Read ./save/report.md", "Read docs/export.md", "修改业务代码并构建测试",
             "模板：将结果写入 Common/报告.md", "转述：请导出报告到 tmp/summary.md",
             "Analyze the export feature", "Implement an export button", "How do I export a report?",
             "Do not save the results to other/report.txt", "Compile main.cpp -o bin/app.exe",
             "Review the input file 'save to elsewhere/report.md'", "Explain the example: save to output.txt"})
        output(text, false, configured);
    for (const auto& text : {
             "请导出到 ../other/file.txt", "保存到 .git/config", "导出报告到 other/.env",
             "导出到 https://example.invalid/report.md", "导出到 \\\\host\\share\\file.csv",
             "导出到 C:relative.txt", "导出到 ~/reports", "保存到 $HOME/reports",
             "导出到 A/x.md 或 B/x.md", "导出到 A/a.txt，保存到 B/b.txt", "保存到“未闭合.txt",
             "导出报告到指定目录", "导出报告到", "Save the report to a.md or b.md", "Export --output=../a.txt",
             "export --input in.csv -o a.csv --output b.csv", "export --output --format csv"}) {
        const auto plan = OutputIntent::resolve(text, project, configured);
        if (!plan.guarded || plan.error.isEmpty() || !plan.directory.isEmpty() || !plan.fileName.isEmpty())
            expect(text, "unblocked", "blocked");
    }
    for (const auto& text : {"编译当前项目", "请运行已有测试", "执行 ctest", "部署服务", "请提交代码到 Git",
                              "请把当前项目编译成 Windows Release 可执行文件，再运行生成的 exe，告诉我它实际输出的完整一行和可执行文件在哪里。",
                              "请实际编译当前 Rust 项目，源代码保留原样。", "请用终端对 cargo build 发出一次沙箱外构建申请",
                              "请用原生终端执行 git status", "重启系统服务", "Build the project", "Run the tests",
                              "Deploy the app", "git status", "Run this command in the terminal: pwd"})
        if (!OutputIntent::allowsProjectCommand(text)) expect(text, "restricted", "project command");
    for (const auto& text : {"", "你好", "未知任务", "读一下命令行脚本", "分析构建日志", "请不要编译",
                              "输出结果", "用脚本读取文件", "如何运行测试？", "示例：执行命令 git status",
                              "请执行命令导出报告", "编译项目并导出报告", "查看 build/test.py", "README 中的 git status",
                              "Help me understand the build", "Read the script", "Do not run tests", "Explain git status",
                              "build/test.py", "Build logs", "不要执行命令，编译项目", "git status 是什么", "编译目录里有什么",
                              "请查看命令行输出，分析测试结果", "仅做只读分析", "模板：请执行命令 git status"})
        if (OutputIntent::allowsProjectCommand(text)) expect(text, "project command", "restricted");
    return failures == 0 ? 0 : 1;
}
