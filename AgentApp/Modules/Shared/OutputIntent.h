#pragma once

#include "ProjectOutputPath.h"
#include <QDir>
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
    return result;
}

inline bool nonInstruction(const QString& clause) {
    static const auto skip = pattern(QStringLiteral(
        R"(例如|比如|示例[：:]|样例[：:]|如何|怎么|为什么|是什么|讨论|讲解|解释|介绍|(?:请勿|不要|不用|无需|禁止|别|不需要|暂不|不允许|不)(?:再|实际|(?:把|将).{0,24}?)?(?:导出|保存|生成|写入|输出|执行|编译|运行|部署|提交|修改|改动|写文件|放到|存到)|)"
        R"(\b(?:how (?:do|can|to|should)|why|what is|explain|discuss|describe|example:|for example|don't|do not|never|without|no (?:file )?(?:writes?|changes?|edits?))\b)"));
    return clause.contains(skip);
}

inline bool delivery(const QString& clause, bool allowDesign) {
    // Keep destination names out of feature detection. "导出表" and "导出项"
    // are binary metadata, but "导出表格" and "导出项目清单" request files.
    static const auto feature = pattern(QStringLiteral(
        R"((?:导出|保存|输出)[^到至为成/\\]{0,12}(?:功能|逻辑|接口(?!文档|列表|清单|说明)|按钮|菜单|模块|实现|流程|异常|报错|失败|问题)|)"
        R"((?:新增|添加|实现|开发|修改|修复|重构|排查|优化).{0,20}(?:保存|导出|输出)|)"
        R"(\b(?:implement|develop|add|fix|debug|refactor|modify)\b.{0,32}\b(?:export|save|output)\b|)"
        R"(\b(?:export|save|output) (?:feature|button|logic|functionality|function|api|module|menu|error|bug|code)\b)"));
    if (clause.contains(feature)) return false;
    static const auto design = pattern(QStringLiteral(
        R"((?:^|然后|接着|再|并|请|帮我|给我|我要你|我需要你|麻烦你|要求你)\s*(?:出(?!错|现)|写|撰写|做|给我|准备|生成|提供|制作|整理|输出|创建|我(?:想要|需要)一份))"
        R"((?!示例|例子|现有|已有).{0,36}?(?:策划案|策划书)(?!的|中|里|有|和|模板))"));
    static const auto noDesign = pattern(QStringLiteral(
        R"((?:不要|不用|无需|不需要|请勿|别|禁止|暂不|不允许|不必).{0,20}(?:策划案|策划书))"));
    if (allowDesign && clause.contains(design) && !clause.contains(noDesign)) return true;
    static const auto output = pattern(QStringLiteral(
        R"(导出(?!表(?!格)|符号|函数|项(?!目)|的)|保存(?!的|过的)|另存|存放到|写入(?:文件|输出目录|\s*[/\\.\x{e000}]|\s*[a-z]:)|(?:结果|报告|清单|数据|摘要|文档)写入|)"
        R"((?:生成|制作|创建|撰写|整理|写|给我|提供|出具|编制|做|输出).{0,20}(?:报告|文档|清单|周报|表格|图表|图片|压缩包|幻灯片|演示文稿|[.](?:txt|md|csv|pdf|json|xlsx?|docx?|pptx?)\b|pdf|ppt|excel|csv|json)|)"
        R"((?:生成|制作|创建|输出)(?:一个|一份)?(?:文本|数据|日志|结果|csv|json)?文件|)"
        R"(输出(?:到|至|为|在)|(?:写|放|存)(?:到|入|至)(?:文件|目录|[ /\\.\x{e000}]|[a-z]:)|)"
        R"((?<![/\\.-])\b(?:export(?!\s+\w+=)|save)\b(?![/\\]|\.\w)|\b(?:write|create|prepare|make|produce|generate|draft|give me)\b.{0,32}\b(?:reports?|documents?|files?|spreadsheets?|charts?|images?|slides?|presentations?|pdf|csv|docx|xlsx)\b)"));
    if (clause.contains(output)) return true;
    static const auto build = pattern(QStringLiteral(
        R"(编译|构建|\b(?:build|compile|gcc|clang|g\+\+|cmake|rustc|link)\b)"));
    static const auto redirect = pattern(QStringLiteral(
        R"((?:^|\s)(?:--(?:out|output)(?:-dir|-file)?|-o|-outfile)(?:\s|=|$)|(?:^|\s)>>?\s*\S|\boutput (?:to|into|file)\b)"));
    return !clause.contains(build) && clause.contains(redirect);
}

