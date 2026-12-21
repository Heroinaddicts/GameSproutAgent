#pragma once

#include <QRegularExpression>
#include <QStringList>

namespace TaskIntent::detail {
// Keep a position-preserving mask for paths. For action recognition keep only
// the kind of a quoted file, never the verbs or punctuation inside the quote.
struct IntentText {
    QString shadow;
    QString instructions;
    QStringList clauses;
};

inline QString maskQuotes(QString text, QString* instructions = nullptr) {
    static const QRegularExpression quoted(QStringLiteral(
        R"rx((?m)^[ \t]*>[^\r\n]*|\x60{3}[\s\S]*?(?:\x60{3}|\z)|"[^"\r\n]*"|“[^”\r\n]*”|‘[^’\r\n]*’|「[^」\r\n]*」|)rx"
        R"rx((?<![a-zA-Z])'[^'\r\n]*'(?![a-zA-Z])|\x60[^\x60\r\n]*\x60)rx"));
    static const QRegularExpression extension(QStringLiteral(R"(\.[a-zA-Z0-9]{1,12}\z)"));
    qsizetype offset = 0;
    auto matches = quoted.globalMatch(text);
    while (matches.hasNext()) {
        const auto match = matches.next();
        const auto start = match.capturedStart(), size = match.capturedLength();
        const auto quote = match.capturedView();
        const bool block = quote.startsWith(u"\x60\x60\x60") || quote.trimmed().startsWith('>');
        if (instructions) {
            instructions->append(QStringView(text).sliced(offset,start-offset));
            if (block) instructions->append(' ');
            else {
                const auto suffix = extension.matchView(quote.sliced(1,size-2));
                instructions->append(QChar(0xe000));
                if (suffix.hasMatch()) instructions->append(suffix.capturedView());
            }
            offset = start + size;
        }
        text.replace(start,size,QString(size, block ? QChar(' ') : QChar(0xe000)));
    }
    if (instructions) instructions->append(QStringView(text).sliced(offset));
    return text;
}

// Apply the same negation vocabulary to action, scope and output checks.
// Bare 不 is added only to patterns that require a following verb.
inline const QString prohibition = QStringLiteral(
    R"((?:不要|不用|无需|不需要|禁止|严禁|不得|切勿|请勿|暂不|不可以|不应|不许|不能|不可|不准|不允许|不必|(?<!分|区|类|识)别)\s*)");

inline bool reasonQuestion(const QString& text) {
    static const QRegularExpression reason(QStringLiteral(
        R"(^(?:请问|我想知道|请你?|麻烦你?)?\s*(?:(?:刚才|刚刚|上一?[轮次]|上轮|这次|这个问题|这[个里]?|你|又|是)\s*)*)"
        R"((?:为什么|为何|为啥|怎么回事|什么(?:情况|原因)|原因是什么|怎么又|(?:解释|说明|说说|讲讲)(?:一下)?(?:刚才|上次|上轮|这(?:次|个(?:结果|问题|原因))|原因|为什么|为何))|)"
        R"(^(?:please )?(?:why|what (?:happened|went wrong|caused|(?:is|was) the (?:cause|reason))|explain (?:why|(?:this|that|the) (?:error|failure|issue)))\b)"));
    return text.contains(reason);
}

inline IntentText parseText(const QString& request) {
    IntentText result;
    result.shadow = maskQuotes(request,&result.instructions);
    // Split before folding whitespace. Keep colons in paths and diagnostics.
    static const QRegularExpression separate(QStringLiteral(
        R"([，,。；;！？!?\r\n]+|\.\s+|并(?!发|行)且?|然后|同时|另请|(?=接着)|\b(?:and|then)\s+)"));
    static const QRegularExpression colon(QStringLiteral("[：:]"));
    static const QRegularExpression example(QStringLiteral(
        R"(示例|例如|比如|举例|原文|引文|引用|错误信息|报错信息|\b(?:example|quote|error message)\b)"));
    result.instructions = result.instructions.toLower();
    for (const auto& part : result.instructions.split(separate,Qt::SkipEmptyParts)) {
        auto clause = part.simplified();
        const auto at = clause.indexOf(colon);
        if (at > 0 && reasonQuestion(clause) && !clause.left(at).contains(example)) {
            result.clauses.append(clause.left(at));
            clause = clause.mid(at+1).trimmed();
        }
        if (!clause.isEmpty()) result.clauses.append(clause);
    }
    result.instructions = result.instructions.simplified();
    return result;
}
} // namespace TaskIntent::detail
