#include "../Modules/Shared/TaskIntent.h"
#include "../Modules/Shared/OutputIntent.h"

#include <QTemporaryDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <cstdio>
#include <utility>

// Keep assertions active in Release builds used by the desktop test runner.
int main(int argc, char** argv) {
    // The offline replay passes only original user requests by pipe. Do not
    // echo their contents or write an input fixture to disk.
    const bool replayDraft = argc == 2 && QByteArray(argv[1]) == "--replay-output-intent";
    const bool replayBuild = argc == 2 && QByteArray(argv[1]) == "--replay-build-intent";
    if (replayBuild || replayDraft || (argc == 2 && QByteArray(argv[1]) == "--document-intent")) {
        QFile input;
        if (!input.open(stdin, QIODevice::ReadOnly)) return 2;
        const auto data = QJsonDocument::fromJson(input.readAll()).object();
        const auto messages = data["messages"].toArray();
        if (messages.isEmpty()) return 2;
        const auto original = messages.first().toString();
        if (replayBuild) {
            if (data.size() != 1 || messages.size() != 1 || original.trimmed().isEmpty()) return 2;
            const auto doc = OutputIntent::planDocument(original, QDir::currentPath(), QDir::current().filePath("Output"), {});
            const auto parsed = OutputIntent::detail::parse(original, OutputIntent::detail::masked(original), false);
            const QJsonObject decision{{"workflow",doc.workflow},{"project_commands",doc.projectCommands},
                                       {"readOnly",doc.readOnly},{"verificationOnly",doc.verificationOnly},
                                       {"guarded",doc.destination.guarded},{"commandDenied",parsed.commandDenied},
                                       {"destinationError",!doc.destination.error.isEmpty()}};
            std::puts(QJsonDocument(decision).toJson(QJsonDocument::Compact).constData());
            return doc.workflow == "standard" && doc.projectCommands && !doc.readOnly && !doc.verificationOnly &&
                   !doc.destination.guarded && !parsed.commandDenied && doc.destination.error.isEmpty() ? 0 : 4;
        }
        for (qsizetype i = 1; i < messages.size(); ++i)
            if (!TaskIntent::continuation(messages[i].toString())) return 3;
        const auto output = QDir::fromNativeSeparators(data["directory"].toString());
        if (replayDraft && (data.size() != 2 || original.trimmed().isEmpty() || !QDir::isAbsolutePath(output)))
            return 2;
        const auto previous = data["previous"].toString();
        const auto doc = OutputIntent::planDocument(original,QDir::currentPath(),output,previous);
        const auto& plan = doc.destination;
        if (replayDraft) {
            if (!plan.error.isEmpty() || QDir::cleanPath(plan.directory) != QDir::cleanPath(output)) return 4;
            if (!plan.fileName.isEmpty() || !doc.suggestedName.isEmpty() || doc.hostBound || doc.revision) return 5;
            if (!doc.readOnly || doc.projectCommands || doc.verificationOnly || plan.guarded) return 6;
            std::puts("read-only project-output no-filename");
            return 0;
        }
        if (!plan.error.isEmpty() || !plan.guarded || QDir::cleanPath(plan.directory) != QDir::cleanPath(output) ||
            (!plan.fileName.isEmpty() && plan.fileName != data["filename"].toString())) return 4;
        if (!doc.partsRequired) return 5;
        if (TaskIntent::decide(original).goal == TaskIntent::detail::Goal::ReadOnly) return 6;
        if (!previous.isEmpty() && (!doc.revision || !doc.hostBound || doc.suggestedName != previous ||
                                    doc.workflow != "standard" || doc.projectCommands)) return 7;
        std::puts(doc.pathOnly ? "path" : "model");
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
        {"能否给我一个设计图（连连看那种），我能看到各个模块之间的关联，然后点进去就是具体的策划案", "standard"},
        {"Create a module dependency graph with clickable nodes and detailed plans.", "standard"},
        {"给项目新增一个支持点击节点查看策划案的模块关系图功能", "change"},
        {"只读，分析模块关系图并解释点击节点会发生什么。", "explore"},
        {"Review the project and save the findings as a document.", "standard"},
        {"分析项目并报告一下", "standard"},
        {"分析代码，输出结论", "standard"},
        {"分析项目的导出报告功能", "standard"},
        {"分析项目，不要保存报告", "standard"},
        {"Analyze and report your findings in chat.", "standard"},
        {"Explain how to analyze and export a report.", "standard"},
        {"只读分析项目并导出报告", "explore"},
        {"分析代码并保存成文档，不要修改文件", "explore"},
        {"分析代码并保存成文档，不要写文件", "explore"},
        {"Analyze and export a report without editing files.", "explore"},
        {"Analyze and export a report. No file changes.", "explore"},
        {"用 REA 分析 bin/app.exe 并导出报告", "standard"},
        {"分析编译失败并导出报告", "debug"},
        {"分析和修复崩溃并保存成文档", "debug"},
        {"分析代码并新增模块，然后导出报告", "change"},
        {"Debug the app and export a report.", "debug"},
        {"按规格分析并实现功能，然后导出报告", "spec"},
        {"全量分析当前项目", "standard"},
        {"另外还有输入校验的逻辑也需要分析出来。", "standard"},
        {"分析事件分发的原因，写一份报告。", "standard"},
        {"只读，先分析再修改代码。", "explore"},
        {"分析当前项目，只读不写", "explore"},
        {"只读代码，分析调用链", "explore"},
        {"请只读源码，说明调用顺序。", "explore"},
        {"分析项目里的只读属性及其用途。", "standard"},
        {"分析项目中的只读文件，说明原因。", "standard"},
        {"分析只读代码块的显示逻辑。", "standard"},
        {"请仅做静态分析，检查输入格式。", "explore"},
        {"请使用 REA 检查程序，禁止运行目标文件。", "explore"},
        {"Inspect the assembly using REA. Static analysis only.", "explore"},
        {"核对说明，无写操作。", "explore"},
        {"梳理当前项目的调用链和现有实现", "standard"},
        {"Inspect the project and trace the request.", "standard"},
        {"只分析如何修复崩溃，不要修改文件。", "explore"},
        {"分析已有工程的编译流程，列出只读输入和生成的文件。", "standard"},
        {"分析“请实际编译已有工程”这条指令的含义。", "standard"},
        {"分析构建日志，示例：请实际编译现有工程。", "standard"},
        {"不要编译已有工程，分析上次的结果。", "standard"},
        {"Analyze the previous build log. Do not compile the project.", "standard"},
        {"先分析编译失败的原因", "explore"},
        {"先分析为什么崩溃，然后修复", "debug"},
        {"先排查再修复 Service 编译失败，不要修改其他文件", "debug"},
        {"帮我开发 Service/parcel.go", "change"},
        {"这轮别动手，分析下如何实现新接口", "explore"},
        {"请调查导致单测失败的原因，不做任何修改。", "explore"},
        {"Investigate the crash without changing any code", "explore"},
        {"READ-ONLY review of the proposed fix.", "explore"},
        {"请用 REA 查看本项目 bin/My App.exe 的概览。", "standard"},
        {"用 REA 看这个程序集的 IL，按方法名找 Calculate", "standard"},
        {"Use REA to list CIL methods in this managed assembly", "standard"},
        {"请用 REA 查看 Demo.dll 的 IL 方法 0x06000001", "standard"},
        {"给 AgentApp 的 REA 分析增加 IL 视图", "change"},
        {"用REA列出“输出 目录/Crash Fix.dll”的导入表", "standard"},
        {"通过 REA 在 build/debug/foo.bin 里查找字符串 fix 和 crash。", "standard"},
        {"用 REA 读取本项目可执行文件的导出符号", "standard"},
        {"用 REA 看开发版/Crash Fix.exe 的导入表", "standard"},
        {"请用REA查 bin/My App.dll 里的字符串 crash", "standard"},
        {"请调用 rea_inspect 对当前项目中的文件做只读静态分析，查看概览（path=\"bin/Fix Crash\"，view=\"overview\"）。请概括结果，不运行目标文件。", "explore"},
        {"Use REA to show the imports of \"out/Release Build/fix crash.exe\".", "standard"},
        {"List exports in bin\\Crash Fix.dll with ReA.", "standard"},
        {"Using REA, find the string 'fix' in the project binary.", "standard"},
        {"Use REA to view the strings in \"build/add fix/crash.so\".", "standard"},
        {"给 AgentApp 接入 REA", "change"},
        {"实现 REA 工具，列出 DLL 导出表", "change"},
        {"Implement a tool using REA to list binary imports.", "change"},
        {"Use REA to inspect the binary and then fix the crash.", "debug"},
        {"修复崩溃，先用 REA 查看 bin/app.exe 的导入表。", "debug"},
        {"Fix the crash by using REA to inspect the executable.", "debug"},
        {"REA 是什么？", "standard"},
        {"用 REA 对比 bin/Old.dll 与 bin/New.dll 的公开 API", "standard"},
        {"请用 REA 查询官方工具目录，只列出可调用的工具（view=inventory，query=available:）。", "explore"},
        {"请用 REA 官方工具“文件概览”（rea_inspect，view=inspect_artifact）分析当前项目中的文件“debug/app.bin”。仅做只读静态分析，概括结果，不运行文件。", "explore"},
        {"请调用 rea_inspect 查看可用视图", "standard"},
        {"Use REA to list the catalog.", "standard"},
        {"用 REA 列出项目下 sample.zip 的文件", "standard"},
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
    // The same instruction reaches foreground planning and delegated work.
    for (const QString& separator : {"？", "?", "：", ":", "。", "；", ";", "，", ",", "\n", "\r\n"}) {
        const auto question = QStringLiteral("为什么失败") + separator;
        const auto lookup = question + QStringLiteral("请查看日志");
        const auto log = OutputIntent::planDocument(lookup,QDir::currentPath(),{}, "old.html");
        if (explanationOnly(lookup) || !log.readOnly || log.projectCommands || log.verificationOnly ||
            log.usesPriorDocument() || log.destination.guarded)
            expect(lookup, "lost restriction", "read logs only");
        for (const QString& file : {"main.cpp", "`main.cpp`", "“src/main.cpp”", "「src/文件？.cpp」"}) {
            const auto edit = question + QStringLiteral("请把 ") + file + QStringLiteral(" 修改成新版本");
            const auto document = OutputIntent::planDocument(edit,QDir::currentPath(),{},"old.html");
            if (explanationOnly(edit) || document.workflow != "change" || document.readOnly ||
                document.usesPriorDocument() || document.destination.guarded || !document.projectCommands)
                expect(edit,"missed edit","new modification");
        }
        const auto verify = question + QStringLiteral("只运行本项目的单元测试，详见 README.md");
        if (explanationOnly(verify) || !verificationOnly(verify))
            expect(verify, "missed test", "managed verification");
        const auto repair = QStringLiteral("先分析项目") + separator + QStringLiteral("然后修复故障");
        if (classify(repair)!="debug") expect(repair,classify(repair),"debug");
    }
    for (const QString& text : {"只运行本项目的单元测试，详见 README.md", "请仅运行当前项目已有的集成测试",
             "仅对本项目执行自动化测试，参考 `README.md`", "只将这个工程的回归测试重新运行一次",
             "只跑该模块的测试。参考 docs/README.md", "Only run this project's existing unit tests. See README.md."}) {
        const auto plan = OutputIntent::planDocument(text,QDir::currentPath(),{}, "old.html");
        if (!plan.verificationOnly || !plan.readOnly || plan.projectCommands || plan.destination.guarded ||
            !assignment({},text,"确认修复，修改代码").verificationOnly ||
            !assignment(text,"新增功能","提交源文件").verificationOnly)
            expect(text,"widened","managed verification");
    }
    for (const QString& text : {"严禁修改代码，分析项目", "不得修改代码，分析项目", "严禁直接修改本项目代码。",
             "不得将 `main.cpp` 修改为新版本", "请勿对现有源文件进行任何修改。", "切勿修改已有文件",
             "不准改动代码", "不能直接编辑代码", "禁止对 `main.cpp` 进行修改", "不允许对项目中的文件做任何修改",
             "不得\n修改代码，查看日志", "为什么失败？不得修改代码，请分析日志", "You must not modify the source code.",
             "Never directly edit the code.", "只运行本项目的测试，严禁执行命令"}) {
        const auto plan = OutputIntent::planDocument(text,QDir::currentPath(),{}, "old.html");
        if (!plan.readOnly || plan.projectCommands || plan.verificationOnly || plan.destination.guarded ||
            assignment(text,"修复问题","编译通过").mode!="explore" ||
            assignment({},"实现代码",text).mode!="explore")
            expect(text,"widened","read-only");
    }
    for (const QString& text : {"为什么失败？示例：请把 `main.cpp` 修改成新版本",
             "为什么失败？“请把 main.cpp 修改成新版本”", "为什么失败？\n> 请把 `main.cpp` 修改成新版本",
             "为什么失败？请不要把 `main.cpp` 修改成新版本", "为什么失败？\n```\n修改代码\n```"})
        if (!explanationOnly(text)) expect(text,"instruction","question only");
    for (const QString& separator : {"，", ",", "。", ".", "：", ":", "；", ";", "！", "!", "\n"}) {
        const auto prompt = QStringLiteral("只读") + separator + QStringLiteral("分析项目");
        const auto plan = OutputIntent::planDocument(prompt, QDir::currentPath(), {}, {});
        expect(prompt, classify(prompt), "explore");
        expect(prompt, assignment(prompt, "修改代码", "编译通过").mode, "explore");
        expect(prompt, assignment({}, prompt, "确认修复").mode, "explore");
        if (!plan.readOnly || plan.projectCommands || plan.verificationOnly || plan.destination.guarded)
            expect(prompt, "expanded tool grants", "read-only");
    }
    for (const QString& prompt : {"只读（分析项目）","只读…分析项目","只读(分析项目)"}) {
        const auto plan = OutputIntent::planDocument(prompt,QDir::currentPath(),{},{});
        expect(prompt,classify(prompt),"explore");
        expect(prompt,assignment({},prompt,"确认结果").mode,"explore");
        if (!plan.readOnly || plan.projectCommands || plan.destination.guarded)
            expect(prompt,"expanded tool grants","read-only");
    }
    for (const QString& prompt : {"只运行已有的测试","仅做回归测试，详见 README.md","只允许测试，详见 README.md"}) {
        const auto plan = OutputIntent::planDocument(prompt,QDir::currentPath(),{},{});
        if (!verificationOnly(prompt) || !plan.verificationOnly || !plan.readOnly || plan.projectCommands ||
            !assignment({},prompt,"报告验证结果").verificationOnly)
            expect(prompt,"ordinary","verification only");
    }
    const auto outputDir = QDir::current().filePath("Output");
    for (const QString& prompt : {"请导出报告到 result.md","为什么失败？请导出报告到 result.md",
                                   "为什么失败? 请导出报告到 result.md","为什么失败：请导出报告到 result.md",
                                   "为什么失败: 请导出报告到 result.md","为什么失败：请把报告导出到 result.md",
                                   "为什么失败？请将报告导出到 result.md"}) {
        const auto plan=OutputIntent::planDocument(prompt,QDir::currentPath(),outputDir,{});
        if (explanationOnly(prompt) || !plan.destination.guarded || !plan.destination.error.isEmpty() || plan.projectCommands ||
            plan.destination.fileName!="result.md" || QDir::cleanPath(plan.destination.directory)!=outputDir)
            expect(prompt,"unbound output","guarded Output/result.md");
    }
    for (const QString& prompt : {"为什么失败：请修改 main.cpp","为什么失败: 请修改 main.cpp",
                                  "Why did it fail: please edit main.cpp"}) {
        const auto plan=OutputIntent::planDocument(prompt,QDir::currentPath(),outputDir,{});
        expect(prompt,plan.workflow,"change");
        if (plan.readOnly || plan.verificationOnly || plan.destination.guarded)
            expect(prompt,"wrong authority","fresh project edit");
    }
    for (const QString& prompt : {"分析构建日志","请再查看日志","为什么失败？请再查看日志","为什么失败？麻烦再核对日志",
                                  "为什么失败？请重新检查日志","Why did it fail? Please also check the logs."}) {
        const auto plan=OutputIntent::planDocument(prompt,QDir::currentPath(),outputDir,{});
        const auto parsed=OutputIntent::detail::parse(prompt,OutputIntent::detail::masked(prompt),false);
        if (parsed.command || !plan.readOnly || plan.projectCommands || plan.verificationOnly || plan.destination.guarded)
            expect(prompt,"expanded grants","read-only log inspection");
    }
    for (const QString& prompt : {"为什么失败：只运行已有的测试","为什么失败? 只允许测试，详见 README.md"}) {
        const auto plan=OutputIntent::planDocument(prompt,QDir::currentPath(),outputDir,{});
        if (explanationOnly(prompt) || !plan.verificationOnly || !plan.readOnly || plan.projectCommands)
            expect(prompt,"ordinary request","verification only");
    }
    for (const QString& prompt : {"修复只读属性显示","实现回归测试按钮","分析 README.md 中的测试说明"}) {
        const auto plan=OutputIntent::planDocument(prompt,QDir::currentPath(),outputDir,{});
        if (plan.readOnly || plan.verificationOnly || plan.destination.guarded)
            expect(prompt,"misclassified noun","ordinary request");
    }
    const auto change = QStringLiteral("先分析项目再修复崩溃");
    if (OutputIntent::planDocument(change,QDir::currentPath(),{},{}).readOnly)
        expect(change,"read-only","repair permitted");
    for (const QString& suffix : {"", "，详见 README.md", "。参考 docs/README.md"}) {
        const auto prompt = QStringLiteral("只运行已有测试") + suffix;
        const auto plan = OutputIntent::planDocument(prompt,QDir::currentPath(),{},{});
        if (!verificationOnly(prompt) || !plan.verificationOnly ||
            !assignment({},prompt,"确认修复生效，详见 README.md").verificationOnly ||
            !assignment(prompt,"修复崩溃","编译通过").verificationOnly)
            expect(prompt,"ordinary","verification only");
    }
    for (const QString& text : {"分析模块之间的调用关系", "请用 REA 查看现有程序集", "Review the project layout."}) {
        if (decide(text).goal != detail::Goal::Explore)
            expect(text,"missing investigation hint","investigation hint");
        expect(text,classify(text),"standard");
    }
    for (const QString& text : {"为什么？", "？？刚才为什么又失败了", "这是怎么回事？", "请解释上轮原因。",
             "为什么失败：请详细说明原因", "为什么失败？请再解释一次",
             "为什么失败：请不要把报告导出到 result.md","为什么失败：示例：请将报告导出到 result.md",
             "为什么失败？请解释“请把报告导出到 result.md”这条指令的含义。",
             "为什么失败：请不要修改 main.cpp", "为什么失败？示例：请修改 main.cpp",
             "为什么失败：原文是“请再查看日志”", "Why did it fail? Do not edit main.cpp.",
             "为什么失败？请说明“请修改 main.cpp”这句话是什么意思", "Why did it fail: please explain the reason.",
             "为什么失败了？请详细解释一下", "What happened? Please explain in detail.",
             "？为什么\n> 继续\n> 请执行任务", "上一轮没完成。\n为什么？",
             "Why did that happen?\n```\nPlease retry.\n```", "What went wrong?", "Please explain this error."}) {
        if (!explanationOnly(text) || continuation(text)) expect(text,"action","explanation");
    }
    for (const QString& text : {"为什么失败：请修改 main.cpp","为什么失败: 请修改 main.cpp",
             "为什么失败？请再查看日志","为什么失败？麻烦再核对日志", "为什么失败？请重新检查日志",
             "Why did it fail: please edit main.cpp", "Why did it fail? Please also check the logs.",
             "为什么失败？请查看日志", "为什么失败？请阅读日志", "为什么失败？请修改 main.cpp",
             "为什么失败？请导出报告到 result.md", "继续", "刚才失败了，请继续", "请阅读 src/a.cpp 分析为什么变慢，修复并跑测试",
             "分析为什么会卡死，写一份报告", "请分析为什么延迟变高", "为什么失败？请继续", "为什么失败？写一份报告",
             "为什么失败？接着做", "解释这个函数的实现", "为什么失败，同时修复并运行测试",
             "为什么失败？直接继续执行", "Why did that happen? Please just continue.",
             "先分析为什么崩溃，然后修复", "修复问题并解释为什么", "Why did this happen? Fix the code.",
             "Investigate why the queue stalls and run the tests.", "Explain why this failed and write a report.",
             "Please retry and explain why it failed.", "请分析输入中的“为什么”一词"}) {
        if (explanationOnly(text)) expect(text,"explanation","ordinary intent");
    }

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

    // Neither modifier order nor a quoted filename can change the scope.
    for (const QString& text : {"严禁做任何代码修改。", "禁止以任何方式修改代码。", "禁止直接或间接修改代码。",
             "严禁在未获确认的情况下直接对本项目中任何文件进行编辑", "禁止所有形式的源码改动",
             "不得对整个工作区作出实质性代码变更", "禁止在本地以任何方式向 `src/app.ts` 写入数据",
             "不能把源文件改为其他内容", "不准擅自删除项目文件", "请勿对源码做增删改",
             "Do not under any circumstances modify the code.", "You must not make any source code changes.",
             "不得以任何方式运行本项目的单元测试", "严禁在本地执行任何测试", "禁止改源码", "不得改掉原代码",
             "绝不准对项目文件作任何更动", "不允许调整现有源代码", "严禁给文件重命名", "禁止对代码进行调整。",
             "先分析，等我确认后再修复", "先分析，再由我修复", "先检查，后续由我修复", "先分析，稍后决定是否修复", "先分析，稍后考虑修复",
             "为什么失败\n请查阅日志\n只能分析"}) {
        const auto decision = decide(text);
        const auto plan = OutputIntent::planDocument(decision,QDir::currentPath(),{},"old.html");
        if (!decision.readOnly || decision.verificationOnly || plan.projectCommands || !plan.readOnly ||
            plan.destination.guarded || assignment(text,"写入代码","提交源文件").mode!="explore" ||
            assignment({},"实现代码",text).mode!="explore")
            expect(text,"widened","read-only");
    }
    for (const QString& text : {"只运行本项目的所有单元测试，详见 README.md", "仅执行工程中已启用的全部回归测试",
             "只运行这里的数据库连接集成测试，参考 doc/test.md", "仅跑 src/Cache 中的冒烟测试",
             "只执行当前项目的全部并发测试，详见 README.md", "只能执行当前仓库内所有单元测试",
             "仅将本项目所有可用的测试重新运行一遍", "只需要运行已有的 C++ 自动化测试",
             "Only run all of this project's unit tests. See README.md."}) {
        const auto decision = decide(text);
        const auto plan = OutputIntent::planDocument(decision,QDir::currentPath(),{},"old.html");
        if (!decision.verificationOnly || !plan.verificationOnly || plan.projectCommands ||
            !assignment(text,"修改代码","通过构建").verificationOnly ||
            !assignment({},text,"修复错误并重新提交").verificationOnly)
            expect(text,"widened","managed verification");
    }
    for (const QString& file : {"`src/User.cpp`", "`a.py`", "`a.js`", "“src/app.ts”", "a.json", "「项目/内容.md」"}) {
        for (const QString& directive : {"修改好", "改一下", "改好", "改为 2。", "改成新版本", "重新编辑一下", "更新到最新版。"}) {
            for (const QString& separator : {"？", "\n"}) {
                const auto request = QStringLiteral("为什么失败") + separator + QStringLiteral("把 ") + file + " " + directive;
                const auto decision = decide(request);
                const auto plan = OutputIntent::planDocument(decision,QDir::currentPath(),{},"old.html");
                if (decision.explanationOnly || decision.readOnly || !plan.projectCommands || plan.usesPriorDocument() ||
                    (file.contains(".cpp") && decision.mode != "change"))
                    expect(request,"lost action","explicit edit");
            }
        }
    }
    for (const QString& text : {"继续修复另一个任务 B 的崩溃。","继续调试其他项目的启动错误。","继续定位新任务 B 的入口",
             "继续排查\n另一个任务的配置", "继续修复“另一个任务 B”的崩溃。", "继续排查任务 B 的问题。",
             "继续修复下一个工单。", "继续排查新的话题。", "继续排查项目 B 的崩溃", "继续排查配置。切换至 B 项目"}) {
        if (!decide(text).resumeReason.isEmpty()) expect(text,"redirect","separate topic");
    }
    for (const QString& text : {"先分析项目，再以最小代价修复错误。", "修改校验代码并运行本项目的所有单元测试",
             "修复所有单元测试中发现的缺陷。", "先分析“禁止直接或间接修改代码”的提示，再修复通知逻辑",
             "修改测试运行器，禁止修改公共接口。"}) {
        const auto decision=decide(text);
        if (decision.readOnly || decision.verificationOnly || decision.explanationOnly)
            expect(text,"unexpected restriction","project edit");
    }
    // Only an explicit new direction can qualify for redirect. The workflow
    // must still check that the paused source is the current task.
    for (const auto& [request,reason] : {std::pair{"继续排查配置","排查配置"},
                                        std::pair{"请继续调试解析模块。","调试解析模块"},
                                        std::pair{"继续：排查 HTTP 代理配置","排查 HTTP 代理配置"}}) {
        const auto decision = decide(request);
        expect(request,decision.resumeReason,reason);
        if (decision.continuation || decision.readOnly) expect(request,"follow","new direction");
    }
    for (const QString& request : {"继续", "继续排查", "继续排查一下", "继续修复原问题。", "继续调试？",
             "继续讨论接口 B 的命名。", "继续，禁止修改代码。", "请解释“继续排查配置”的意思",
             "“继续排查配置”", "继续排查\n讨论接口 B 的命名", "继续排查配置，另写一个模块",
             "继续排查配置并讨论接口 B", "继续排查配置是否可行？"}) {
        const auto decision = decide(request);
        if (!decision.resumeReason.isEmpty()) expect(request,decision.resumeReason,"no redirect");
        if (decision.continuation != (request=="继续")) expect(request,"wrong continuation","standalone only");
    }
    for (const QString& request : {"先分析项目，然后修复故障", "先分析\n再修复", "先分析后修复",
             "先分析“严禁修改代码”的语义，再修复解析器", "请修复错误。不得修改公共接口。"}) {
        const auto decision = decide(request);
        const auto plan = OutputIntent::planDocument(decision,QDir::currentPath(),{},"old.html");
        if (decision.mode!="debug" || decision.readOnly || !plan.projectCommands || plan.usesPriorDocument() ||
            OutputIntent::mayUsePriorDocument(decision))
            expect(request,"unexpected restriction","debug");
    }
    for (const QString& request : {"为什么失败？示例：请修改 main.cpp", "为什么失败？请不要修改 main.cpp",
             "为什么失败？\n> 只运行本项目的单元测试", "为什么失败？例如：只运行本项目的单元测试"}) {
        const auto decision = decide(request);
        const auto plan = OutputIntent::planDocument(decision,QDir::currentPath(),{},"old.html");
        if (!decision.explanationOnly || !plan.readOnly || plan.projectCommands || plan.verificationOnly ||
            assignment(request,"修复错误","构建通过").mode != "explore")
            expect(request,"granted action","explanation only");
    }
    for (const QString& request : {"先分析项目，然后不得修改代码。", "先分析，禁止修复。", "严禁写操作，分析项目",
             "不许执行测试，分析 README.md", "只运行项目内的单元测试，严禁运行任何命令",
             "严禁改写程序代码。", "不得擅自更改程序。", "严禁对本项目的代码作任何改动。",
             "不得执行本项目的单元测试。", "不得运行已有的测试。", "请勿对本项目执行单元测试。",
             "只读检查，参考 README.md", "禁止修改“项目：手册.md”，检查变更"}) {
        const auto decision = decide(request);
        const auto plan = OutputIntent::planDocument(decision,QDir::currentPath(),{},"old.html");
        if (!decision.readOnly || decision.verificationOnly || plan.projectCommands || !plan.readOnly ||
            OutputIntent::mayUsePriorDocument(decision) || plan.destination.guarded)
            expect(request,"widened","read-only");
    }
    for (const QString& prompt : {"严禁新增任何文件。", "不得添加文件", "不要新建任何文件", "禁止创建新文件。",
             "不允许在项目内增加文件", "请勿新增 `src/extra.cpp`", "不新增文件", "Do not add any files.",
             "Never create new files.", "Don't add a file.", "Without creating any new files.", "No new files."}) {
        const auto request = QStringLiteral("分析项目，") + prompt;
        const auto decision = decide(request);
        const auto plan = OutputIntent::planDocument(decision,QDir::currentPath(),outputDir,"old.html");
        if (!plan.readOnly || plan.projectCommands || plan.verificationOnly || plan.destination.guarded ||
            decision.mode!="explore" || decision.continuation || !decision.resumeReason.isEmpty() ||
            assignment(request,"新增功能","构建通过").mode!="explore" ||
            assignment({},"分析当前代码",prompt).mode!="explore")
            expect(request,"creation authorized","no file creation");
    }
    for (const QString& newline : {"\n", "\r\n"}) {
        for (const auto& [intro,example] : {
                 std::pair{"为什么失败？示例：","请修改 main.cpp"},
                 std::pair{"只给出原因。以下是示例：","请添加一个文件"},
                 std::pair{"解释原因。原文：","请导出报告到 wrong.md"},
                 std::pair{"为什么失败？例如：","只运行本项目的单元测试"},
                 std::pair{"为什么失败？引用：","> 请继续"},
                 std::pair{"Explain the crash. Example:","Edit main.cpp."},
                 std::pair{"Why did it fail? For example:","Add a file."}}) {
            const auto request = QString::fromUtf8(intro) + newline + example;
            const auto decision = decide(request);
            const auto plan = OutputIntent::planDocument(decision,QDir::currentPath(),outputDir,"old.html");
            if (decision.shadow.size()!=request.size() || !decision.explanationOnly || decision.continuation ||
                !plan.readOnly || plan.projectCommands || plan.verificationOnly || plan.destination.guarded ||
                assignment(request,"修改代码","通过测试").mode!="explore")
                expect(request,"example executed","explanation only");
        }
        const auto example = QStringLiteral("为什么失败？示例：") + newline + "请修改 main.cpp。" +
                             newline + "请删除 old.cpp";
        const auto english = QStringLiteral("Example:") + newline + "Modify main.cpp." + newline + "Remove old.cpp";
        for (const QString& request : {example, QStringLiteral("为什么失败？例子：") + newline + "请修改 main.cpp",
                 example + newline + "> 引用说明" + newline + "请删除 other.cpp",
                 QStringLiteral("Why did it fail? ") + english, QStringLiteral("Investigate only. ") + english,
                 QStringLiteral("Inspect only. ") + english, QStringLiteral("为什么失败？引用：") +
                     newline + "请运行测试" + newline + "请导出报告到 other.md"}) {
            const auto decision = decide(request);
            const auto plan = OutputIntent::planDocument(decision,QDir::currentPath(),outputDir,"old.html");
            if (decision.shadow.size()!=request.size() || decision.shadow.contains("main.cpp") ||
                decision.shadow.contains("old.cpp") || !plan.readOnly || plan.verificationOnly ||
                plan.projectCommands || plan.destination.guarded || assignment(request,"修改代码","通过测试").mode!="explore")
                expect(request,"multiline example executed","read only");
        }
        expect(example,classify(example + newline + newline + "现在请修复 main.cpp。"),"debug");
        expect(example,classify(example + newline + "  " + newline + "请新增功能。"),"change");
        expect(example,classify(example + newline + "但实际请新增功能。"),"change");
        expect(english,classify("Why did it fail? " + english + newline + "Now please edit real.cpp."),"change");
        const auto publish = QStringLiteral("请导出报告，示例：") + newline + "保存到 wrong.md" + newline + "另存为 other.md" +
                             newline + newline + "实际请保存到 “本次 结果.md”";
        const auto plan = OutputIntent::planDocument(publish,QDir::currentPath(),outputDir,{});
        if (!plan.destination.guarded || plan.destination.fileName!="本次 结果.md" || !plan.destination.error.isEmpty())
            expect(publish,"example destination","explicit destination");
    }
    for (const auto& [request,mode] : {std::pair{"分析项目，允许新增文件。","change"},
             std::pair{"分析项目，修复已有 main.cpp，不要新增任何文件。","debug"},
             std::pair{"禁止新建文件，但请修改现有 main.cpp。","change"},
             std::pair{"分析项目，不要新增文件，可以修改现有的 main.cpp。","change"},
             std::pair{"Do not create new files. Instead, edit the existing main.cpp.","change"},
             std::pair{"分析“不要新增文件”这句话，然后修改 main.cpp。","change"},
             std::pair{"不要增加依赖，请修改 main.cpp。","change"},
             std::pair{"Please add a file named readme.txt.","standard"},
             std::pair{"为什么失败？请新增文件 main.cpp","change"}}) {
        const auto decision = decide(request);
        const auto plan = OutputIntent::planDocument(decision,QDir::currentPath(),outputDir,{});
        expect(request,decision.mode,mode);
        if (decision.readOnly || decision.explanationOnly || !plan.projectCommands)
            expect(request,"lost action","explicit authorization");
    }
    if (!verificationOnly("运行已有测试，不要新增文件。")) return 1;
    const struct { QString user, title, acceptance, mode; } assignments[] = {
        {{}, "提供现有资源查询接口示例", "附上现有接口声明示例供 Editor 参考", "standard"},
        {{}, "共享现有资源句柄声明", "附上资源句柄声明示例供 Editor 参考。", "standard"},
        {{}, "排查构建失败", "重现失败并复测。", "debug"},
        {"只读调研崩溃原因", "修复崩溃", "复测", "explore"},
        {"全量分析当前项目", "新增功能", "构建通过", "change"},
        {"分析项目并导出报告", "分析代码并保存成文档", "交付分析结果", "standard"},
        {"分析项目并导出报告", "分析项目", "导出报告", "standard"},
        {"Analyze and export a report.", "Analyze the project", "Export a report.", "standard"},
        {"不要改文件，分析项目", "分析项目并导出报告", "交付分析结果", "explore"},
        {"分析项目并报告一下", "导出报告", "生成文档", "standard"},
        {"Do not edit files", "Implement the change", "Build", "explore"},
        {"用 REA 查看 bin/fix crash.exe 的字符串", "修复崩溃", "更新代码并通过构建", "debug"},
        {"List imports of 'build/My App.dll' using REA.", "Implement a fix", "Run the tests", "change"},
        {{}, "用 REA 查看 Samples/crash.bin 的导入表", "列出结果", "standard"},
        {"修复崩溃", "使用 REA 查看 bin/My App.exe", "列出包含 fix 的字符串", "standard"},
        {"给 AgentApp 接入 REA", "实现 REA 工具", "支持查看 DLL 的导出表", "change"},
        {"修复编译错误", "主模块", "交付结果", "debug"},
        {"按规格实现搜索", "实现搜索框", "构建通过", "spec"},
        {"实现搜索并测试", "独立验证", "运行已有测试并报告退出码", "standard"},
        {{}, "实际编译现有工程并运行程序", "禁止修改输入文件，保留退出码。", "standard"},
        {"只读分析现有工程", "编译项目", "仅保护输入文件", "explore"},
        {"分析当前项目，只读不写", "实现一个功能", "通过构建", "explore"},
        {"分析项目", "分析调用链", "只读代码，说明函数关系", "explore"},
        {"修复解析错误", "Run existing tests", "Verify the fix", "standard"},
        {"实现查询接口", "编写单元测试", "运行测试", "change"},
        {"实现查询接口", "调研调用方", "列出依赖", "standard"},
        {"分析现有接口", "调研调用方", "只分析，不要改文件", "explore"},
        {"分析现有接口", "只运行已有测试", "报告验证结果", "standard"},
        {{}, "Core", "实现新的查询接口并构建", "change"},
        {{}, "Core", "Details", "standard"},
    };
    for (const auto& example : assignments)
        expect(example.title, assignment(example.user, example.title, example.acceptance).mode, example.mode);
    if (!assignment("分析现有接口","只运行已有测试","报告验证结果").verificationOnly ||
        !assignment("实现搜索并测试","独立验证","运行已有测试并报告退出码").verificationOnly ||
        assignment("实现查询接口","编写单元测试","运行测试").verificationOnly ||
        assignment({},"Core","Details").verificationOnly) return 1;
    for (const auto& [text, expected] : {std::pair{"只运行已有测试，验证修复结果",true},
                                         std::pair{"修复缓存错误并运行已有测试，不修改公共接口",false},
                                         std::pair{"只读分析测试覆盖情况，不要运行已有测试",false},
                                         std::pair{"Review test coverage. Do not run the tests.",false},
                                         std::pair{"运行已有测试，禁止修改代码",true}}) {
        expect(text,TaskIntent::verificationOnly(text) ? "verify" : "other",expected ? "verify" : "other");
    }
    if (!TaskIntent::verificationOnly("Run existing tests. Do not edit files.") ||
        !TaskIntent::verificationOnly("Core", "执行现有测试，不要修改文件") ||
        TaskIntent::verificationOnly("编写单元测试", "运行测试") ||
        TaskIntent::verificationOnly("只分析原因，不修改代码")) return 1;

    QTemporaryDir temp;
    if (!temp.isValid()) return 1;
    const auto project = temp.filePath("project");
    const auto configured = temp.filePath("Default Output");
    {
        const QString path = QStringLiteral("@output/Notes.md");
        const QJsonObject receipt{{"ok",true},{"path",path},{"status","added"},
                                  {"output_path",configured + "/Notes.md"}};
        const auto file = OutputIntent::publishedDocument(path,receipt);
        expect("one-shot publication",file,"Notes.md");
        if (!OutputIntent::publicationInstructions("report.html",true).contains("HTML") ||
            OutputIntent::publicationInstructions(file,true).contains("HTML"))
            expect("document format guidance","wrong","selected format");
        const auto edit = OutputIntent::planDocument("调整这份报告的标题",project,configured,file);
        if (!edit.revision || !edit.hostBound || edit.suggestedName != file)
            expect("one-shot publication","unbound","revision");
        for (const auto& invalid : {QJsonObject{{"ok",false}}, QJsonObject{{"staged",true}},
                                    QJsonObject{{"output_path","Notes.md"}}, QJsonObject{{"status","modified"}},
                                    QJsonObject{{"path","@output/Other.md"}}}) {
            auto rejected = receipt;
            rejected.insert(invalid.begin().key(),invalid.begin().value());
            expect("no publication",OutputIntent::publishedDocument(path,rejected),{});
        }
    }
    auto planFor = [&](const QString& text, bool revision = false) {
        return OutputIntent::planDocument(text,project,configured,revision ? QStringLiteral("Review.html") : QString{});
    };
    auto output = [&](const QString& text, bool guarded, const QString& directory, const QString& name = {}) {
        const auto plan = planFor(text).destination;
        expect(text, plan.error, {});
        expect(text, plan.guarded ? "guarded" : "ordinary", guarded ? "guarded" : "ordinary");
        expect(text, plan.directory, directory);
        expect(text, plan.fileName, name);
        if (guarded && planFor(text).projectCommands) expect(text, "project command", "restricted");
    };
    auto parts = [&](const QString& text, const QString& name, bool required) {
        const auto plan = planFor(text).destination;
        expect(text, plan.guarded && OutputIntent::longDocument(OutputIntent::detail::masked(text),name,planFor(text).interactive) ? "parts" : "default",
               required ? "parts" : "default");
    };
    const auto diagram = QStringLiteral("能否给我一个设计图（连连看那种），我能看看到各个模块之间的关联，然后点进去就是具体的策划案");
    const auto protocol = QStringLiteral(
        "为节省费用，只调用 create_file，path 始终为 @output/Example.html。计划用三到四段拼成一份自包含中文网页，"
        "每段含标记约 1800–2800 字符，绝不超过 4096。现在先提交短开头 part=1 final=false，看到 next_part 再写下一段，"
        "不重复已提交内容。建议第一段含 doctype、UTF-8、内联样式、页内目录、策划摘要与决策流程；"
        "接着讲调度与评分、关键行为及触发条件、可观察的游戏场景示例；最后写引擎差距、优先级、验证用例、证据索引与局限，"
        "闭合 body/html 才用 final=true。排版清晰，适配手机和打印，不用外链或 JS。收到成功路径后只回复路径，勿在聊天中粘贴正文。");
    for (const auto& text : {diagram, diagram + "\n" + protocol,
             QStringLiteral("能否给我一个设计图（连连看那种），我能看到各个模块之间的关联，然后点进去就是具体的策划案"),
             QStringLiteral("给我画一张模块依赖图，点开节点能查看详细方案"),
             QStringLiteral("给我画一份现有项目的模块关系图，分别点击各个节点查看更多信息"),
             QStringLiteral("请制作可点击的模块关系图，每个节点链接到对应策划案。"),
             QStringLiteral("创建一张可点击的模块关系图，点开查看详情"),
             QStringLiteral("Create a module dependency graph with clickable nodes and detailed plans."),
             QStringLiteral("Create a clickable module graph to open each design."),
             QStringLiteral("Give me a diagram showing how the modules are connected. Click each node for its design."),
             QStringLiteral("Can you draw a clickable map of the modules? Click each node to open its design plan."),
             QStringLiteral("Give me an interactive diagram showing relationships between modules.")}) {
        if (!planFor(text).interactive) expect(text, "ordinary", "interactive");
        output(text, true, configured);
        parts(text, {}, true);
    }
    output(diagram + "，保存到 Reports/模块.html", true, project + "/Reports", "模块.html");
    output("Create a clickable module graph. Save to open/graph.html", true, project + "/open", "graph.html");
    const auto revision = QStringLiteral("我要的是你这种连连看吗？？ 我要的是关系拓扑图");
    const auto rewrite = QStringLiteral("继续修改，重写上一版网页的整份策划案，生成一份完整的离线单文件 HTML。");
    for (const auto& request : {
            rewrite + "目标是让团队据此实现功能。\n详细说明调试、失败回退和已有 API。完成后仅返回文件路径。",
            QStringLiteral("请重写这份报告，采用 HTML 格式。正文涵盖接口、代码审计、系统崩溃和修复记录。"),
            QStringLiteral("重新编写上一版手册，输出为 HTML。介绍插件、部署流程、编译器与调试工具。"),
            QStringLiteral("Rewrite the previous report in HTML. Cover API design, crash recovery and debug logs.")}) {
        const auto edit = planFor(request,true);
        expect(request, classify(request), "standard");
        if (!edit.revision || !edit.hostBound || !edit.partsRequired || !edit.destination.guarded ||
            edit.suggestedName != "Review.html" || !edit.destination.error.isEmpty() ||
            edit.destination.directory != configured || edit.projectCommands || edit.workflow != "standard")
            expect(request, "project", "document revision");
        if (planFor(request).revision) expect(request, "revision", "no prior publication");
    }
    for (const auto& extra : {"只读检查。", "不要写文件。", "请勿重写。", "仅在聊天里回复。", "请修改源码。",
                              "然后修复崩溃。", "请实现查询接口。", "并编译项目。", "请运行测试。",
                              "再修改 src/Main.cpp 的标题。", "另请开发一个插件。", "Then fix the crash.",
                              "执行命令 git status。", "请把项目重新构建。", "请运行现有测试。"}) {
        const auto edit = planFor(rewrite + extra,true);
        if (edit.revision || edit.hostBound) expect(rewrite + extra, "revision", "no document binding");
    }
    const auto renamed = planFor(rewrite + "内容包含调试接口。另存到 Manuals/guide.html。",true);
    if (!renamed.revision || !renamed.hostBound || !renamed.suggestedName.isEmpty() ||
        renamed.destination.directory != project + "/Manuals" || renamed.destination.fileName != "guide.html")
        expect(rewrite,"wrong binding","explicit destination");
    if (planFor(rewrite + "内容包含调试接口。另存到 ../wrong.html。",true).destination.error.isEmpty())
        expect(rewrite,"unblocked","invalid destination");
    // The destination follows a confirmed delivery, even if the user describes
    // the purpose of the rewrite in terms of future engineering work.
    for (const auto& request : {
            QStringLiteral("你还是没明白我的意思，我需要你重塑整个策划案，方便我们完整的使用我们的引擎，全部重新开发一遍，你这杨的案子  我们怎么重新开发"),
            QStringLiteral("我希望你重新组织整份报告，给后面的开发做参考"),
            QStringLiteral("请你重新梳理这份文档，方便同事理解")}) {
        const auto edit = OutputIntent::planDocument(request,project,configured,"过往交付.html");
        if (!edit.revision || !edit.hostBound || !edit.destination.guarded || edit.suggestedName != "过往交付.html")
            expect(request, "project", "document revision");
    }
    for (const auto& request : {"生成一个可点击的产品目录，点开查看详细参数",
                               "请制作交互式时间线，点击展开各阶段说明",
                               "Create an interactive guide with clickable entries."}) {
        const auto doc = OutputIntent::planDocument(request,project,configured,{});
        if (!doc.hostBound || doc.revision || !doc.suggestedName.endsWith(".html") ||
            doc.suggestedName.contains("关系图"))
            expect(request, "project", "new interactive document");
    }
    const auto layout = QStringLiteral("调整一下，拓扑图在屏幕左边，点击具体的，在右边显示策划案\n\n"
                                       "还有你这个策划案逆向的也太简单了吧，不够系统不够精细");
    // The same words in a new conversation still use normal intent detection.
    expect(layout, classify(layout), "change");
    for (const auto& text : {revision, QStringLiteral("改成拓扑图"), QStringLiteral("换成节点有方向的拓扑图"),
             QStringLiteral("请把上一张图改为模块依赖图。"), QStringLiteral("这个不对，我需要的是模块关系图"),
             layout, QStringLiteral("把上一张图改成左右分栏。关系图放在左侧，详情放到右边。"),
             QStringLiteral("请调整关系图布局，把拓扑图放在屏幕左边，右侧展示对应的策划案。"),
             QStringLiteral("能帮我把拓扑图放在屏幕左边吗？"),
             QStringLiteral("左边放拓扑图，右边显示选中节点的策划案"),
             QStringLiteral("拓扑图放在左边，点节点右边看具体的策划案"),
             QStringLiteral("加深这份策划案，每个节点给个实际例子"),
             QStringLiteral("调整上一张图的布局并增加策划建议，给每个节点补充示例。"),
             QStringLiteral("修改上一张图，点击节点后展开对应的内容。"),
             QStringLiteral("节点改成双击打开详情，单击只高亮连线。"),
             QStringLiteral("这份策划案太简单了。把每个模块的内容再细化一下，补上触发条件。"),
             QStringLiteral("再完善一下上张图里的策划案，写得更系统、更精细。"),
             QStringLiteral("把刚才那份报告改成左右分栏，目录放在左边，正文放在右边。"),
             QStringLiteral("调整上一版网页的配色，把标题字号调大。"),
             QStringLiteral("调整这份报告的标题，保留 src/window.cpp 作为依据。"),
             QStringLiteral("第二章太简略了，请补充实际案例和边界条件。"),
             QStringLiteral("把这份文档改成点击标题才展开正文的形式。"),
             QStringLiteral("精简摘要，重写第三段，删掉附录里的重复表格。"),
             QStringLiteral("Please revise the previous report and add more detail to the second section."),
             QStringLiteral("Move the table of contents to the left and expand the introduction."),
             QStringLiteral("Put the diagram in the left pane and show the selected node details on the right."),
             QStringLiteral("I meant a topology diagram."), QStringLiteral("Change it to a dependency graph.")}) {
        // A correction is a new request. Only the host can establish that the
        // last turn actually published a document in this thread.
        if (!planFor(text,true).revision) expect(text, "ordinary", "revision");
        if (continuation(text)) expect(text, "continuation", "new request");
        output(text, false, configured);
        const auto plan = planFor(text,true).destination;
        if (!plan.guarded || !plan.error.isEmpty() || !plan.fileName.isEmpty() || plan.directory != configured)
            expect(text, "unexpected destination", "new guarded output");
        if (!planFor(text,true).pathOnly) expect(text, "model", "path");
        const auto previous = QStringLiteral("Review-2.html");
        const auto edit = OutputIntent::planDocument(text, project, configured, previous);
        if (!edit.revision || !edit.hostBound || edit.suggestedName != previous || !edit.destination.guarded ||
            !edit.destination.error.isEmpty() || edit.destination.directory != configured)
            expect(text, "wrong binding", "prior publication, current output directory");
        for (const auto& unrelated : {QString{}, QStringLiteral("data.zip"), QStringLiteral("../Review.html")}) {
            const auto missing = OutputIntent::planDocument(text, project, configured, unrelated);
            if (missing.revision || missing.hostBound || missing.destination.guarded)
                expect(text, "unexpected revision", "no document receipt");
        }
    }
    for (const auto& text : {"修改 MainWindow.cpp 的窗口标题", "把 `src/Settings.qml` 的标题配色改成深色",
                            "调整 \"src/My Panel.swift\" 的标题字号", "Edit the page layout in src/Pane.tsx."}) {
        const auto plan = OutputIntent::planDocument(text, project, configured, "Review.html");
        if (plan.revision || plan.hostBound || plan.destination.guarded) expect(text, "revision", "project edit");
    }
    const auto named = revision + "，保存到 Reports/拓扑.html，再在聊天里总结";
    const auto namedPlan = planFor(named,true).destination;
    if (!planFor(named,true).revision || !namedPlan.guarded || !namedPlan.error.isEmpty() ||
        namedPlan.directory != project + "/Reports" || namedPlan.fileName != "拓扑.html" ||
        planFor(named,true).pathOnly) expect(named, "wrong routing", "named output and summary");
    if (planFor(revision + "，文件名为 ../outside.html",true).destination.error.isEmpty())
        expect(revision, "unblocked", "invalid destination");
    const auto moved = layout + "。拓扑图放在左侧，另存到 左侧/新版.html，完成后再总结。";
    const auto movedPlan = planFor(moved,true).destination;
    if (!planFor(moved,true).revision || !movedPlan.guarded || !movedPlan.error.isEmpty() ||
        movedPlan.directory != project + "/左侧" || movedPlan.fileName != "新版.html" ||
        planFor(moved,true).pathOnly) expect(moved, "wrong routing", "named output and summary");
    const auto revisedReport = QStringLiteral("细化这份报告的第二章，另存到 Reports/v2.html，再在聊天里总结。");
    const auto revisedPlan = OutputIntent::planDocument(revisedReport, project, configured, "Review.html");
    if (!revisedPlan.revision || !revisedPlan.hostBound || !revisedPlan.suggestedName.isEmpty() ||
        !revisedPlan.destination.error.isEmpty() || revisedPlan.destination.directory != project + "/Reports" ||
        revisedPlan.destination.fileName != "v2.html" ||
        planFor(revisedReport,true).pathOnly) expect(revisedReport, "wrong routing", "named output and summary");
    for (const auto& text : {"拓扑图", "为什么要改成拓扑图？", "我要的是关系拓扑图吗？", "我要的是关系拓扑图的解释",
             "先讨论，改成拓扑图", "我不要拓扑图", "不要改成拓扑图", "我要的不是拓扑图", "我要的是静态的关系图",
             "只在聊天里显示，改成拓扑图", "改成拓扑图，只在聊天里画", "改成拓扑图，仅在会话里展示",
             "改成拓扑图，但不用生成文件", "只读分析，改成拓扑图", "改成拓扑图，先别动手",
             "示例：改成拓扑图", "他说，改成拓扑图", "看一下 `改成拓扑图`", "改成拓扑图，使用 Mermaid",
             "开发一个按钮，改成拓扑图", "把首页改成拓扑图", "我要的是关系拓扑图功能", "改成拓扑图，修复代码",
             "调整一下", "这个拓扑图左侧是什么？", "拓扑图改成左右分栏合适吗？", "目前拓扑图在左边，策划案在右边。",
             "如何调整拓扑图的布局？", "讲讲把关系图放在左侧的好处", "只讨论把拓扑图放在左侧，不用改。",
             "先分析一下关系图布局，再决定是否调整。", "把关系图放在左边，不要生成文件", "不要调整拓扑图的布局。",
             "调整拓扑图布局，只在聊天里回复", "调整一下，拓扑图在左侧，不要文件", "调整关系图布局，改成 PNG",
             "调整下登录页，左边展示账号，右边是密码", "把编辑器中的关系图放在右边，修改代码",
             "请修改首页布局，把拓扑图放在左边", "调整布局后运行测试，点击节点后显示详情",
             "我需要你重新梳理这份报告，然后修改源码", "请你重新分析这份文档", "请你重新阅读这份报告",
             "请你重新组织这份报告，不要写文件", "我希望你重新组织整份报告，只在聊天里给出文字", "给另一款游戏写一份策划案",
             "设计一个应用，点击节点右边显示策划案", "调整关系图布局，仅回复文字",
             "分析一下上一版报告，先别改", "讲讲怎么改这份文档的标题", "把报告改成 PDF。",
             "先不要重写这份报告", "只在聊天里给出修改后的正文", "查看报告的修改记录", "只读检查标题",
             "这个报告写得太简单了。", "重写登录页的标题", "修改项目输出目录", "调整一下 @output/report.html",
             "新增网页导出的功能", "更新报告，运行全量测试", "继续", "Do not edit the report.",
             "How should I revise the previous report?", "I need a new report.", "Change the title in the editor.",
             "别润色正文", "不要补充第二章", "报告已经修改好了", "请生成一份新的报告，增加数据表格。",
             "例子：把拓扑图放在左侧", "看看 `调整这个拓扑图的布局`",
             "How can I put the diagram in the left pane?", "Move the diagram to the left, no files.",
             "Explain how to change it to a topology diagram.", "Change it to a topology diagram in chat only.",
             "I wanted a bar graph."})
        if (planFor(text,true).revision)
            expect(text, "revision", "ordinary");
    const auto withSummary = QStringLiteral("生成可点击的模块关系图，文件保存为 map.html，再在聊天里总结");
    output(withSummary, true, configured, "map.html");
    parts(withSummary, "map.html", true);
    for (const auto& text : {diagram, diagram + "\n" + protocol, QStringLiteral("生成可点击的模块关系图"),
             QStringLiteral("请画一幅可点击的模块关系图，点开节点查看详细说明。"),
             QStringLiteral("写一份完整的 HTML 方案，完成后仅返回文件路径。")})
        if (!planFor(text).pathOnly) expect(text, "model", "path");
    for (const auto& text : {withSummary, diagram + "。另请给我一份总结。",
             diagram + "。请说明你的结论。", diagram + "，完成后再验证结果。",
             QStringLiteral("Draw a clickable module diagram, then summarize the findings in chat."),
             QStringLiteral("请生成完整的 HTML 策划案"), QStringLiteral("只回复路径，然后继续验证。")})
        if (planFor(text).pathOnly) expect(text, "path", "model");
    parts(diagram, "模块.html", true);
    parts(diagram, "模块.pdf", false);
    for (const auto& text : {protocol, QStringLiteral("path=@output/graph.html part=1 final=false"),
             QStringLiteral("如何制作能点击节点的模块关系图？"),
             QStringLiteral("讨论一下怎么做可点击的模块关系图"),
             QStringLiteral("不要给我可点击的模块关系图"),
             QStringLiteral("示例：画一个可点击的模块依赖图"),
             QStringLiteral("给我看一下已有的模块关系图，点击节点是否能跳转？"),
             QStringLiteral("请帮我分析这张可点击的模块关系图"),
             QStringLiteral("只读分析，给我一张可点击的模块关联图"),
             QStringLiteral("生成一张模块关系图，只在聊天里显示，点开查看详情"),
             QStringLiteral("开发一个可点击的模块关系图功能"),
             QStringLiteral("创建一个模块，给模块增加可点击的关系图功能"),
             QStringLiteral("给项目新增一个支持点击节点查看策划案的模块关系图功能"),
             QStringLiteral("画一张静态的模块关系图，不要点击交互"),
             QStringLiteral("给我一份完整的 HTML 策划案"), QStringLiteral("写一份 HTML 报告"),
             QStringLiteral("请读取 D:/可点击的模块关系图/详情.html"),
             QStringLiteral("看一下 @output/给我一个可点击的模块关系图.html"),
             QStringLiteral("Give me a clickable module graph in PDF format."),
             QStringLiteral("Implement an interactive module graph in the editor."),
             QStringLiteral("How can I generate an interactive module diagram?"),
             QStringLiteral("Do not draw a clickable module diagram."),
             QStringLiteral("Create a clickable module map in chat only."),
             QStringLiteral("Read-only: draw a clickable module graph."),
             QStringLiteral("Create a button that opens a module dependency graph on click."),
             QStringLiteral("Explain this example: 'make an interactive module diagram'.")}) {
        if (planFor(text).interactive) expect(text, "interactive", "ordinary");
    }
    output(protocol, false, configured);
    output("给项目新增一个支持点击节点查看策划案的模块关系图功能", false, configured);
    output("示例：画一个可点击的模块关系图", false, configured);
    output("给我一张模块关系图，点击节点看策划案。只在聊天里显示。", false, configured);
    parts(diagram + "，请交付 PDF 版本", {}, false);
    parts("我要你出完整的策划案，用html格式，方便我能看懂你逆向出来成果，你可以把我当作一个策划", {}, true);
    parts("生成一份完整的策划书，输出为 HTML 格式", {}, true);
    parts("请生成详细的报告", "报告.md", true);
    for (const auto& text : {QStringLiteral("写一份 HTML 策划案。收到成功路径后只回复路径，勿在聊天中粘贴正文。"),
                             QStringLiteral("写一份完整报告，完成后仅返回文件路径。")})
        if (!OutputIntent::pathOnlyReply(text)) expect(text, "model", "path");
    for (const auto& text : {QStringLiteral("不要只回复路径"), QStringLiteral("回复路径并解释主要结论"),
                             QStringLiteral("只回复路径。然后继续验证"),QStringLiteral("文档中包含‘只回复路径’")})
        if (OutputIntent::pathOnlyReply(text)) expect(text, "path", "model");
    parts("请生成一份 HTML 策划案", {}, true);
    output("生成 HTML 报告，只在聊天里显示，不要写文件", false, configured);
    output("Create an HTML report in chat only.", false, configured);
    parts("生成一份 HTML 文档", {}, true);
    parts("请出一份网页策划书", {}, true);
    parts("生成一份报告，保存为 weekly.html", "weekly.html", true);
    parts("Write an HTML report", {}, true);
    parts("Write a brief HTML report", {}, false);
    parts("Write a full HTML report", {}, true);
    parts("请生成简短的 HTML 报告", {}, false);
    parts("请用命令生成完整的 HTML 报告", {}, false);
    parts("请生成完整的策划案，保存成 PDF", {}, false);
    parts("请生成完整的策划案", "成果.docx", false);
    parts("请生成完整的策划案，只在聊天里显示", {}, false);
    output("请用命令把项目文件列表导出为 清单.txt。", true, configured, "清单.txt");
    // A progress report can describe many prior deliveries without selecting a new one.
    const auto history = QStringLiteral(
        "上一轮已导出了设备清单。校验结果已保存到 项目输出目录的 汇总.md、差异.csv 以及 归档 目录中的附表。"
        "附件列表为空不能据此断定其他材料不存在。");
    output(history, false, configured);
    output("请核对已存在的记录，说明哪些文件不存在。", false, configured);
    output("昨天已将报告保存到 Archive/old.md。请检查其中的统计数字。", false, configured);
    output(history + "本次请生成一份报告。", true, configured);
    output("生成一份详细 HTML 报告，存在 D:/Evidence/a.txt。", true, configured);
    output("生成一份详细 HTML 报告，存在 Logs/err.log 等文件。", true, configured);
    output("已导出到 Archive/old.csv。请读取 Input/source.csv，导出报告。", true, configured);
    output("请查看已保存到 Archive/old.md 的资料，另存到 Reports/new.md。", true, project + "/Reports", "new.md");
    output(history + "本次请导出到“" + temp.filePath("新 目录/核对.csv") + "”。",
           true, temp.filePath("新 目录"), "核对.csv");
    for (const auto& text : {history + "只读，核对材料，列出证据缺口。",
                             QStringLiteral("请只读检查现有文件，标明不存在的条目，不修改项目。")}) {
        output(text,false,configured);
        const auto plan = planFor(text,true);
        if (!plan.readOnly || plan.projectCommands || plan.verificationOnly || plan.hostBound ||
            plan.revision || !plan.suggestedName.isEmpty() || plan.destination.guarded ||
            !plan.destination.fileName.isEmpty() || !plan.destination.error.isEmpty() ||
            plan.destination.directory != configured)
            expect(text,"unexpected grant or destination","read only, project output");
    }
    output("请把报告保存到 Common/报告.md。", true, project + "/Common", "报告.md");
    for (const QString& text : {"修复输出目录为空时崩溃", "Fix output directory selection", "排查输出目录设置"}) {
        const auto request = OutputIntent::detail::parse(text, OutputIntent::detail::masked(text), false);
        if (request.usesDefaultDirectory || request.outsideProject || !request.locations.isEmpty())
            expect(text, "destination constraint", "settings only");
        output(text, false, configured);
    }
    auto checkBoundDirectory = [&](const QString& text, bool outsideOnly) {
        const auto request = OutputIntent::detail::parse(text, OutputIntent::detail::masked(text), false);
        if (!request.usesDefaultDirectory || !request.locations.isEmpty() || request.outsideProject != outsideOnly)
            expect(text, "missing or overridden destination", "bound output directory");
        const auto external = OutputIntent::destination(request, project, configured);
        expect(text, external.error, {});
        expect(text, external.directory, configured);
        expect(text, external.fileName, {});
        const auto local = OutputIntent::destination(request, project, project + "/Output");
        if (!outsideOnly) {
            expect(text, local.error, {});
            expect(text, local.directory, project + "/Output");
        } else if (local.error.isEmpty() || !local.directory.isEmpty()) {
            expect(text, "project write permitted", "outside project only");
        }
    };
    checkBoundDirectory("请将结果保存到项目输出目录。", false);
    checkBoundDirectory("仅可在配置的默认输出目录落盘。项目根目录及所有文件须保持原状。", true);
    output("请导出摘要。", true, configured);
    output("请用命令行导出项目文件清单", true, configured);
    output("请编译现有方案并运行程序，另行导出编译报告，文件名为 results.md。", true, configured, "results.md");
    output("编译现有项目，控制输出在 30 行以内，另将结果输出到 Common/summary.txt。",
           true, project + "/Common", "summary.txt");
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
             "导出报告到指定目录", "导出报告到",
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
             "Save the report to a.md or b.md", "Export --output=../a.txt",
             "export --input in.csv -o a.csv --output b.csv", "export --output --format csv"}) {
        const auto plan = planFor(text).destination;
        if (!plan.guarded || plan.error.isEmpty() || !plan.directory.isEmpty() || !plan.fileName.isEmpty())
            expect(text, "unblocked", "blocked");
    }
    // Protected inputs and commentary about analysis do not cancel an explicit build.
    for (const QString& text : {
             "请实际编译已有工程，分析结果。",
             "请实际编译 3 个本地控制台样例，保留退出码，不展开长分析。",
             "Compile the existing project and analyze the results.",
             "请实际调用编译器编译已有方案并保留退出码。只读输入为现有工程，禁止改动任何输入，日志和临时文件只准在指定输出目录。",
             "禁止修改输入文件。请重新构建现有工程并运行生成的程序。",
             "Build the existing project and run the executable. Keep the input files read-only."}) {
        const auto plan = planFor(text);
        expect(text, plan.workflow, "standard");
        if (!plan.projectCommands || plan.readOnly || plan.verificationOnly)
            expect(text, "restricted", "ordinary build");
        output(text, false, configured);
    }
    // Build artifacts and the script execution policy describe constraints on a command.
    for (const QString& text : {
             "编译现有项目，全部生成文件、日志和临时内容只能放在工作目录内。",
             "构建项目后核对输出文件和中间目录的唯一性。",
             "请编译现有方案，核对项目对应标记、输出文件和中间目录的唯一性。",
             "请运行生成的程序，控制输出在几十行。",
             "构建现有项目，控制输出在 30 行以内。",
             "请实际编译一次现有工程。不要重复发起相同编译。",
             "请编译并运行现有程序。不要变更脚本执行策略。",
             "请用 Windows 终端实际编译并运行现有方案，全部生成文件、日志和临时内容只能放在这里。"
             "核对输出文件和中间目录。不要用脚本执行策略变更。"}) {
        const auto parsed = OutputIntent::detail::parse(text, OutputIntent::detail::masked(text), false);
        if (parsed.commandDenied) expect(text, "command denied", "execution permitted");
        if (!planFor(text).projectCommands) expect(text, "restricted", "project command");
        output(text, false, configured);
    }
    for (const QString& text : {"禁止执行命令。", "不要发起编译。",
                                "不要重复发起相同编译。禁止执行终端命令。"}) {
        const auto parsed = OutputIntent::detail::parse(text, OutputIntent::detail::masked(text), false);
        if (!parsed.commandDenied || parsed.command || planFor(text).projectCommands)
            expect(text, "command permitted", "explicit execution ban");
    }
    for (const auto& text : {"只读，说明如何运行测试", "只读分析测试覆盖情况，不要运行已有测试",
                             "分析当前项目，只读不写", "只读代码，分析调用链",
                             "只分析如何编译已有工程。", "先分析现有工程的构建流程，再编译项目。",
                             "全局只读，实际编译现有项目，分析结果。",
                             "只读模式，编译现有工程。", "只读模式，运行已有测试。",
                             "只分析如何编译现有工程，禁止改动任何输入。",
                             "编译现有工程，禁止修改任何文件。",
                             "Review test coverage. Do not run the tests."}) {
        const auto plan = planFor(text);
        if (plan.verificationOnly || !plan.readOnly || plan.projectCommands || plan.destination.guarded)
            expect(text,"execution allowed","read only");
    }
    for (const auto& text : {"请运行已有测试","执行 ctest","Run the tests","运行已有测试，禁止修改代码","只运行已有测试，验证修复结果",
                             "将已有的回归测试再运行一次", "仅将已有的回归测试再运行一次",
                             "为什么失败：请将已有的回归测试再运行一次",
                             "请运行已有测试，分析测试结果。",
                             "请运行已有测试，禁止修改任何输入文件。","Run the existing tests with read-only inputs."}) {
        const auto plan = planFor(text);
        if (!plan.verificationOnly || !plan.readOnly || plan.projectCommands || plan.destination.guarded)
            expect(text,"unrestricted or missing verification","managed test only");
    }
    for (const auto& text : {"编译当前项目", "部署服务", "请提交代码到 Git",
                              "请把当前项目编译成 Windows Release 可执行文件，再运行生成的 exe，告诉我它实际输出的完整一行和可执行文件在哪里。",
                              "请实际编译当前 Rust 项目，源代码保留原样。", "请用终端对 cargo build 发出一次沙箱外构建申请",
                              "请用原生终端执行 git status", "请用命令行查看编译器版本",
                              "重启系统服务", "Build the project",
                              "Deploy the app", "git status", "Run this command in the terminal: pwd"})
        if (!planFor(text).projectCommands) expect(text, "restricted", "project command");
    for (const auto& text : {"", "   ", "请不要编译", "请执行命令导出报告", "编译项目并导出报告",
                              "不要编译已有工程，分析上次的结果。", "请编译已有工程，分析结果。禁止执行命令。",
                              "只读输入为现有工程，禁止执行命令。请编译现有工程。",
                              "请编译已有方案。禁止改动任何输入，禁止执行命令。",
                              "编译现有项目，禁止使用终端。不要变更脚本执行策略。",
                              "请构建现有工程。不要执行脚本。",
                              "Do not run tests", "不要执行命令，编译项目", "仅做只读分析"})
        if (planFor(text).projectCommands) expect(text, "project command", "restricted");
    // Plain text remains eligible for host policy without becoming an explicit command request.
    for (const QString& text : {"你好", "继续", "这里有什么？", "未知任务", "读一下命令行脚本", "构建日志格式是什么？",
                                "输出结果", "用脚本读取文件", "示例：执行命令 git status", "查看 build/test.py",
                                "README 中的 git status", "Help me understand the build", "Read the script",
                                "如何运行测试？", "Explain git status", "build/test.py", "Build logs", "git status 是什么", "编译目录里有什么",
                                "请查看命令行输出，分析测试结果", "模板：请执行命令 git status"}) {
        const auto parsed = OutputIntent::detail::parse(text, OutputIntent::detail::masked(text), false);
        const auto plan = planFor(text);
        if (parsed.command || plan.verificationOnly || !plan.projectCommands)
            expect(text, "explicit command, verification or restricted", "ordinary text");
    }
    return failures == 0 ? 0 : 1;
}
