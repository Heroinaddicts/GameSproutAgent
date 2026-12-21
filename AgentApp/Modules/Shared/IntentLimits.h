#pragma once

#include "IntentText.h"

namespace TaskIntent::detail {
// A prohibition applies to the action in its clause, including an intervening
// object, quantity or manner. Limit exceptions to a positively identified
// protected input/interface; unknown objects never relax the prohibition.
inline const QString editVerb = QStringLiteral(
    R"((?:修改|改动|更改|更动|编辑|写入|删除|增删|重写|改写|替换|修复|修正|重命名|更新|改[为成好掉下]|改一下|)"
    R"(变更|调整))");

inline const QString createVerb = QStringLiteral(
    R"((?:新增|增加|添加|新建|创建|\b(?:add(?:ing)?|creat(?:e|ing))\b))");

inline QString withoutScopedRestrictions(QString text) {
    // Only a complete, narrowly scoped restriction can be removed. Keep all
    // independent command bans, including ambiguous prohibitions on reruns.
    static const QRegularExpression scopedRestriction(QStringLiteral(
        R"(%1\s*(?:(?:变更|更改|修改|调整|设置)脚本执行策略|)"
        R"((?:使用|用)?脚本执行策略(?:变更|更改|修改|调整|设置)|)"
        R"((?:重复|反复|多次)(?:发起|提交|启动|调用|执行|运行)?(?:相同的?|同样的?|同一[个项条次]?)(?:命令|编译|构建|部署))(?=\s*(?:[，。；,;！!]|$)))").arg(prohibition));
    return text.remove(scopedRestriction);
}

struct Prohibitions {
    bool edits = false;
    bool commands = false;
    bool newFiles = false;
    QString actions;
};

inline Prohibitions prohibitions(const QString& text) {
    static const QRegularExpression negative(QStringLiteral(
        R"((?:%1|不(?=再|做|作|动|改|写|编辑|修|更改|删除|执行|运行|%2)|)"
        R"(\b(?:do not|must not|may not|cannot|don't|don’t|never|without|no)\b))"
        R"((?<scope>(?:(?!\.\s|但是?|\bbut\b)[^，,。；;！!？?\n])*))").arg(prohibition,createVerb));
    static const QRegularExpression edit(QStringLiteral(
        R"(%1|写(?:任何)?文件|(?:改|动|写)\s*(?:任何|任意|源?代码|源码|文件|程序|项目|工程|工作区|\x{e000}|$)|)"
        R"(实现|动手|重构|(?:代码|文件|源码|程序|项目|工程|工作区)(?:的)?变化|)"
        R"(\b(?:changes?|changing|modifications?|modify|modifying|edits?|editing|writes?|writing|fix|fixing|delete|deleting)\b)").arg(editVerb));
    static const QRegularExpression command(QStringLiteral(
        R"((?:运行|执行|使用|调用|跑)[^，,。；;！!？?\n]*(?:终端|命令|工具|构建|编译|测试|单测|用例|验证|ctest|go test)|)"
        R"(\b(?:run|execute|use|running|executing|using) .*\b(?:commands?|terminal|shell|tests?|scripts?|ctest|go test)\b)"));
    static const QRegularExpression create(createVerb);
    static const QRegularExpression file(QStringLiteral(
        R"(文件|目录|\x{e000}|\.[a-z0-9]{1,12}\b|\b(?:files?|folders?|director(?:y|ies))\b)"));
    static const QRegularExpression newFiles(QStringLiteral(R"(^\s*new (?:files?|folders?|directories)\b)"));
    Prohibitions result;
    const auto restrictions = withoutScopedRestrictions(text);
    result.actions = restrictions;
    auto matches = negative.globalMatch(restrictions);
    while (matches.hasNext()) {
        const auto match = matches.next();
        const auto clause = match.capturedView("scope");
        result.edits |= clause.contains(edit);
        result.commands |= clause.contains(command);
        // A forbidden creation cannot become a positive implementation verb.
        // Keep the object separate: adding a dependency is not adding a file.
        if (clause.contains(create) || clause.contains(newFiles)) {
            result.newFiles |= clause.contains(file);
            result.actions.replace(match.capturedStart(),match.capturedLength(),QString(match.capturedLength(),' '));
        }
    }
    return result;
}

// Test modifiers describe which tests to run. For an explicit "only run",
// require both the verb and a test object in the same clause, rather than a
// fixed list of all possible project, directory and suite names.
struct TestDirective {
    bool run = false;
    bool exclusive = false;
    bool denied = false;
};

inline TestDirective testDirective(const QString& text) {
    static const QString oneObject = QStringLiteral(
        R"((?:并[发行]|[^，,。；;！!？?\n并])*?(?:测试|验证|单测|用例|回归|验收|ctest|go test)(?!环境|框架|账号|账户|工具|目录|文件|脚本|按钮|功能|文档|说明|报告|覆盖率))");
    static const QString only = QStringLiteral(R"((?:只|仅)(?:需要|允许|可以|能|需|要|限)?\s*)");
    static const QRegularExpression verify(QStringLiteral(
        R"((?<onlyFirst>%1)?[把将]%2\s*(?:再|重新|再次)?(?:运行|执行|跑)(?:一次|一遍|一下)?(?=[，,。；;！!？?\s]|$)|)"
        R"((?<restricted>%1)(?:对(?:并[发行]|[^，,。；;！!？?\n并])*?)?(?:运行|执行|跑|做|进行)%2|)"
        R"((?:(?<direct>%1)|运行|执行|跑|独立)(?:一次|一遍|一下|(?:本|该|当前|这个)?(?:项目|工程|模块)的?|现有的?|已有的?|全部的?|所有的?|全量|回归|单元|自动化|集成|独立|\s)*)"
        R"((?:测试|验证|单测|用例|回归|验收|ctest|go test)(?!环境|框架|账号|账户|工具|目录|文件|脚本|按钮|功能)|)"
        R"(\b(?:(?<only>only |just )?(?:run|execute|rerun) (?:the |this |current |project(?:['’]s)? |existing |all |of |unit |regression |integration )*(?:tests?|test suite|ctest|go test)|independent(?:ly)? (?:tests?|testing|verify|validate|verification)|(?<testOnly>test(?:ing)? only)|go test)\b)").arg(only,oneObject));
    static const QRegularExpression negated(QStringLiteral(
        R"((?:%1|不)(?:再|直接|实际|真的|去)?\s*$|)"
        R"(\b(?:not|don't|don’t|never|without|cannot|can't|can’t)(?: actually| directly)?\s*$)").arg(prohibition));
    TestDirective result;
    auto matches = verify.globalMatch(text);
    while (matches.hasNext()) {
        const auto match = matches.next();
        if (QStringView(text).left(match.capturedStart()).right(48).contains(negated)) {
            result.denied = true;
            break;
        }
        result.run = true;
        result.exclusive |= match.hasCaptured("restricted") || match.hasCaptured("onlyFirst") ||
                            match.hasCaptured("direct") || match.hasCaptured("only") || match.hasCaptured("testOnly");
    }
    return result;
}
} // namespace TaskIntent::detail
