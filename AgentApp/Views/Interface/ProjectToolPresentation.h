#pragma once

#include "CollaborationPresentation.h"
#include "IToolRunModule.h"
#include "IAgentHistory.h"
#include "ReaViews.h"
#include <QStringView>

namespace ProjectToolPresentation {
inline constexpr QStringView outputPrefix = u"@output/";

inline QString action(const QString& name, const QJsonObject& args) {
    const bool ticket=name.startsWith("ticket_");
    const QString verb=ticket ? name.mid(7) : name;
    auto path=args["path"].toString();
    const auto root=args["root"].toString();
    if (!root.isEmpty() && root!=".") path=path.isEmpty() || path=="." ? root : root+'/'+path;
    const auto here=ticket ? QStringLiteral("工单根目录") : root=="." ? QStringLiteral("项目根目录") : QStringLiteral("当前目录");
    const auto directory=path.isEmpty() || path=="." ? here : path;
    auto label=[](QString verb, const QString& target) {
        if (!target.isEmpty()) verb+=QStringLiteral(" · ")+target;
        return verb;
    };
    if (name=="rea_inspect") {
        const auto view = args["view"].toString("overview");
        auto target = ReaViews::needsFile(view) ? args["path"].toString() : QString{};
        if (ReaViews::needsOther(view) && !args["other"].toString().isEmpty())
            target += QStringLiteral(" → ") + args["other"].toString();
        auto viewTitle = ReaViews::label(view);
        if (const auto* tool = ReaViews::officialEntry(view)) viewTitle += QStringLiteral("（%1）").arg(tool->id);
        return label(label(QStringLiteral("REA 分析"),target),viewTitle);
    }
    if (verb=="list_directory") return label(QStringLiteral("扫描目录"),directory);
    if (verb=="read_file") {
        auto result=label(QStringLiteral("读取文件"),path);
        const auto start=args["start_line"].toInteger();
        if (start>1) result+=QStringLiteral("（从第 %1 行起）").arg(start);
        return result;
    }
    if (verb=="find_files" || verb=="search_text") {
        const bool find=verb=="find_files";
        const auto term=args[find?"pattern":"query"].toString().simplified();
        return label(find ? QStringLiteral("查找文件") : QStringLiteral("搜索文本"),
                     term.isEmpty() ? directory : QStringLiteral("%1 中的「%2」").arg(directory,term));
    }
    if (name=="export_command") {
        // The trace carries a bare filename. The host adds the prefix before execution.
        auto file=args["path"].toString();
        if (file.startsWith(outputPrefix)) file=file.section('/',-1);
        if (file.contains('/') || file.contains('\\') || file.contains('\n') || file.contains('\r')) file.clear();
        return label(QStringLiteral("命令行导出"),file);
    }
    if (name=="create_file" && root.isEmpty() && path.startsWith(outputPrefix)) {
        auto action = QStringLiteral("输出文件");
        const auto part = args.value("part").toInt();
        if (part > 0 && part <= 64 && args.value("final").isBool())
            action = args.value("final").toBool() ? QStringLiteral("合并 %1 段并保存").arg(part)
                                                  : QStringLiteral("暂存第 %1 段").arg(part);
        return label(action,path.mid(outputPrefix.size()));
    }
    if ((name=="ticket_create_file" || name=="ticket_stage_text") && path.startsWith(outputPrefix))
        path = QStringLiteral("输出目录/") + path.mid(outputPrefix.size());
    if (verb=="create_file") return label(QStringLiteral("创建文件"),path);
    if (name=="edit_file" || verb=="apply_patch") return label(QStringLiteral("修改文件"),path);
    if (name=="ticket_stage_text") return label(QStringLiteral("暂存草稿"),path);
    if (verb=="read_draft") return label(QStringLiteral("读取草稿"),path);
    if (verb=="get_changes") return label(QStringLiteral("查看文件改动"),directory);
    if (name=="fileChange") {
        auto result=label(QStringLiteral("修改文件"),path);
        const int count=args["fileCount"].toInt();
        if (count>1) result+=QStringLiteral(" 等 %1 个文件").arg(count);
        return result;
    }
    if (name=="run_project_command") {
        auto cwd=args["cwd"].toString(".");
        if (!root.isEmpty() && root!=".") cwd=cwd=="." ? root : root+'/'+cwd;
        return label(label(QStringLiteral("在临时副本中运行命令"),args["program"].toString()),
                     cwd=="." ? QStringLiteral("当前目录") : cwd);
    }
    if (verb=="build" || name=="run_isolated_command" || name=="commandExecution") {
        auto cwd=args["cwd"].toString();
        if (cwd==".") cwd=QStringLiteral("工单根目录");
        if (verb=="build") {
            const auto system=args["system"].toString();
            if (args["mode"] == "test")
                return label(system=="go" ? QStringLiteral("运行 Go 测试") : system=="cmake" ?
                    QStringLiteral("构建并运行 CTest") : QStringLiteral("运行项目测试"),cwd);
            const auto build=system=="go" ? QStringLiteral("编译 Go 包") : system=="cmake" ? QStringLiteral("构建 CMake 项目") : QStringLiteral("构建项目");
            return label(build,cwd);
        }
        return label(label(name=="commandExecution" ? QStringLiteral("运行命令") : QStringLiteral("运行隔离命令"),args["program"].toString()),cwd);
    }
    if (name=="ticket_workflow") {
        static const QHash<QString,QString> steps{
            {"compare",QStringLiteral("对比正常案例")}, {"hypothesize",QStringLiteral("记录根因假设")},
            {"propose",QStringLiteral("提交规格提案")}, {"update",QStringLiteral("更新变更方案")},
            {"apply",QStringLiteral("开始实施方案")}, {"task",QStringLiteral("记录任务结果")},
            {"verify",QStringLiteral("核对验收项证据")}};
        return steps.value(args["action"].toString(),QStringLiteral("推进工单工作流"));
    }
    if (verb=="checkpoint") {
        const auto next=args["next"].toString();
        static const QHash<QString,QString> steps{{"inspect",QStringLiteral("继续检查")},{"change",QStringLiteral("修改文件")},
            {"verify",QStringLiteral("验证结果")},{"report",QStringLiteral("报告结果")}};
        return label(QStringLiteral("工单检查点"),steps.value(next));
    }
    if (name=="delegate_tasks") {
        const auto count=args["taskCount"].toInt();
        return count>0 ? QStringLiteral("向子 Agent 分派 %1 项任务").arg(count) : QStringLiteral("分派子任务");
    }
    const auto number=args["number"].toInteger();
    if (name == "collaboration_inbox") {
        return number ? QStringLiteral("核对工单 #%1").arg(number) : QStringLiteral("查看协作收件箱");
    }
    if (name == "collaboration_request") {
        const auto op=args["action"].toString();
        if (op=="create") return label(QStringLiteral("派发工单"),args["title"].toString());
        if (op=="resume" || op=="sync" || op=="archive")
            return label(CollaborationPresentation::action(op),number ? QStringLiteral("工单 #%1").arg(number) : QString{});
        const auto desc=op.isEmpty() ? QStringLiteral("处理工单") : CollaborationPresentation::action(op)+QStringLiteral("工单");
        return number ? desc+QStringLiteral(" #%1").arg(number) : desc;
    }
    return name.isEmpty() ? QStringLiteral("工具调用") : name;
}

inline QString action(const ProjectToolCall& call) {
    return action(call.name,AgentToolTarget(call.arguments));
}

inline QString status(const QString& value) {
    if (value == "running") return QStringLiteral("执行中");
    if (value == "completed") return QStringLiteral("已完成");
    if (value == "cancelled") return QStringLiteral("已停止");
    return QStringLiteral("失败");
}
}
