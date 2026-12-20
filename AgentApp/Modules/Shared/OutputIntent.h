#pragma once

#include "ProjectOutputPath.h"
#include "TaskIntent.h"
#include <QDir>
#include <QJsonObject>
#include <QRegularExpression>
#include <utility>

namespace OutputIntent {
struct Plan {
    bool guarded = false;
    QString directory;
    QString fileName;
    QString error;
};

namespace detail {
inline QRegularExpression pattern(const QString& value) {
    return QRegularExpression(value, QRegularExpression::CaseInsensitiveOption);
}

// Keep positions in the user's original string. Quoted paths can contain punctuation,
// whitespace or command words and must never become directives themselves.
inline QString masked(const QString& text) {
    static const auto quotes = pattern(QStringLiteral(
        R"rx(\x60{3}[\s\S]*?\x60{3}|"[^"\r\n]*"|“[^”\r\n]*”|‘[^’\r\n]*’|(?<![a-z])'[^'\r\n]*'|\x60[^\x60\r\n]*\x60)rx"));
    auto result = text;
    auto matches = quotes.globalMatch(text);
    while (matches.hasNext()) {
        const auto match = matches.next();
        result.replace(match.capturedStart(), match.capturedLength(), QString(match.capturedLength(), QChar(0xe000)));
    }
    // A completed action and its destination are references. Keep the rest
    // of the clause available for a new delivery, with original offsets.
    static const auto completed = pattern(QStringLiteral(
        R"((?:(?:[已曾]经?(?:[把将][^并，。；,;\r\n]{1,48}?)?|上次|之前)(?:导出|保存|另存|写入|输出|生成|制作|创建)了?|)"
        R"((?:导出|保存|另存|写入|输出|生成|制作|创建)了)(?:[ \t]*[到至为成在][ \t]*[^\s，。；,;并]+)?)"));
    auto actions = completed.globalMatch(result);
    while (actions.hasNext()) {
        const auto action = actions.next();
        result.replace(action.capturedStart(), action.capturedLength(), QString(action.capturedLength(), QChar(' ')));
    }
    return result;
}

inline bool nonInstruction(const QString& clause) {
    static const auto skip = pattern(QStringLiteral(
        R"(例如|比如|示例[：:]|样例[：:]|如何|怎么|为什么|是什么|讨论|讲解|解释|介绍|(?:请勿|不要|不用|无需|禁止|别|不需要|暂不|不允许|不)(?:再|实际|(?:把|将).{0,24}?)?(?:导出|保存|生成|写入|输出|执行|编译|运行|部署|提交|修改|改动|写文件|放到|存到)|)"
        R"(\b(?:how (?:do|can|to|should)|why|what is|explain|discuss|describe|example:|for example|don't|do not|never|without|no (?:file )?(?:writes?|changes?|edits?))\b)"));
    return clause.contains(skip);
}

inline bool chatOnly(const QString& text) {
    static const auto chat = pattern(QStringLiteral(
        R"((?:仅|只)(?:需|要)?(?:在|用)?(?:对话|聊天|消息)(?:框)?(?:里|中)?(?:显示|发|给|提供|回复|输出|回答|展示|说)|)"
        R"((?:不要|请勿|禁止|不需要|别)(?:生成|创建|写入|保存|写|导出)(?:任何)?文件|\b(?:chat only|only in chat|no files?)\b)"));
    return text.contains(chat);
}

inline QString instructionText(const QString& shadow) {
    static const auto paths = pattern(QStringLiteral(
        R"((?:@output[/\\]|[a-z]:[/\\]|(?:^|[\s=:：])(?:[^，。；,;\s/\\]*[/\\]))[^，。；,;\s]*|「[^」]*」)"));
    return QString(shadow).replace(paths, " ").simplified();
}

inline bool documentAllowed(const QString& text, bool rewrite = false) {
    static const auto excluded = pattern(QStringLiteral(
        R"(转述|引用|(?:示例|模板|例如|比如)\s*[:：]|)"
        R"((?:不要|不用|无需|不需要|请勿|禁止|暂不|不允许|(?<!分|区|类|识)别|不能|不可)[^，。；,;]{0,24}(?:导出|保存|生成)|)"
        R"(命令行|脚本导出|表格文件|幻灯|电子书|压缩包|图片格式|纯文本|)"
        R"(\b(?:don't|do not|never|command line)\b|)"
        R"(\b(?:pdf|docx?|xlsx?|pptx?|csv|zip|epub|excel|word|png|jpe?g|svg|mermaid|markdown|md)\b)"));
    static const auto ambiguous = pattern(QStringLiteral(
        R"(如何|怎么|为什么|是否|源代码|源码|开发(?:个|一|功能)|)"
        R"(\b(?:how (?:can|do|could|would|to|should)|why|implement|develop|plugin|feature|source code)\b)"));
    return !text.contains(excluded) && (rewrite || !text.contains(ambiguous));
}

// Navigation is a format hint for a requested deliverable, never a grant
// to implement a feature. Its subject, content and arrangement are user data.
inline bool interactive(const QString& shadow, TaskIntent::detail::Goal goal) {
    using TaskIntent::detail::Goal;
    if (goal != Goal::Unknown && goal != Goal::Ordinary && goal != Goal::Explore) return false;
    const auto text = instructionText(shadow);
    static const auto navigation = pattern(QStringLiteral(
        R"(点进|点开|点击|单击|双击|可点|可交互|交互式|跳转|\b(?:click(?:able|ing)?|interactive|drill[ -]?down)\b)"));
    static const auto creation = pattern(QStringLiteral(
        R"((?:给我|想要|需要|画|绘制|做|设计一|生成|制作|创建|整理成|提供|输出|出一[份张个])[^，。；,;！？!?]{0,48}(?:图|表|册|页面|网页|目录|指南|文档|报告|手册|时间线|清单|看板)|)"
        R"(\b(?:draw|make|create|produce|prepare|generate|give me|show me|i want|i need|i'd like)\b[^,;.!?]{0,72}\b(?:graph|diagram|map|flowchart|guide|document|page|chart|report|catalog|timeline|dashboard|manual)\b)"));
    static const auto conflict = pattern(QStringLiteral(
        R"((?:看一下|查看|分析|检查|修改|讨论|讲解|解释)(?:已有的?|现有的?)|)"
        R"(^(?:示例|例如)|静态|(?:不要|不用|无需|请勿|不需要|禁止|不允许|不可|不能)[^，。；,;]{0,16}(?:给我|画|做|点击|点开|交互|跳转)|控件|插件|功能|按钮|)"
        R"(\b(?:example|static|non-interactive|button|explain|discuss|widget)\b)"));
    return text.contains(navigation) && text.contains(creation) && !chatOnly(text) &&
           !text.contains(conflict) && documentAllowed(text);
}

inline bool outputFeature(const QString& clause) {
    // Keep destination names out of feature detection. "导出表" and "导出项"
    // are binary metadata, but "导出表格" and "导出项目清单" request files.
    static const auto feature = pattern(QStringLiteral(
        R"((?:导出|保存|输出)[^到至为成/\\]{0,12}(?:功能|逻辑|接口(?!文档|列表|清单|说明)|按钮|菜单|模块|实现|流程|异常|报错|失败|问题)|)"
        R"((?:新增|添加|实现|开发|修改|修复|重构|排查|优化).{0,20}(?:保存|导出|输出)|)"
        R"(\b(?:implement|develop|add|fix|debug|refactor|modify)\b.{0,32}\b(?:export|save|output)\b|)"
        R"(\b(?:export|save|output) (?:feature|button|logic|functionality|function|api|module|menu|error|bug|code)\b)"));
    return clause.contains(feature);
}

inline bool delivery(const QString& clause) {
    if (outputFeature(clause)) return false;
    static const auto design = pattern(QStringLiteral(
        R"((?:^|然后|接着|再|并|请|帮我|给我|我要你|我需要你|麻烦你|要求你)\s*(?:出(?!错|现)|写|撰写|做|给我|准备|生成|提供|制作|整理|输出|创建|我(?:想要|需要)一份))"
        R"((?!示例|例子|现有|已有).{0,36}?(?:策划案|策划书|(?:html?|网页|markdown)\s*方案)(?!的|中|里|有|和|模板))"));
    static const auto noDesign = pattern(QStringLiteral(
        R"((?:不要|不用|无需|不需要|请勿|别|禁止|暂不|不允许|不必).{0,20}(?:策划案|策划书))"));
    if (clause.contains(design) && !clause.contains(noDesign)) return true;
    static const auto output = pattern(QStringLiteral(
        R"(导出(?!表(?!格)|符号|函数|项(?!目)|的)|保存(?!的|过的)|另存|存放到|写入(?:文件|输出目录|\s*[/\\.\x{e000}]|\s*[a-z]:)|(?:结果|报告|清单|数据|摘要|文档)写入|)"
        R"((?:生成|制作|创建|撰写|整理|写|给我|提供|出具|编制|做|输出(?!目录|文件夹|文件名|路径|位置)).{0,20}(?:报告|文档|清单|周报|表格|图表|图片|压缩包|幻灯片|演示文稿|[.](?:txt|md|csv|pdf|json|xlsx?|docx?|pptx?)\b|pdf|ppt|excel|csv|json)|)"
        R"((?:生成|制作|创建|输出)(?:一个|一份)?(?:文本|数据|日志|结果|csv|json)?文件|)"
        R"(输出(?:到|至|为|在)|(?:写|放|存)(?:到|入|至)(?:文件|目录|[ /\\.\x{e000}]|[a-z]:)|)"
        R"((?<![/\\.-])\b(?:export(?!\s+\w+=)|save)\b(?![/\\]|\.\w)|\b(?:write|create|prepare|make|produce|generate|draft|give me)\b.{0,32}\b(?:reports?|documents?|files?|spreadsheets?|charts?|images?|slides?|presentations?|pdf|csv|docx|xlsx)\b)"));
    // A quantified or inspected artifact is a noun. Keep any separate
    // publication verb, explicit format or destination in the same clause.
    static const auto artifact = pattern(QStringLiteral(
        R"(((?:全部|所有|已有|现有|(?:检查|核对|校验|查看|对比|比较)(?:[\p{L}\p{N}_-]+、)*)\s*)(?:生成|输出)文件(?=[、和与及的]))"));
    static const auto textLimit = pattern(QStringLiteral(
        R"((?:限制|控制|保持)\s*输出(?:在|为|到|至)\s*(?:约|至多|不超过)?\s*)"
        R"([0-9零一二两三四五六七八九十百千万几多]+\s*(?:行|个?字|段|条)(?:以内|以下|左右|内)?$)"));
    auto actions = QString(clause).replace(artifact, QStringLiteral("\\1文件"));
    if (actions.remove(textLimit).contains(output)) return true;
    static const auto build = pattern(QStringLiteral(
        R"(编译|构建|\b(?:build|compile|gcc|clang|g\+\+|cmake|rustc|link)\b)"));
    static const auto redirect = pattern(QStringLiteral(
        R"((?:^|\s)(?:--(?:out|output)(?:-dir|-file)?|-o|-outfile)(?:\s|=|$)|(?:^|\s)>>?\s*\S|\boutput (?:to|into|file)\b)"));
    return !clause.contains(build) && clause.contains(redirect);
}

enum class Kind { Auto, Directory, File, OutputDirectory };
struct Request {
    bool guarded = false;
    bool command = false;
    bool commandDenied = false;
    bool usesDefaultDirectory = false;
    bool outsideProject = false;
    QList<std::pair<Kind, QString>> locations;
};

inline bool operation(const QString& clause) {
    static const auto reference = pattern(QStringLiteral(
        R"(^(?:build|compile|deploy|ctest|pytest|git \w+)(?:[.\\/]| (?:log|script|error|fail|output|command|directory|folder))|)"
        R"(^(?:编译|构建|部署)(?:目录|文件|工具|选项|参数|报告)|(?:如何|怎么|是什么|的用法|的含义|[?？]$))"));
    if (clause.contains(reference)) return false;
    static const auto action = pattern(QStringLiteral(
        R"((?:把|将).{0,24}(?:项目|工程|程序|代码|服务)(?:重新)?(?:编译|构建|部署)|(?:然后|并|接着)(?:编译|构建|部署|运行测试)|)"
        R"((?:执行|运行)(?:构建|编译|部署)(?:及运行)?命令|(?:申请|发出).{0,12}(?:构建|编译)申请|)"
        R"(^(?:请|麻烦)?(?:你)?(?:帮我|给我)?(?:实际|直接|重新|现在|先|再|然后|并|立即|本地|全量|\s)*)"
        R"((?:编译|构建|部署)(?!器|脚本|命令|错误|失败|日志|配置|流程|说明|结果|[./\\])|)"
        R"(^(?:请|麻烦)?(?:帮我)?(?:实际|直接|重新|先|再|然后|并|立即|\s)*(?:(?:运行|执行|跑)(?:一次|一遍|一下|全量|现有|已有|所有|当前|项目的?|回归|单元|集成|\s)*(?:测试|单测|用例|ctest|go test|pytest)|)"
        R"((?:使用|用|在|通过)?(?:系统|原生|本地)?(?:终端|命令行|shell|powershell)(?:中|里)?(?:执行|运行|编译|构建)|(?:执行|运行)(?:以下|这条|下列)?(?:原生|终端|系统)?命令|)"
        R"((?:提交|推送|拉取|合并|切换|回滚)(?:代码|改动|提交|分支|版本|到\s*git)|(?:重启|启动|停止|更新|安装|卸载)(?:系统|服务|软件包|依赖)|维护系统)|)"
        R"(^(?:please )?(?:(?:run|execute) )?(?:git (?:status|log|diff|pull|push|fetch|commit|add|checkout|switch|merge|rebase|restore|branch|tag)|cargo (?:build|test)|cmake --build|npm (?:test|run build)|ctest|pytest|go (?:test|build))\b|)"
        R"(^(?:please )?(?:(?:build|compile|deploy|rebuild|redeploy)(?![./\\]| (?:log|script|error|fail|output|command))|(?:run|execute) (?:the |all |existing |unit |integration |regression )*tests?|)"
        R"((?:use|open) (?:the |a )?(?:terminal|shell|command line) to (?:run|execute)|)"
        R"((?:run|execute) (?:this |the |a )?(?:command|terminal command|shell command)|(?:restart|stop|start) (?:the |a )?(?:system|service)|)"
        R"((?:commit|push|pull) (?:the |my )?(?:changes|code)|(?:update|upgrade) (?:the )?(?:system|os))\b)"));
    return clause.contains(action);
}

inline Request parse(const QString& text, const QString& shadow, bool document) {
    // These are output labels, never a general path search. Inputs and examples
    // in the same message have no authority to select a destination.
    static const auto flag = pattern(QStringLiteral(
        R"((?:^|\s)(?:--(?:out|output)(?:(?<dir>-dir)|(?<file>-file))?|-o|-outfile)(?:=|(?=\s|$)))"));
    static const auto nextOption = pattern(QStringLiteral(R"(\s+--?[a-z])"));
    static const auto directFile = pattern(QStringLiteral(
        R"((?:生成|制作|创建|写出|新建|输出|\b(?:create|generate|write)\b)(?:一份|一个)?(?:名为\s*|\s+|(?=\x{e000})))"
        R"((?<target>\x{e000}+|[^\s\x{e000}]+?\.[a-z0-9]{1,10})(?:的(?:报告|文档|文件|策划案|策划书))?\.?\s*$)"));
    static const auto deliverable = pattern(QStringLiteral(
        R"(\.(?:txt|md|csv|pdf|docx?|pptx?|xlsx?|json|zip|png|jpe?g|svg)["”’'\x60]?$)"));
    static const auto beforeVerb = pattern(QStringLiteral(
        R"(在\s*(?<target>\x{e000}+|[^\s\x{e000}]*[/\\][^\s\x{e000}]*?)\s*(?:目录|文件夹)?[下中里]?\s*(?:生成|制作|保存|导出|创建))"));
    // A directory label can follow a placement verb. Its value starts after
    // the label, even when a quote is adjacent to it. Keep the original offsets.
    static const auto directoryLabel = pattern(QStringLiteral(
        R"((?<![/\\])(?:(?:输出|保存|导出|交付|目标)(?:文件夹|目录)|\b(?:output|destination|delivery) (?:directory|folder)\b))"));
    static const auto placementConstraint = pattern(QStringLiteral(
        R"((?:[仅只](?:能|可|许|准|允许)?|必须|务必|限)(?:位于|[在于到至向])|\b(?:only|must be) (?:in|under|inside|within|to)\b)"));
    static const auto outside = pattern(QStringLiteral(
        R"((?:项目|工程|工作区)根?(?:目录|文件夹|路径)?[以之]?外|\boutside (?:of )?(?:the )?(?:project|workspace)\b)"));
    // A project-wide write prohibition applies across clauses, independently
    // of the destination value. A restriction on one file does not imply it.
    static const auto preserveRoot = pattern(QStringLiteral(
        R"((?:项目|工程|工作区)(?:根目录|目录|根|文件夹)(?:[及和与](?:其|其中)?(?:所有|全部)?(?:文件|内容))?)"
        R"((?:必须|应当?|需|须)?(?:保持(?:原状|不变)|只读)|)"
        R"((?:禁止|严禁|不得|不允许|不要|请勿)(?:改动|修改|写入|更改)(?:项目|工程|工作区)(?:根目录|目录|根|文件夹)?\s*$|)"
        R"(\b(?:project|workspace)(?: root| directory)? (?:must )?(?:remain|stay|be) (?:untouched|unchanged|read[ -]only)\b)"));
    static const auto separator = pattern(QStringLiteral(
        R"(\G(?:\s*(?:设为|为|是|[:：=]|\bis\b)\s*|\s+|(?=\x{e000}|[a-z]:[/\\])))"));
    static const auto directoryEnd = pattern(QStringLiteral(
        R"((?:\s+|(?<=\x{e000}))(?:下|内|中|里)\s*(?:（[^（）]*）|\([^()]*\))?\s*$|)"
        R"((?<=\x{e000})\s*[下内中里]?\s*(?=写入|生成|制作|保存|导出|创建|交付))"));
    static const auto marker = pattern(QStringLiteral(
        R"((?<file>(?:(?:^\s*|输出|导出)文件名(?:称)?|命名|输出文件)(?:为|是|叫|[:：=]|\s+)|(?:^\s*|\boutput )file ?name(?: is|[:=]|\s+)|\b(?:named|called)\s+)|)"
        R"((?<path>(?:输出|保存|导出|目标)(?:文件)?(?:路径|位置)(?:为|是|设为|[:：=]|\s+)|\boutput path(?: is|[:=]|\s+))|)"
        R"((?<redirect>(?:^|\s)>>?\s*)|)"
        R"((?<placement>写入(?:到|至)?|(?:存放|保存|放|写)(?:到|至|在)|放入|存到|存入|存至|\b(?:put|store)\b.{0,96}?\b(?:into|in)(?=\s|$))|)"
        R"((?:导出|另存|保存|生成|制作|输出|存放)(?:[^，。；\r\n/\\\x{e000}]{0,18}?)(?:到|至|为|成)|)"
        R"(\b(?:save|export|write|generate|make|create|prepare|output)\b.{0,96}?\b(?:to|into|as|in)(?=\s|$))"));
    // Free prose has no destination by default. Require the argument itself
    // to start with a path, file name or quote. Keep malformed path syntax
    // for validation rather than silently substituting the project default.
    static const auto pathArgument = pattern(QStringLiteral(
        R"rx(^(?:["“‘'\x60.$%~]|[a-z]:|@output\b|\S*[/\\]|\S+\.[a-z0-9]{1,16}(?=$|[\s、])))rx"));
    static const auto identifier = pattern(QStringLiteral(R"(^[\p{L}\p{N}_-]+$)"));
    static const auto clauses = pattern(QStringLiteral(R"([^，。；,;\r\n！!]+)"));
    static const auto questionEnd = pattern(QStringLiteral(R"([？?：:])"));
    static const auto example = pattern(QStringLiteral(
        R"((?:例如|比如|示例|样例|模板|转述|引用|原文|他提到|\b(?:for example|example|template|quoted text)\b)\s*[:：]|^(?:转述|引用|原文|示例|模板|他说|她说|the example|the template))"));
    static const auto noCommand = pattern(QStringLiteral(
        R"((?:禁止|不要|请勿|别|无需|不允许).{0,8}(?:命令|终端|执行|运行|编译|构建|部署)|)"
        R"(\b(?:do not|don't|never|without) (?:use|using|run|running|execute|executing|build|compile|deploy)\b)"));
    // Only a complete, narrowly scoped restriction can be removed. Keep all
    // independent command bans, including ambiguous prohibitions on reruns.
    static const auto scopedRestriction = pattern(QStringLiteral(
        R"((?:禁止|不要|请勿|别|无需|不允许)\s*(?:(?:变更|更改|修改|调整|设置)脚本执行策略|)"
        R"((?:使用|用)?脚本执行策略(?:变更|更改|修改|调整|设置)|)"
        R"((?:重复|反复|多次)(?:发起|提交|启动|调用|执行|运行)?(?:相同的?|同样的?|同一[个项条次]?)(?:命令|编译|构建|部署))(?=\s*(?:[，。；,;！!]|$)))"));
    Request result;
    result.commandDenied = QString(shadow).remove(scopedRestriction).contains(noCommand);
    if (chatOnly(shadow)) return result;
    bool preserveProject = false;
    auto matches = clauses.globalMatch(shadow);
    while (matches.hasNext()) {
        const auto match = matches.next();
        auto clause = match.captured();
        auto part = clause.trimmed();
        if (part.isEmpty() || part.contains(example)) continue;
        preserveProject |= part.contains(preserveRoot);
        // Mask only a question preceding a separate delivery instruction.
        // Keep offsets and never truncate a destination at '?' or a drive colon.
        const auto split = clause.indexOf(questionEnd);
        if (split > 0 && TaskIntent::detail::reasonQuestion(part.toLower()) &&
            !TaskIntent::explanationOnly(clause) && delivery(clause.mid(split + 1).trimmed())) {
            clause.replace(0, split + 1, QString(split + 1, ' '));
            part = clause.trimmed();
        }
        if (nonInstruction(part)) continue;
        result.command |= operation(part);
        const auto requested = delivery(part);
        result.guarded |= requested;
        // CLI options take precedence over prose. Never mistake "in.csv" or input
        // arguments for an English destination, or include later command options.
        auto flags = flag.globalMatch(clause);
        if (flags.hasNext()) {
            while (flags.hasNext()) {
                const auto opt = flags.next();
                const auto start = opt.capturedEnd();
                const auto next = nextOption.match(clause, start);
                const auto end = next.hasMatch() ? next.capturedStart() : clause.size();
                const auto kind = opt.hasCaptured("dir") ? Kind::OutputDirectory :
                                  opt.hasCaptured("file") ? Kind::File : Kind::Auto;
                result.locations.append({kind, text.mid(match.capturedStart() + start, end - start).trimmed()});
            }
            continue;
        }
        const auto place = marker.match(clause);
        const auto label = directoryLabel.match(clause);
        if (label.hasMatch()) {
            if (outputFeature(part)) continue;
            const bool external = part.contains(outside);
            const bool directed = requested || place.hasCaptured("placement") ||
                                  clause.left(label.capturedStart()).contains(placementConstraint);
            const auto delimiter = separator.match(clause,label.capturedEnd());
            if (delimiter.hasMatch()) {
                const auto start = delimiter.capturedEnd();
                const auto suffix = directoryEnd.match(clause,start);
                const auto end = suffix.hasMatch() ? suffix.capturedStart() : clause.size();
                auto value = text.mid(match.capturedStart() + start,end - start).trimmed();
                if (value.size() > 1 && value.endsWith('.') && !value.endsWith("..")) value.chop(1);
                // A bare identifier needs a field or an actual destination
                // instruction. A noun following a feature name is neither.
                const bool field = clause.left(label.capturedStart()).trimmed().isEmpty() ||
                                   (directed && !delimiter.captured().trimmed().isEmpty());
                if (value.contains(pathArgument) || (field && value.contains(identifier))) {
                    result.outsideProject |= external;
                    result.locations.append({Kind::OutputDirectory,value});
                    continue;
                }
            }
            // A reference to the bound directory can constrain a ticket
            // without choosing a new destination or granting file access.
            if (directed) {
                result.usesDefaultDirectory = true;
                result.outsideProject |= external;
            }
        }
        const auto prefix = beforeVerb.match(clause);
        if (requested && prefix.hasMatch()) {
            result.locations.append({Kind::Directory, text.mid(match.capturedStart() + prefix.capturedStart("target"),
                                                               prefix.capturedLength("target"))});
        }
        const auto direct = directFile.match(clause);
        if (direct.hasMatch()) {
            const auto path = text.mid(match.capturedStart() + direct.capturedStart("target"), direct.capturedLength("target"));
            // A named HTML document is a deliverable. Creating a source
            // page such as "create index.html" remains a project edit.
            static const auto html = pattern(QStringLiteral(R"(\.html?["”’'\x60]?$)"));
            if (path.contains(deliverable) || (requested && path.contains(html))) {
                result.guarded = true;
                result.locations.append({Kind::File, path});
                continue;
            }
        }
        if (!place.hasMatch()) continue;
        const auto kind = place.hasCaptured("file") ? Kind::File : Kind::Auto;
        const auto offset = match.capturedStart() + place.capturedEnd();
        auto value = text.mid(offset, match.capturedEnd() - offset).trimmed();
        if (value.size() > 1 && value.endsWith('.') && !value.endsWith("..")) value.chop(1);
        const bool field = kind != Kind::Auto || place.hasCaptured("path");
        // A path in another clause cannot select the output simply because
        // the message as a whole requests a document.
        if (!requested && !field && !place.hasCaptured("placement") && !place.hasCaptured("redirect")) continue;
        if (!place.hasCaptured("redirect") && !value.contains(pathArgument) &&
            !(field && value.contains(identifier))) continue;
        result.locations.append({kind, value.trimmed()});
    }
    if (result.commandDenied) result.command = false;
    result.guarded |= document && !result.command;
    if (preserveProject && (result.guarded || result.usesDefaultDirectory || !result.locations.isEmpty()))
        result.outsideProject = true;
    return result;
}

inline bool validDirectory(const QString& directory) {
    // Lexical validation only. The writer pins and checks every directory on use.
#ifdef Q_OS_WIN
    static const auto drive = pattern(QStringLiteral("^[a-z]:/"));
    if (!directory.contains(drive)) return false;
    constexpr int prefix = 3;
#else
    if (!directory.startsWith('/') || directory.startsWith("//")) return false;
    constexpr int prefix = 1;
#endif
    const auto relative = directory.mid(prefix);
    return !relative.isEmpty() && relative != "." && TicketPaths::safeRelative(relative) &&
           TicketPaths::allowedName(relative);
}

inline bool addLocation(Kind kind, QString value, const QString& root, QString& directory, QString& file) {
    if (value.isEmpty()) return false;
    const QString opens = QStringLiteral("\"'“‘\x60");
    const QString closes = QStringLiteral("\"'”’\x60");
    const auto quote = opens.indexOf(value.front());
    if (quote >= 0) {
        const auto end = value.indexOf(closes.at(quote), 1);
        if (end < 2) return false;
        const auto suffix = value.mid(end + 1).trimmed();
        if (!suffix.isEmpty()) {
            if (suffix != "目录" && suffix != "目录下" && suffix != "文件夹" && suffix != "下") return false;
            kind = Kind::Directory;
        }
        value = value.mid(1, end - 1);
    } else {
        static const auto ambiguous = pattern(QStringLiteral(R"rx(\s|["“”‘’'\x60、]|或|以及|并且|还是)rx"));
        if (value.contains(ambiguous)) return false;
    }
    value.replace('\\', '/');
    if (value.isEmpty() || value != value.trimmed() || !value.isValidUtf16() || value.startsWith("//") ||
        value.contains('$') || value.contains('%') || value.startsWith('~') || value.contains(QChar(0x60)) ||
        value.contains(';') || value.contains('&') || value.contains('|') || value.split('/').contains("..") ||
        ProjectOutputPath::isReserved(value)) return false;
    if (value.endsWith('/')) {
        if (kind == Kind::File) return false;
        kind = Kind::Directory;
        value.chop(1);
    }
    const bool absolute = QDir::isAbsolutePath(value);
#ifdef Q_OS_WIN
    if (absolute && value.size() >= 3 && value.mid(1,2) == ":/") value[0] = value.at(0).toUpper();
#endif
    const bool projectRelative = !absolute && value.startsWith("./");
    if (projectRelative) value.remove(0,2);
    if (value.isEmpty() || value == "." || (!absolute && !TicketPaths::safeRelative(value))) return false;
    const auto leaf = value.section('/', -1);
    if (kind == Kind::File || (kind != Kind::Directory && leaf.lastIndexOf('.') > 0)) {
        if (!file.isEmpty() || !TicketPaths::safeRelative(leaf) || !TicketPaths::allowedName(leaf)) return false;
        file = leaf;
        if (!value.contains('/') && !projectRelative) return true;
        value = value.contains('/') ? value.left(value.lastIndexOf('/')) : QString{};
        if (projectRelative && value.isEmpty()) value = ".";
        if (value.isEmpty() || value.endsWith(':')) return false;
    }
    if (!directory.isEmpty()) return false;
    directory = absolute ? value : value == "." ? root : QDir(root).filePath(value);
    return validDirectory(directory);
}
} // namespace detail

// Candidate only. The host must independently verify a preceding publication
// in this thread. No path, quoted instruction or tool syntax supplies a grant.
inline bool revisionRequest(const QString& userText, const QString& shadow, TaskIntent::detail::Goal goal) {
    using TaskIntent::detail::Goal;
    if (goal == Goal::ReadOnly || goal == Goal::Verify || goal == Goal::Debug || goal == Goal::Spec)
        return false;
    if (detail::chatOnly(shadow)) return false;
    const auto text = detail::instructionText(shadow);
    // Identify the object and the edit independently across clauses. A complete
    // document, its content and its presentation all use the same route.
    static const auto subject = detail::pattern(QStringLiteral(
        R"(文档|报告|策划案|策划书|网页|页面|[这那上前]一?[份版张]|正文|段落|章节|第[一二三四五六七八九十\d]+[章节页段]|)"
        R"(标题|小节|摘要|插图|表格|页眉|页脚|附录|字号|配色|排版|分栏|(?<!意|地|视|截|企)图(?!标|片|层|像)|)"
        R"(节点(?=[^，。；,;]{0,12}(?:交互|点击|双击|展开|高亮))|(?:点击|点选|单击|双击|选中).{0,8}节点|)"
        R"((?<![./\\])\b(?:html|document|report|page|plan|chapter|section|heading|paragraph|appendix|table|diagram|graph|flowchart|layout)s?\b(?![./\\]\w))"));
    // A quoted example or a path cannot supply the directive. Keep the whole
    // message for restrictions and destinations, including later clauses.
    const bool addressedEdit = TaskIntent::detail::documentRewrite(text);
    if (addressedEdit ? goal != Goal::Rewrite : !text.contains(subject)) return false;
    static const auto restricted = detail::pattern(QStringLiteral(
        R"((?:^|[，。；,;！!])\s*(?:示例|样例|例子)|(?:示例|样例|例子)\s*[:：]|模板|例如|比如|原文|他说|她说|讨论|只说|只讲|静态|不必|别做|不做|先不|先别|)"
        R"((?:不要|不用|无需|不需要|请勿|禁止|暂不|(?<!分|区|类|识)别)[^，。；,;]{0,12}(?:生成|写|保存|导出|文件|文档|网页|图|html)|)"
        R"((?:生成|新建|创建|另写|写)(?:一份|一个)?(?:新|另)[^，。；,;]{0,12}(?:文档|报告|策划案|网页|页面)|)"
        R"(\b(?:new (?:document|report|page|plan)|already (?:edited|updated|changed))\b|)"
        R"((?:只|仅)(?:需|要)?(?:回复|回答|提供|给出)(?:文字|文本|说明|建议)|)"
        R"((?:只|仅)(?:需|要)?(?:在|用)?(?:会话|聊天|消息|对话)(?:框)?(?:里|中|内)|)"
        R"(讲讲|说说|的解释|请问|什么|你建议|合适吗|可行性|保持不变|^(?:请)?(?:解释|分析一下|查看|检查)|)"
        R"(\b(?:quoted|template|static|example:|explain|discuss|should i|can i)\b)"));
    static const auto projectTerms = detail::pattern(QStringLiteral(
        R"(开发|代码|程序|应用|首页|登录页|界面|工作台|编辑器|插件|控件|按钮|组件|功能|重构|接入|接口|编译|部署|(?:执行|运行|跑)(?:全量|单元|回归)?测试|)"
        R"(\b(?:code|app|editor|api|ui|button|refactor|build|deploy)\b)"));
    static const auto question = detail::pattern(QStringLiteral(R"(吗\s*[?？。！!]*$)"));
    static const auto polite = detail::pattern(QStringLiteral("帮我|给我|能否|能不能"));
    if (text.contains(restricted) || (text.contains(question) && !text.contains(polite))) return false;
    if (!addressedEdit && text.contains(projectTerms)) return false;
    static const auto edit = detail::pattern(QStringLiteral(
        R"(调整|修改|改动|改成|改为|改一下|改写|重写|重画|重做|重排|换成|换为|修订|优化|完善|新增|增加|添加|补充|)"
        R"(删掉|删去|移除|替换|润色|精简|扩写|扩充|细化|深化|丰富|充实|加深|美化|我(?:真正|实际)?(?:想要|要|需要)的是|)"
        R"(\b(?:i meant|turn it into|change|move|put|expand|revise|rewrite|redesign|rearrange|adjust|update|edit|add|remove|replace|improve|shorten)\b)"));
    static const auto placement = detail::pattern(QStringLiteral(
        R"((?:放[在到至]?|移到|挪到|移至|展示在|分成)(?=(?:(?:屏幕|页面)的?)?[左右上下])|)"
        R"((?:^|[，。；,;])\s*(?:[左右上下](?:侧|边|栏|方)(?:放|显示|展示)|(?:点击|选中|单击|双击).{0,18}(?:显示|展开|切换|打开))|)"
        R"((?:再|更|写得|做得)(?:详细|细致|精细|具体|系统)(?:一?点|一?些)|写清楚)"));
    static const auto noEdit = detail::pattern(
        QStringLiteral(R"((?:(?:不要|不用|无需|不需要|请勿|禁止|暂不|(?<!分|区|类|识)别)[^，。；,;]{0,12}|已(?:经)?)(?:%1|%2))")
            .arg(edit.pattern(), placement.pattern()));
    if (text.contains(noEdit) || (!addressedEdit && !text.contains(edit) && !text.contains(placement))) return false;
    // A named project file can also have a title or layout. Inspect the
    // original target before masking paths, without vetoing citations elsewhere.
    static const auto fileEdit = detail::pattern(QStringLiteral(
        R"rx((?:%1|编辑|改|把|将|在|\b(?:modify|in)\b)\s*(?:一下|下)?\s*)rx"
        R"rx((?:["“‘'\x60][^"”’'\x60\r\n]+|[^\s，。；,;]+)\.(?!(?:html?|md|markdown|txt|rst)\b)[a-z][a-z0-9]{0,15}\b)rx")
        .arg(edit.pattern()));
    if (userText.contains(fileEdit)) return false;
    return detail::documentAllowed(text, addressedEdit);
}

inline Plan destination(const detail::Request& request, const QString& projectRoot, const QString& projectDefault) {
    Plan result{request.guarded, projectDefault, {}, {}};
    QString directory;
    for (const auto& [kind, value] : request.locations) {
        // A normal command can name its output directory. An input file,
        // compiler -o argument or prose example cannot select its scratch.
        if (!request.guarded && kind != detail::Kind::OutputDirectory) continue;
        const auto type = kind == detail::Kind::OutputDirectory ? detail::Kind::Directory : kind;
        if (!detail::addLocation(type, value, projectRoot, directory, result.fileName))
            return {request.guarded, {}, {}, QStringLiteral("无法确认唯一安全的输出位置。请指定一个绝对路径或项目相对路径，含空格的路径请加引号。")};
    }
    if (!directory.isEmpty()) result.directory = directory;
    // A configured default may change. An explicit placement constraint
    // still applies when the same ticket is checked against the new default.
    if (request.outsideProject) {
#ifdef Q_OS_WIN
        const bool inside = ProjectFileAccess::within(projectRoot.toCaseFolded(),result.directory.toCaseFolded());
#else
        const bool inside = ProjectFileAccess::within(projectRoot,result.directory);
#endif
        if (inside) return {request.guarded, {}, {}, QStringLiteral("此任务要求在项目外输出，请核对输出目录。")};
    }
    if (!request.guarded && directory.isEmpty()) return result;
    if (!QDir::isAbsolutePath(result.directory) || result.directory.startsWith("//"))
        return {true, {}, {}, QStringLiteral("项目未设置有效的输出目录。")};
    return result;
}

// Only an explicit terminal instruction qualifies. A summary or another
// requested action must still reach the model after the publication.
inline bool pathOnlyReply(const QString& request) {
    static const auto pathOnly = detail::pattern(QStringLiteral(
        R"((?:^|[。！!；;，,\n])\s*(?:(?:收到成功路径|成功保存|保存成功|完成|发布成功)后)?(?:请)?(?:仅|只)(?:回复|返回|输出)(?:完整|最终)?(?:文件|输出)?路径(?:[，,]\s*(?:勿|不要)在聊天中粘贴正文)?[。.!！]?\s*$)"));
    return request.contains(pathOnly);
}

// Called after a verified publication. Don't stop a turn that also asks
// for a reply or another action.
inline bool receiptOnly(const QString& request, bool document) {
    if (pathOnlyReply(request)) return true;
    if (!document) return false;
    static const auto additional = detail::pattern(QStringLiteral(
        R"((?:[，。；,;！!\n]|然后|另外|另请|并且?|接着|同时|还要|还请|再|之后|完成后|保存后))"
        R"((?:再|请|顺便|帮我|给我|向我|你|也|单独|简单|简要|详细|额外|提供|给出|附上|一份|一个|\s)*)"
        R"((?:在?(?:聊天|对话|消息)|总结|摘要|说明|解释|概括|分析|告诉我|回复|回答|汇报|列出|讲解|讲讲|对比|比较|)"
        R"(继续|验证|检查|测试|运行|执行|编译|提交|发送|另存|导出|生成|创建|写一)|)"
        R"(\b(?:in (?:the )?chat|summari[sz]e|explain|describe|tell me|respond|reply|give me a summary|provide a summary)\b|)"
        R"(\b(?:also|and|then|afterwards)\s+(?:please\s+)?(?:run|check|verify|test|send|list|compare|export|write|create|generate|review|analy[sz]e)\b)"));
    return !detail::masked(request).contains(additional);
}

// Restrict only an already-authorized long text deliverable. Binary and
// command-based exports may need a converter and must keep export_command.
inline bool textDocument(const QString& name);
inline bool longDocument(const QString& text, const QString& fileName, bool interactive) {
    if (!fileName.isEmpty() && !textDocument(fileName)) return false;
    static const auto htmlFile = detail::pattern(QStringLiteral(R"(\.html?$)"));
    if (interactive) return fileName.isEmpty() || fileName.contains(htmlFile);
    static const auto other = detail::pattern(QStringLiteral(
        R"(命令|脚本|压缩包|表格|幻灯|演示文稿|电子书|(?:pdf|docx?|xlsx?|pptx?|csv|zip|epub|excel|word|python|powershell|shell|terminal|command|script)(?![a-z]))"));
    if (text.contains(other)) return false;
    static const auto document = detail::pattern(QStringLiteral(
        R"(策划案|策划书|文档|报告|方案|\b(?:design|report|document|plan)s?\b)"));
    // A requested HTML document normally includes markup and styles; users
    // need not specify "full" or know the tool's chunking protocol.
    static const auto html = detail::pattern(QStringLiteral(R"(html?|网页)"));
    static const auto brief = detail::pattern(QStringLiteral(
        R"(简短|简要|短篇|一句话|一段话|摘要|简版|精简版|简报|\b(?:short|brief|concise|summary|one paragraph)\b)"));
    if (text.contains(document) && !text.contains(brief) &&
        (fileName.isEmpty() ? text.contains(html) : fileName.contains(htmlFile))) return true;
    static const auto longForm = detail::pattern(QStringLiteral(
        R"(完整|详细|长篇|全文|全量|分章|分节|\b(?:complete|detailed|comprehensive|full|long)\b)"));
    static const auto format = detail::pattern(QStringLiteral(R"(html?|markdown|纯文本|\.md\b|\.txt\b)"));
    return text.contains(document) && text.contains(longForm) &&
           (!fileName.isEmpty() || text.contains(format) || text.contains(QStringLiteral("策划")));
}

// Store only a verified leaf between turns. The current request must independently
// authorize publication, and the project selects the directory again each time.
inline bool textDocument(const QString& name) {
    static const auto text = detail::pattern(QStringLiteral(R"(\.(?:html?|md|markdown|txt|rst)$)"));
    return name.contains(text) && !name.contains('/') && !name.contains('\\');
}

// Live completions and restored tool results use the same proof of publication.
// A draft receipt or a path mentioned in conversation cannot select a document.
inline QString publishedDocument(const QString& path, const QJsonObject& receipt) {
    if (!receipt["ok"].toBool() || receipt["status"] != "added" || receipt["staged"].toBool() ||
        receipt["path"] != path) return {};
    const auto file = ProjectOutputPath::relative(path);
    const auto saved = QDir::fromNativeSeparators(receipt["output_path"].toString());
    if (!textDocument(file) || !QDir::isAbsolutePath(saved) || saved.startsWith("//") || saved.section('/', -1) != file) return {};
    return file;
}

// The request is interpreted once. Tool registration and execution consume
// these decisions and independently verify the current workspace permissions.
struct DocumentPlan {
    Plan destination;
    QString suggestedName, workflow;
    bool revision = false, interactive = false;
    bool hostBound = false, partsRequired = false, pathOnly = false;
    bool readOnly = false, projectCommands = false, verificationOnly = false;

    bool usesPriorDocument() const { return revision || interactive; }
};

// Decide whether an earlier publication could affect this request without
// inventing a source name, a destination or a write grant.
inline bool mayUsePriorDocument(const QString& request) {
    if (TaskIntent::verificationOnly(request)) return false;
    const auto shadow = detail::masked(request);
    const auto goal = TaskIntent::detail::detect(request);
    return (revisionRequest(request,shadow,goal) || detail::interactive(shadow,goal)) &&
           !detail::parse(request,shadow,true).command;
}

inline DocumentPlan planDocument(const QString& request, const QString& root, const QString& directory,
                                 const QString& previous) {
    DocumentPlan result;
    const auto shadow = detail::masked(request);
    const auto goal = TaskIntent::detail::detect(request);
    result.readOnly = goal == TaskIntent::detail::Goal::ReadOnly;
    result.workflow = TaskIntent::detail::mode(goal);
    result.verificationOnly = TaskIntent::verificationOnly(request);
    if (result.verificationOnly) {
        result.readOnly = true;
        return result;
    }
    if (result.readOnly) {
        result.destination.directory = directory;
        return result;
    }
    const bool revise = textDocument(previous) && revisionRequest(request,shadow,goal);
    const bool create = !revise && detail::interactive(shadow,goal);
    const auto parsed = detail::parse(request,shadow,revise || create);
    const bool revision = revise && !parsed.command;
    const bool interactive = create && !parsed.command;
    // Operation words distinguish a command from a document request. Only
    // the host's current session and sandbox policy can grant execution.
    result.projectCommands = !request.trimmed().isEmpty() && !result.readOnly && !parsed.guarded && !parsed.commandDenied;
    result.destination = destination(parsed,root,directory);
    const auto& plan = result.destination;
    if (!plan.guarded || !plan.error.isEmpty() || (!plan.fileName.isEmpty() && !textDocument(plan.fileName)))
        return result;
    result.revision = revision;
    result.interactive = interactive;
    if (plan.fileName.isEmpty()) {
        if (revision) result.suggestedName = previous;
        else if (interactive) result.suggestedName = QStringLiteral("文档.html");
    }
    result.partsRequired = revision || longDocument(shadow,plan.fileName,interactive);
    result.hostBound = result.partsRequired && (!result.suggestedName.isEmpty() || !plan.fileName.isEmpty());
    result.pathOnly = result.partsRequired && receiptOnly(request,result.usesPriorDocument());
    return result;
}

// Only the requested format and intended result belong here. The relay
// describes the actual wire schema and checkpoint once, from the bound menu.
inline QString publicationInstructions(const QString& name, bool revision) {
    QString rules;
    if (revision)
        rules += QStringLiteral(
            "Revise the last successfully published document using the latest user change request. "
            "On continuation use the unfinished request. Preserve unaffected content. ");
    if (name.endsWith(".html", Qt::CaseInsensitive) || name.endsWith(".htm", Qt::CaseInsensitive))
        rules += QStringLiteral(
            "Produce self-contained offline HTML in the user's language. Check navigation, "
            "responsive layout and readability before publishing. ");
    return rules;
}
} // namespace OutputIntent
