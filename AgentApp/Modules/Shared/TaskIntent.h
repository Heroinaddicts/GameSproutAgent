#pragma once

#include "IntentLimits.h"
#include <algorithm>

namespace TaskIntent {
namespace detail {
// Keep an explicit restriction distinct from a likely investigation. A delegated
// title must never weaken the user's read-only instruction.
enum class Goal { Unknown, Ordinary, Rewrite, ReadOnly, Explore, Verify, Change, Debug, Spec };

// A directed rewrite has an action and its document object in the same clause.
// Later subject matter can describe engineering work without requesting it.
inline bool documentRewrite(const QString& text) {
    static const QRegularExpression rewrite(QStringLiteral(
        R"((?:^|[，,。;；！!\n])\s*(?:我(?:希望|需要|想让|要求)你|请你?|请?帮我)?\s*)"
        R"((?:重写|改写|修订|重(?:新)?(?<action>\p{Han}{1,4})(?=整[个份篇本]|[上前这那]一?[版份篇本张]))[^，,。;；！？!?\n/\\]{0,40})"
        R"((?:策划案|策划书|报告|文档|网页|手册|方案)(?=[，,。;；！!\s]|$)|)"
        R"((?:^|[,;.!]\s+)(?:please )?(?:rewrite|revise|redraft) (?:[\w-]+ ){0,6}(?:report|document|manual|plan|guide)\b)"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression nonEdit(QStringLiteral(
        R"(解读|阅读|查看|分析|检查|评估|解释|介绍|讨论|发送|删除|打开|找出|评价|概述|总结|复述|审阅|审核|审查|审计|审视|确认|打印|校验|^[读看查审]$)"));
    const auto directive = rewrite.match(text);
    return directive.hasMatch() && !directive.captured("action").contains(nonEdit);
}

inline bool projectDirective(const QString& text, bool executionOnly = false) {
    static const QRegularExpression action(QStringLiteral(
        R"((?:^|[，,。;；！!\n]|(?<joined>并且?|然后|接着|同时|另请|还要|再))(?:请你?|帮我|必须(?:由你)?|务必|先|再|实际|直接|立即|重新|顺便|\s)*)"
        R"((?:(?<compiler>(?:调用|使用)(?:系统|本地|指定的?)?编译器)(?=编译|构建|[、，,。;；！!\s]|$)|(?<build>编译(?!器)|构建|运行|执行)|)"
        R"(开发|实现|重构|接入|修复|调试|排查|部署|(?:修改|调整|添加|新增|更新|编写|优化|编辑)[^，,。;；]{0,20}(?:代码|源码|程序|应用|插件|控件|按钮|组件|功能|接口|模块|测试))|)"
        R"((?:^|[,;.!]\s+|(?<joinedEn>\b(?:then|also) |\band (?=\w+ (?:the|a|an|our|this) )))(?:please )?(?:implement|develop|refactor|debug|fix|repair|deploy|(?<run>build|rebuild|compile|run|execute))\b)"));
    if (!executionOnly) return text.contains(action);
    // A mention of a compiler, a build log or a question is not a request to run it.
    static const QRegularExpression target(QStringLiteral(
        R"(\G\s*(?:(?:并运行)?(?:已有|现有|当前|这个|该|生成的|编译好的|\d+\s*(?:个|组|份)[^，,。；;！!？?\n]{0,48})?)"
        R"((?:工程|项目|解决方案|方案|程序|应用|可执行文件|代码|样例|示例)(?=\s*(?:[，,。；;！!]|并|然后|再|$))|)"
        R"((?:and run )?(?:the |this |existing |current |generated )*(?:project|solution|application|program|executable|binary|code)(?=\s*(?:[.,;!]|and\b|then\b|with\b|using\b|$))))"));
    auto matches = action.globalMatch(text);
    while (matches.hasNext()) {
        const auto match = matches.next();
        // A conjunction can still be governed by an earlier negation.
        if (match.hasCaptured("joined") || match.hasCaptured("joinedEn")) continue;
        if (match.hasCaptured("compiler") || ((match.hasCaptured("build") || match.hasCaptured("run")) &&
            target.match(text,match.capturedEnd()).hasMatch())) return true;
    }
    return false;
}

// Recognize the tool, a read operation and a binary target independently. Paths
// and string queries can contain spaces, "debug", "fix" or "crash".
inline Goal reaIntent(const QString& text) {
    static const QRegularExpression tool(QStringLiteral(
        R"((?:^|(?:用|通过|借助|让|在)\s*|\b(?:use|using|call|with|via|in|can|does) (?:the )?)\brea(?:_inspect)?\b(?![/\\]|\.[a-z0-9]))"));
    if (!text.contains(tool)) return Goal::Unknown;
    static const QRegularExpression question(QStringLiteral(
        R"(^(?:请问[，, ]*)?(?:如何|怎么|为什么|什么是|介绍|解释|rea\s*(?:能|可以|支持|是否|如何|怎么))|)"
        R"(^(?:how|why|what|explain|describe|can i|can we|(?:can|does) rea)\b)"));
    if (text.contains(question)) return Goal::Ordinary;
    static const QRegularExpression read(QStringLiteral(
        R"(查|看|读取|解析|分析|列出|显示|提取|搜索|枚举|对比|比较|)"
        R"(\b(?:rea_inspect|inspect|compare|diff|analy[sz]e|read|list|show|view|get|display|extract|find|search|check|examine|dump)\b)"));
    static const QRegularExpression binary(QStringLiteral(
        R"(\.(?:exe|dll|bin|elf|so|dylib|sys|obj|lib|wasm|zip|nupkg|vsix)\b|二进制|可执行文件|动态库|静态分析|导[入出]表|字符串|)"
        R"(程序集|中间语言|官方工具|已接入的分析视图|可用视图|能力目录|官方目录|工具目录|压缩包|\b(?:binary|binaries|executable|static analysis|pe|elf|mach-o|imports|exports|strings|il|cil|msil|catalog|inventory|available views|managed assembly)\b)"));
    if (!text.contains(read) || !text.contains(binary)) return Goal::Unknown;
    static const QRegularExpression development(QStringLiteral(
        R"(接入|集成|实现|开发(?!版)|新增|增加|添加|重构|修改|(?:^请?(?:帮我)?|再|然后|并)(?:修复|解决)|)"
        R"(\b(?:implement|develop|integrate|refactor|modify|add|(?:^(?:please )?|and |then )(?:fix|repair))\b)"));
    return text.contains(development) ? Goal::Unknown : Goal::Explore;
}

inline bool documentCreation(const QString& text) {
    static const QRegularExpression writing(QStringLiteral(
        R"((?:写|改|更新|编辑|创建|翻译|整理|润色|生成|补充|新增|添加)[^，。,；;并]{0,20}(?:文档|文案|报告|文章|说明书|资料|邮件|教程|表格|周报|简历|错别字|手册)|)"
        R"((?:创建|制作|绘制|生成|画)[^，。,；;并]{0,24}图(?=$|[，。！？,; ]|的?文件)|)"
        R"(\b(?:write|edit|update|create|revise|translate|draft) (?:a |the |an )?(?:readme|documentation|docs?|article|email|report|manual)\b|)"
        R"(\b(?:create|draw|produce|generate) (?:[\w-]+ ){0,5}(?:diagram|graph|chart|map|document|report)\b(?! (?:component|plugin|widget|button|feature)))"));
    return text.contains(writing);
}

inline QString instructionBody(QString clause) {
    static const QRegularExpression preface(QStringLiteral(
        R"(^(?:(?:请你?|麻烦你?|帮我|你|直接|立即|马上|务必|再次|再(?!试)|重新|先|顺便|也|另外|还请|接下来|但是?|不过|现在|实际|)"
        R"((?:please|just|directly|immediately|also|again|first|now|kindly|but|instead|actually|however)\b)\s*)+)"));
    return clause.remove(preface);
}

// A no-new-files constraint is narrower than a ban on all edits. Require a
// separate, directed edit of an existing object before retaining that action.
inline bool existingEdit(const QString& actions) {
    static const QRegularExpression directed(QStringLiteral(
        R"(^(?:可以|允许|(?:you )?(?:can|may) )?(?:%1|\b(?:edit|modify|update|fix|repair|patch|change)\b)\s*)"
        R"((?:已有|现有|当前|(?:the |an? )?existing\b|(?:the )?[\w./\\-]*\.[a-z0-9]+\b|\x{e000}))").arg(editVerb));
    static const QRegularExpression boundary(QStringLiteral(R"([，,。；;！!？?\r\n]+|\.\s+)"));
    for (const auto& part : actions.split(boundary,Qt::SkipEmptyParts))
        if (instructionBody(part.trimmed()).contains(directed)) return true;
    return false;
}

inline bool logLookup(const QString& action) {
    static const QRegularExpression lookup(QStringLiteral(
        R"(^(?:(?:只|仅)?[把将](?:相关|最新|上次|本次|当前|错误|构建|失败|运行|详细|输出|的|\s)*日志(?:文件|内容|记录)?\s*)"
        R"((?:再|重新|再次)?(?:查看|阅读|读取|查阅|检查|核对|核实|看看|看|查|检索|搜索|分析|排查)(?:一下|一遍|一次|下)?|)"
        R"((?:只|仅)?(?:查看|阅读|读取|查阅|查证|检查|核对|核实|看一?看|看|查|检索|搜索|分析|排查)(?:一下|一遍|一次|下|相关|最新|上次|本次|当前|错误|构建|失败|运行|详细|输出|的|\s)*日志(?:文件|内容|记录)?|)"
        R"((?:inspect|read|view|review|look at|check|verify|search|analy[sz]e) (?:the |these |those |current |latest |build |error |test |failure )*logs?(?: again)?)[。！？.!?]*$)"));
    return action.contains(lookup);
}

inline Goal detect(const IntentText& parsed, const QString& acceptance = {}) {
    const auto& input = parsed.instructions;
    QString text = acceptance.isEmpty() ? input : input + QLatin1Char(' ') + acceptance;
    if (text.isEmpty()) return Goal::Unknown;

    // Remove only the restriction whose object is the input. Keep every
    // independent prohibition for the global checks below.
    static const QRegularExpression inputProtection(QStringLiteral(
        R"((?:(只读输入(?:文件|数据|材料)?(?:[为是：:=\s][^，,。；;！!？?\n]*)?[，,]\s*)(?:%1|不)(?:修改|改动|更改|编辑)|)"
        R"((?:%1|不)(?:修改|改动|更改|编辑)(?:任何|所有|全部)?输入(?:文件|数据|材料)?|)"
        R"(输入(?:文件|数据|材料)?(?:必须|应当|须)?(?:保持|为)?只读|)"
        R"(\b(?:do not|don't|never|without) (?:chang(?:e|ing)|modif(?:y|ying)|edit(?:ing)?) (?:the |any )?inputs?(?: files?)?|)"
        R"(\b(?:read[ -]only inputs?(?: files?)?|inputs?(?: files?)? (?:must (?:remain|be) )?read[ -]only))(?=\s*[,，.。;；!！]|$))").arg(prohibition));
    const bool protectedInputs = text.contains(inputProtection);
    if (protectedInputs) text.replace(inputProtection,QStringLiteral("\\1 "));

    // A read verb taking an object must introduce an instruction. A read-only
    // attribute or a file mentioned inside the subject grants no such intent.
    static const QString readAction = QStringLiteral(R"((?:read|analy[sz]e|investigate|inspect|review|explore))");
    static const QRegularExpression readOnly(QStringLiteral(
        R"((?:只|仅)读(?:取)?不写(?:入)?(?=[，,。；;！!？?\s]|$)|)"
        R"((?:^|[，,。；;！!？?：:\s])(?:请你?|帮我|本轮|这次|全程|务必)*(?:只|仅)(?:读(?:取)?|阅读))"
        R"((?:当前|现有|项目的?)?(?:源?代码|源码|文件|工程|项目)(?=[，,。；;！!？?\s]|$)|)"
        R"((?:只|仅)读(?:调研|(?:静态)?分析|检查|查看|探索|审查|模式|操作|方式|[\p{P}\s]|$)|(?:只|仅)(?:能|允许|需|做|进行)?(?:静态)?(?:分析|调研|调查|查看|看看|排查|检查|研究|探索|审查|定位|列出)|)"
        R"((?:无|不做|%1)(?:任何)?写操作|(?:%1|不)(?:运行|执行|使用)(?:任何|所有)?(?:终端|命令|工具|脚本|构建|编译|测试)|(?:%1|不)(?:运行|执行)(?:目标|程序|文件|二进制|可执行|[，,。；;！!\s]|$)|)"
        R"(\b(?:read[ -]only|(?:only|just) %2|%2 only(?=\s*(?:[.,;:!?]|$))|(?:static )?(?:analysis|investigation|review|inspection) only|)"
        R"((?:do not|don't|don’t|never) (?:run|execute|use) (?:the |any )?(?:target|binary|program|executable|commands?|terminal|shell|tests?|scripts?))\b)").arg(prohibition,readAction));
    static const QRegularExpression investigateFirst(QStringLiteral(
        R"(先(?:需|做|进行)?(?:分析|调研|调查|查看|看看|排查|检查|研究|探索|审查|定位)|)"
        R"(\b(?:first (?:analy[sz]e|investigate|inspect|review|explore)|analy[sz]e first)\b)"));
    // A protected interface, test or dependency is a constraint on the work.
    // Remove that negated verb from both the global ban and the edit detectors.
    static const QRegularExpression limitedEdit(QStringLiteral(
        R"((?:%1|不)(?:再|直接)?(?:修改|改动|更改|编辑|改|动)\s*)"
        R"((?=(?:(?:其他|其它|其余|无关|别的)(?:文件|代码|源码)|(?:公共|公开|对外|外部|现有|已有|原有|其他|其它|其余|无关|别的)*(?:接口|协议|签名|配置|依赖|测试|用例|文档|api|abi))(?:[，,。；;！!\s]|$))|)"
        R"(\b(?:do not|don't|never|without) (?:chang(?:e|ing)|modif(?:y|ying)|edit(?:ing)?) )"
        R"((?=(?:the |any |our |existing |public |external |other )*(?:apis?|abi|interfaces?|protocols?|signatures?|configuration|dependencies|tests?|documentation)(?:[.,;!\s]|$)))").arg(prohibition));
    const bool scoped = text.contains(limitedEdit);
    if (scoped) text.remove(limitedEdit);
    static const QRegularExpression thenEdit(QStringLiteral(
        R"(先(?:进行)?(?:分析|排查|定位|研究|检查|查看).{0,64}(?:再|然后|后|接着)(?:请你?|帮我|由你|直接|进行|继续|立即|尽快|开始|以(?:最小|最少)的?(?:代价|开销|改动)|\s)*(?:修复|修改|解决|实现|开发|重构)|)"
        R"(\bfirst (?:analy[sz]e|investigate|inspect|review).{0,64}then (?:fix|implement|modify)\b)"));
    static const QRegularExpression deferred(QStringLiteral(
        R"((?:待|等|由)?我(?:来|自己|负责|确认|批准|同意)|(?:决定|考虑|确认)是否|(?:待|等)(?:用户)?确认后)"));
    if (text.contains(readOnly) ||
        (text.contains(investigateFirst) && (!text.contains(thenEdit) || text.contains(deferred))))
        return Goal::ReadOnly;

    // Running an existing test needs commands, but has no source file to attach.
    const auto limits = prohibitions(text);
    text = limits.actions;
    const auto test = testDirective(text);
    if (limits.commands || test.denied) return Goal::ReadOnly;
    const bool checking = test.run;
    if (test.exclusive) return Goal::Verify;
    if (limits.edits || (limits.newFiles && !existingEdit(text))) return checking ? Goal::Verify : Goal::ReadOnly;
    if (!checking && logLookup(instructionBody(text))) return Goal::ReadOnly;
    if (protectedInputs) {
        if (checking) return Goal::Verify;
        if (!projectDirective(input,true)) return Goal::ReadOnly;
    }
    if (scoped && !checking && !projectDirective(text)) return Goal::ReadOnly;
    // The prohibition governs every item in a coordinated list. Do this
    // after the restriction checks and only for positive intent detection.
    static const QRegularExpression deniedList(QStringLiteral(
        R"((?:禁止|不得|不允许|不要|请勿|严禁)[^，,。；;！？!?\n、]+、[^，,。；;！？!?\n]+)"));
    text.remove(deniedList);
    if (checking) {
        // The object being verified is not a request to make the change.
        static const QRegularExpression subject(QStringLiteral(
            R"((?:验证|核验|检查|确认|复核|评估|检验|测试|报告)(?:一下|本次|这次|此次|现有|已有|上次|\s)*(?:修复|修改|改动|修正)|)"
            R"(\b(?:the|this|that|a|an) (?:proposed |latest |current |previous |existing )*(?:fix|repair|change|implementation)\b)"));
        text.remove(subject);
    }
    // A reason question describes the prior failure. Only the accompanying
    // instructions can supply a fresh action. Restrictions above still apply.
    const auto& clauses = parsed.clauses;
    if (clauses.size() > 1 && reasonQuestion(clauses.first())) {
        QStringList actions;
        for (const auto& clause : clauses)
            if (!reasonQuestion(clause)) actions.append(clause);
        if (!actions.isEmpty()) {
            text = actions.join(QStringLiteral("，"));
            if (!checking && actions.size() == 1 && logLookup(instructionBody(text))) return Goal::ReadOnly;
        }
    }
    const auto rea = reaIntent(text);
    if (rea == Goal::Explore && checking) return Goal::Verify;
    if (rea != Goal::Unknown) return rea;

    static const QRegularExpression source(QStringLiteral(
        R"(\.(?:go|cpp|cxx|cc|hpp|h|c)\b|\b(?:go|golang|cmake|ctest|cpp)\b|c\+\+)"));
    static const QRegularExpression material(QStringLiteral(
        R"(\.(?:txt|md|rst|docx?|csv|pptx?|xlsx?|py|rs|js|ts|html)\b|\b(?:readme|documentation|docs?|article|email|python|rust|javascript|typescript)\b)"));
    const bool code = text.contains(source);
    const bool rewrite = documentRewrite(text);
    if (rewrite) {
        if (checking) return Goal::Verify;
        if (!projectDirective(text)) return Goal::Rewrite;
    } else if (documentCreation(text) || (!code && text.contains(material))) {
        if (checking && !documentCreation(text) && !projectDirective(text)) return Goal::Verify;
        return Goal::Ordinary;
    }

    static const QRegularExpression investigate(QStringLiteral(
        R"(分析|调研|调查|探索|排查|梳理|研究|审查|审计|(?:阅读|查阅|查看)(?:项目|代码|源码)|定位原因|)"
        R"(\b(?:analy[sz]e|investigate|explore|research|inspect|audit|review|trace|compare)\b)"));
    static const QRegularExpression repair(QStringLiteral(
        R"(修复|修好|修正|解决.{0,16}(?:问题|错误|失败|异常|崩溃|bug)|调试(?!版|构建|器)|复现|重现|)"
        R"(\b(?:debug|troubleshoot|reproduce|fix|repair|resolve)\b)"));
    static const QRegularExpression failure(QStringLiteral(
        R"((?:编译|构建|测试|链接)(?:不通过|不过|出错|错误|失败|报错)|崩溃|闪退|段错误|死锁|)"
        R"(\b(?:(?:build|compilation|compile|test|tests|linker) (?:fails?|failed|failure|errors?)|failing (?:build|tests?)|crash(?:es|ed)?|segfault|deadlock)\b)"));
    static const QRegularExpression question(QStringLiteral(
        R"(^(?:请|请问|能否|帮我|请帮我)?(?:解释|介绍|聊聊|讲讲|如何|怎么|为什么|为何|是否)|)"
        R"(^(?:这个|当前|本).{0,16}(?:怎么|为何|为什么|如何|是什么|是否)|^(?:please )?(?:how (?:do|can|to|does|should)|why|what is|explain|describe|discuss)\b)"));
    if ((text.contains(question) || reasonQuestion(text)) && !text.contains(investigate)) return Goal::Ordinary;
    if (text.contains(repair) || (text.contains(failure) && !checking)) return Goal::Debug;

    static const QRegularExpression specification(QStringLiteral(
        R"(规格驱动|按(?:照)?(?:需求)?规格|逐项(?:验收|验证|实施)|分项验收|提案.{0,32}(?:实施|实现|落地|开发)|)"
        R"(\b(?:openspec|spec[ -]driven|per[ -]requirement|implement (?:the |this )?(?:spec|specification|proposal)|propos(?:e|al).{0,32}implement)\b)"));
    if (text.contains(specification)) return Goal::Spec;

    static const QRegularExpression implement(QStringLiteral(
        R"((?<!的)(?<!占位|现有|已有|当前|读取|查看|分析)实现|开发(?:一个|新|功能|模块|插件|代码|接口|组件|工具)|重构|接入|新增|添加|增加|修改|改动|改为|改成|调整|优化|补齐|完善|扩展|)"
        R"((?:编写|创建|写|补充|更新|编辑|删除|移除|替换).{0,16}(?:测试|代码|函数|方法|模块|接口|功能|组件|插件|逻辑|按钮|菜单|控件|页面|类)|)"
        R"(\b(?:implement|refactor|modify|optimize|optimise|add|extend|integrate|rewrite|develop|replace|remove|rename)\b|)"
        R"(\b(?:change|update|create|write|edit) (?:the |a |an |new )*(?:api|code|function|class|feature|module|component|plugin|tests?|unit tests?|ui|button)\b)"));
    static const QRegularExpression editSource(QStringLiteral(
        R"(%1|%2|编写|补充|开发|写完|写(?:一个|两个)|\b(?:change|write|edit|update|patch)\b)").arg(editVerb,createVerb));
    const bool changes = text.contains(implement) || (code && text.contains(editSource));
    static const QRegularExpression complex(QStringLiteral(
        R"(复杂|多项|多模块|跨模块|多个(?:功能|需求|模块)|以下.{0,5}[两二三四五六七八九\d]项|1[.、)].{1,200}2[.、)]|)"
        R"(\b(?:complex|multiple (?:features|requirements|modules)|multi[ -](?:step|module|part)|cross[ -]module)\b)"));
    if (changes) return text.contains(complex) ? Goal::Spec : Goal::Change;
    if (checking) return Goal::Verify;
    if (text.contains(investigate)) {
        // Analysis can describe what to do with a build's results. Explicit
        // read-only instructions and managed verification took priority above.
        if (!text.contains(question) && projectDirective(input,true)) return Goal::Ordinary;
        // A separate save/export instruction needs a writable document workflow.
        // Reporting findings in chat or inspecting an export feature is only an intent hint.
        static const QRegularExpression saveDocument(QStringLiteral(
            R"((?:^|并且?|然后|再|同时|[，。；,;])\s*请?(?:(?:把|将)(?:分析)?(?:结果|结论))?)"
            R"((?:导出|保存|另存)\s*(?:为|成|到|至)?(?:一份|一个)?(?:分析)?(?:报告|文档|文件)(?=$|[，。；！？,;.!?\s]|到|至|在|并)|)"
            R"((?:^|[,;.] *|\b(?:and|then) )(?:please )?(?:save|export) (?:(?:the )?(?:analysis|results?|findings) (?:as|to|in) )?)"
            R"((?:a |an |the )?(?:analysis )?(?:report|document|file)\b)"));
        // Acceptance criteria can begin with a separate directive after the title.
        if (!text.contains(question) && (text.contains(saveDocument) ||
            (!acceptance.isEmpty() && acceptance.simplified().toLower().contains(saveDocument))))
            return Goal::Ordinary;
        return Goal::Explore;
    }
    return Goal::Unknown;
}

inline QString mode(Goal goal) {
    // Investigation suggests what to do, not a change to the host's grants.
    switch (goal) {
    case Goal::ReadOnly: return QStringLiteral("explore");
    case Goal::Change: return QStringLiteral("change");
    case Goal::Debug: return QStringLiteral("debug");
    case Goal::Spec: return QStringLiteral("spec");
    default: return QStringLiteral("standard");
    }
}

inline bool standalone(const QString& request) {
    // This decision can retain an earlier output destination or command grant.
    // Accept only a standalone request, optionally preceded by a short failure
    // notice. Never strip arbitrary context, negations, paths or instructions.
    const auto text = request.simplified().toLower();
    if (text.isEmpty() || text.size() > 96) return false;
    static const QRegularExpression chinese(QStringLiteral(
        R"(^(?:你?(?:刚刚|刚才|刚|上次|上一轮|上轮)?(?:又|还)?(?:出错|报错|失败|中断|断开|超时|卡住|被?截断|)"
        R"(没(?:有)?(?:写完|做完|完成|输出完))了?[，,。!！；;…~～ ]{0,8})?)"
        R"((?:请|麻烦)?你? ?(?:(?:开始|继续|接着)(?:做完|做|执行|进行|完成|上次的?任务|原任务|上一轮|往下做|来|写完|写)?|)"
        R"((?:重试|再试)(?:一下|一次)?)(?:吧|啊|呀)?[。.!！…~～]{0,8}$)"));
    static const QRegularExpression english(QStringLiteral(
        R"(^(?:(?:(?:(?:it|that|you|the (?:previous|last) (?:attempt|request|response)) )?(?:just )?)"
        R"((?:failed|timed out|errored|was interrupted|(?:got|was) (?:cut off|truncated|disconnected)|didn't finish|did not finish)|)"
        R"(something went wrong|an error occurred|there was an error|error)(?: again)?(?:[.,;:!…]{0,5} |[,;!—]))?)"
        R"((?:please )?(?:continue(?: writing)?|resume|go on|keep going|carry on|proceed|retry|try again)(?:,? please)?[。.!！…]{0,8}$)"));
    return text.contains(chinese) || text.contains(english);
}

// A question about the preceding turn is a separate answer, not consent to
// resume it. Quoted diagnostics and code are data, never an instruction.
inline bool explanation(const IntentText& parsed) {
    const auto& clauses = parsed.clauses;
    static const QRegularExpression directive(QStringLiteral(
        R"(^(?:继续|接着|重试|再试|阅读|读取|查看|查阅|查证|核对|核实|检查|调查|分析|检索|搜索|导出|保存|另存|修改|编辑|更新|删除|%1|写入|(?:continue|resume|retry|try again|keep going|proceed|inspect|read|view|look at|check|verify|search|export|save|modify|update|edit|delete|write|investigate|analy[sz]e)\b))").arg(createVerb));
    // Require a directed object and verb. A negation, example or discussion
    // before 把/将 must not become an independent action.
    static const QRegularExpression objectDirective(QStringLiteral(
        R"(^[把将]\s*(?:(?:这份|本次|当前|上次|刚才|之前|最新|分析|测试|失败|的|\s)*(?:报告|结果|结论|文档|清单|数据|摘要|日志|它))"
        R"(\s*(?:重新|再次|再)?(?:导出|保存|另存|写入)|)"
        R"((?:源?代码|程序|(?:文件\s*)?(?:[\w./\\-]+\.[a-z0-9]+|\x{e000}(?:\.[a-z0-9]+)?))\s*)"
        R"((?:再|重新|直接)?%1))"
        R"((?!.*(?:失败|报错|出错|原因|意思|含义|示例|举例|例如|比如)))").arg(editVerb));
    static const QRegularExpression reported(QStringLiteral(
        R"(^(?:(?:日志|error|log)\s*[:：]|)"
        R"((?:read|write|build|check|update|export) (?:error|failed|failure)\b|(?:读取|写入|编译|构建|更新|导出)(?:文件)?失败$))"));
    static const QRegularExpression explain(QStringLiteral(R"(^(?:请?解释|(?:please )?explain\b))"));
    if (std::none_of(clauses.cbegin(),clauses.cend(),reasonQuestion) &&
        !(parsed.hasExample && parsed.instructions.contains(explain))) return false;
    for (const auto& clause : clauses) {
        if (reasonQuestion(clause) || clause.contains(reported)) continue;
        const auto action = detail::instructionBody(clause);
        const auto tests = detail::testDirective(action);
        if (tests.denied) continue;
        if (standalone(action) || action.contains(directive) || action.contains(objectDirective) ||
            detail::logLookup(action) || detail::documentRewrite(action) || detail::documentCreation(action) ||
            detail::projectDirective(action) || tests.run) return false;
    }
    return true;
}

// A paused investigation needs an explicit new direction. A conversation
// about another topic, a quote and a bare "continue" supply none.
inline QString resumeReason(const IntentText& text) {
    static const QRegularExpression direction(QStringLiteral(
        R"(^(?:请你?\s*)?继续[\s，,：:]*(?<reason>(?:排查|调试|修复|定位)\s*(?<target>[^。！？!?；;，,\x{e000}]+))[。.!！]?$)"));
    // Reject a trailing topic or an additional operation, even on a new line.
    const auto request = text.shadow.trimmed();
    if (request.contains('\n') || request.contains('\r')) return {};
    const auto match = direction.match(request);
    if (!match.hasMatch()) return {};
    static const QRegularExpression generic(QStringLiteral(
        R"((?:并且|并(?!发|行)|接着|然后|同时|另|讨论|解释|是否|能否|任务|工单|[话主]题|切换|其他|其它|其余|别的|下一[项个]|新的?项目|项目\s+[a-zA-Z0-9]+(?:\b|的))|^(?:该|这个|原|上次的|上一个|此前的)?(?:问题|故障|错误|工作|一下|下去)?(?:吧|啊)?[.]?$)"));
    const auto target = match.captured("target").trimmed();
    static const QRegularExpression subject(QStringLiteral("[\\p{L}\\p{N}]"));
    return !target.contains(generic) && target.contains(subject)
        ? match.captured("reason").trimmed() : QString{};
}
} // namespace detail

struct Decision {
    QString request, shadow, mode, resumeReason;
    detail::Goal goal = detail::Goal::Unknown;
    bool readOnly = false, verificationOnly = false, explanationOnly = false, continuation = false;
};

inline Decision decide(const QString& request, const QString& acceptance = {}) {
    using detail::Goal;
    const auto parsed = detail::parseText(request);
    Decision result;
    result.request = request;
    result.shadow = parsed.shadow;
    result.continuation = detail::standalone(request);
    result.explanationOnly = detail::explanation(parsed);
    result.goal = result.explanationOnly ? Goal::ReadOnly : detail::detect(parsed);
    // A description of the fix under test cannot promote a verification
    // assignment to development. The acceptance may further restrict it.
    if (!acceptance.isEmpty() && result.goal != Goal::ReadOnly) {
        const auto combined = detail::detect(parsed,detail::parseText(acceptance).instructions);
        if (result.goal != Goal::Verify || combined == Goal::ReadOnly) result.goal = combined;
    }
    result.verificationOnly = result.goal == Goal::Verify;
    result.readOnly = result.verificationOnly || result.goal == Goal::ReadOnly;
    result.mode = detail::mode(result.goal);
    if (!result.readOnly && !result.continuation && !parsed.hasExample) result.resumeReason = detail::resumeReason(parsed);
    return result;
}

inline QString classify(const QString& input) { return decide(input).mode; }
inline bool explanationOnly(const QString& input) { return decide(input).explanationOnly; }
inline bool continuation(const QString& input) { return detail::standalone(input); }
inline bool verificationOnly(const QString& input, const QString& acceptance = {}) {
    return decide(input,acceptance).verificationOnly;
}

struct Assignment {
    QString mode;
    bool verificationOnly;
};

inline Assignment assignment(const QString& userRequest, const QString& title, const QString& acceptance) {
    using detail::Goal;
    const auto decision = [](Goal goal) { return Assignment{detail::mode(goal),goal == Goal::Verify}; };
    const auto user = decide(userRequest).goal;
    if (user == Goal::ReadOnly) return decision(user);
    const auto task = decide(title,acceptance).goal;
    if (task == Goal::ReadOnly) return decision(task);
    if (user == Goal::Verify) return decision(user);
    if (task == Goal::Verify || task == Goal::Explore) return decision(task);
    if (user == Goal::Debug || user == Goal::Spec) return decision(user);
    return decision(task != Goal::Unknown ? task : user);
}
}