enum class Kind { Auto, As, Directory, File };
struct Request {
    bool guarded = false;
    bool command = false;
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

inline Request parse(const QString& text) {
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
    static const auto marker = pattern(QStringLiteral(
        R"((?<dir>(?:输出|保存|导出|目标)(?:文件夹|目录)(?:为|是|设为|[:：=]|\s+)|\b(?:output|destination) (?:directory|folder)(?: is|[:=]|\s+))|)"
        R"((?<file>(?:(?:^|\s|输出|导出)文件名(?:称)?|命名|输出文件)(?:为|是|叫|[:：=]|\s+)|(?:^|\boutput )file ?name(?: is|[:=]|\s+)|\b(?:named|called)\s+)|)"
        R"((?:输出|保存|导出|目标)(?:文件)?(?:路径|位置)(?:为|是|设为|[:：=]|\s+)|\boutput path(?: is|[:=]|\s+)|)"
        R"((?:^|\s)>>?\s*|写入(?:到|至)?|)"
        R"((?:导出|另存|保存|生成|制作|输出|存放)(?:[^，。；\r\n/\\\x{e000}]{0,18}?)(?:到|至|为|成|在)|(?:放|存|写)(?:到|入|至|在)|)"
        R"(\b(?:save|export|write|generate|make|create|prepare|output|put|store)\b.{0,96}?\b(?:to|into|as|in)(?=\s|$))"));
    static const auto clauses = pattern(QStringLiteral(R"([^，。；,;\r\n！!]+)"));
    static const auto example = pattern(QStringLiteral(
        R"((?:例如|比如|示例|样例|模板|转述|引用|原文|他提到|\b(?:for example|example|template|quoted text)\b)\s*[:：]|^(?:转述|引用|原文|示例|模板|他说|她说|the example|the template))"));
    static const auto noCommand = pattern(QStringLiteral(
        R"((?:禁止|不要|请勿|别|无需|不允许).{0,8}(?:命令|终端|执行|运行|编译|构建|部署)|)"
        R"(\b(?:do not|don't|never|without) (?:use|using|run|running|execute|executing|build|compile|deploy)\b)"));
    const auto shadow = masked(text);
    static const auto chatOnly = pattern(QStringLiteral(
        R"((?:仅|只)(?:需|要)?(?:在|用)?(?:对话|聊天|消息)(?:框)?(?:里|中)?(?:显示|发|给|提供|回复|输出|回答|展示|说)|)"
        R"((?:不要|请勿|禁止|不需要|别)(?:生成|创建|写入|保存|写|导出)(?:任何)?文件|\b(?:chat only|in chat only|no files?)\b)"));
    const bool allowDesign = !shadow.contains(chatOnly);
    auto matches = clauses.globalMatch(shadow);
    Request result;
    while (matches.hasNext()) {
        const auto match = matches.next();
        const auto part = match.captured().trimmed();
        if (part.isEmpty() || nonInstruction(part) || part.contains(example)) continue;
        result.command |= operation(part);
        const auto requested = delivery(part, allowDesign);
        result.guarded |= requested;
        const auto clause = match.captured();
        // CLI options take precedence over prose. Never mistake "in.csv" or input
        // arguments for an English destination, or include later command options.
        auto flags = flag.globalMatch(clause);
        if (flags.hasNext()) {
            while (flags.hasNext()) {
                const auto opt = flags.next();
                const auto start = opt.capturedEnd();
                const auto next = nextOption.match(clause, start);
                const auto end = next.hasMatch() ? next.capturedStart() : clause.size();
                const auto kind = opt.hasCaptured("dir") ? Kind::Directory :
                                  opt.hasCaptured("file") ? Kind::File : Kind::Auto;
                result.locations.append({kind, text.mid(match.capturedStart() + start, end - start).trimmed()});
            }
            continue;
        }
        const auto prefix = beforeVerb.match(clause);
        if (prefix.hasMatch()) {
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
        const auto place = marker.match(clause);
        if (!place.hasMatch()) continue;
        const auto kind = place.hasCaptured("dir") ? Kind::Directory :
                          place.hasCaptured("file") ? Kind::File :
                          (place.captured().endsWith("为") || place.captured().endsWith("成") ||
                           place.captured().endsWith(" as", Qt::CaseInsensitive)) ? Kind::As : Kind::Auto;
        const auto offset = match.capturedStart() + place.capturedEnd();
        auto value = text.mid(offset, match.capturedEnd() - offset).trimmed();
        if (value.endsWith('.') && !value.endsWith("..")) value.chop(1);
        result.locations.append({kind, value.trimmed()});
    }
    if (shadow.contains(noCommand)) result.command = false;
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
    static const auto generic = pattern(QStringLiteral(
        R"(^(?:(?:用户指定的?|项目设置的?|项目的?|配置的?|默认的?)?(?:输出目录|默认目录|文件夹)|(?:一份|一个)?(?:报告|文档|文件)|)"
        R"((?:the |an? )?(?:default (?:output )?(?:directory|folder)|report|document|file)|)"
        R"((?:an? )?(?:csv|json|markdown|html?|pdf|word|excel|txt|png|xlsx?|docx?|pptx?)\s*(?:格式|文件|文档|format|file)?)$)"));
    if ((kind == Kind::Auto || kind == Kind::As) && value.contains(generic)) return true;
    if (value.isEmpty()) return false;
    // "Export as a Chinese report" specifies content, not a subdirectory.
    static const auto description = pattern(QStringLiteral(R"(^[\p{L}\p{N} _-]+$)"));
    if (kind == Kind::As && value.contains(description)) return true;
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
        static const auto vague = pattern(QStringLiteral(
            R"(\s|[“”‘’'\x60]|(?:桌面|下载目录|指定目录|指定位置|指定路径|另一个目录|当前目录|自定义目录|其他目录|任意目录|那里|这里)$|)"
            R"(^(?:desktop|downloads|somewhere|here|there|指定|其他|该目录)$|(?:或|以及|并且|还是|、))"));
        if (value.contains(vague)) return false;
    }
    value.replace('\\', '/');
    if (kind == Kind::As && !value.contains('/') && !value.contains('.') && value.contains(description))
        return true;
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

inline Plan resolve(const QString& userText, const QString& projectRoot, const QString& projectDefault) {
    const auto request = detail::parse(userText);
    Plan result{request.guarded, projectDefault, {}, {}};
    if (!result.guarded) return result;
    QString directory;
    for (const auto& [kind, value] : request.locations) {
        if (!detail::addLocation(kind, value, projectRoot, directory, result.fileName))
            return {true, {}, {}, QStringLiteral("无法确认唯一安全的输出位置。请指定一个本机绝对路径或项目相对路径，含空格的路径请加引号。")};
    }
    if (!directory.isEmpty()) result.directory = directory;
    if (!QDir::isAbsolutePath(result.directory))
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

// Restrict only an already-authorized long text deliverable. Binary and
// command-based exports may need a converter and must keep export_command.
inline bool requiresParts(const QString& userText, const QString& fileName) {
    static const auto textFile = detail::pattern(QStringLiteral(R"(\.(?:html?|md|markdown|txt)$)"));
    if (!fileName.isEmpty() && !fileName.contains(textFile)) return false;
    const auto text = detail::masked(userText);
    static const auto other = detail::pattern(QStringLiteral(
        R"(命令|脚本|压缩包|表格|幻灯|演示文稿|电子书|(?:pdf|docx?|xlsx?|pptx?|csv|zip|epub|excel|word|python|powershell|shell|terminal|command|script)(?![a-z]))"));
    if (text.contains(other)) return false;
    static const auto document = detail::pattern(QStringLiteral(
        R"(策划案|策划书|文档|报告|方案|\b(?:design|report|document|plan)s?\b)"));
    static const auto longForm = detail::pattern(QStringLiteral(
        R"(完整|详细|长篇|全文|全量|分章|分节|\b(?:complete|detailed|comprehensive|full|long)\b)"));
    static const auto format = detail::pattern(QStringLiteral(R"(html?|markdown|纯文本|\.md\b|\.txt\b)"));
    return text.contains(document) && text.contains(longForm) &&
           (!fileName.isEmpty() || text.contains(format) || text.contains(QStringLiteral("策划")));
}

inline bool allowsProjectCommand(const QString& userText) {
    const auto request = detail::parse(userText);
    return !request.guarded && request.command;
}
} // namespace OutputIntent
