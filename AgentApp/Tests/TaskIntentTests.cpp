#include "../Modules/Shared/TaskIntent.h"

#include <cstdio>

// Keep assertions active in Release builds used by the desktop test runner.
int main() {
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
        {"", false}, {"继续修复上次的编译错误", false}, {"不要继续", false},
        {"Continue with a different task", false}, {"discontinue", false},
    };
    for (const auto& example : followUps)
        expect(example.input, continuation(example.input) ? "yes" : "no", example.next ? "yes" : "no");

    const struct { QString user, title, acceptance, mode; } assignments[] = {
        {{}, "提供现有资源查询接口示例", "附上现有接口声明示例供 Editor 参考", "standard"},
        {{}, "共享现有资源句柄声明", "附上资源句柄声明示例供 Editor 参考。", "standard"},
        {{}, "排查构建失败", "重现失败并复测。", "debug"},
        {"只读调研崩溃原因", "修复崩溃", "复测", "explore"},
        {"全量分析当前项目", "新增功能", "构建通过", "explore"},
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
    return failures == 0 ? 0 : 1;
}
