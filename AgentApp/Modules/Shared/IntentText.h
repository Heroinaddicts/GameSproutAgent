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
    bool hasExample = false;
};

// Inline examples end with the sentence. A label on its own line introduces
// the following paragraph, including list items and their punctuation.
inline bool maskExamples(QString& shadow) {
    static const QRegularExpression label(QStringLiteral(
        R"((?:示例|例子|例如|比如|举例|样例|原文|引文|引用|错误信息|报错信息|\b(?:examples?|quote|quoted text|error message)))"
        R"([ \t]*[:：][ \t]*(?<block>\r?\n)?)"),QRegularExpression::CaseInsensitiveOption);
    static const QString transition = QStringLiteral(
        R"((?:[，,。！？!?；;\r\n]|\.(?=\s))[ \t]*(?:但是?|不过|而是|实际(?:请|要求|任务)|现在请|\b(?:but|instead|however|actually|now|actual (?:task|request))\b))");
    static const QRegularExpression sentence(QStringLiteral(R"([\r\n。！？!?；;]|\.(?=\s|$)|%1)").arg(transition),
                                             QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression paragraph(QStringLiteral(R"(\r?\n[ \t]*\r?\n|%1)").arg(transition),
                                              QRegularExpression::CaseInsensitiveOption);
    qsizetype from = 0;
    while (from < shadow.size()) {
        const auto marker = label.match(shadow,from);
        if (!marker.hasMatch()) break;
        const auto& end = marker.hasCaptured("block") ? paragraph : sentence;
        const auto boundary = shadow.indexOf(end,marker.capturedEnd());
        from = boundary < 0 ? shadow.size() : boundary;
        const auto length = from - marker.capturedStart();
        shadow.replace(marker.capturedStart(),length,QString(length,' '));
    }
    return from > 0;
}

inline QString maskQuotes(QString text, QString* instructions = nullptr, bool* hasExample = nullptr) {
    static const QRegularExpression quoted(QStringLiteral(
        R"rx((?m)^[ \t]*>[^\r\n]*|\x60{3}[\s\S]*?(?:\x60{3}|\z)|"[^"\r\n]*"|“[^”\r\n]*”|‘[^’\r\n]*’|「[^」\r\n]*」|)rx"
        R"rx((?<![a-zA-Z])'[^'\r\n]*'(?![a-zA-Z])|\x60[^\x60\r\n]*\x60)rx"));
    static const QRegularExpression extension(QStringLiteral(R"(\.[a-zA-Z0-9]{1,12}\z)"));
    auto matches = quoted.globalMatch(text);
    auto paths = matches;
    // Keep quoted lines non-blank until example paragraphs have been delimited.
    while (matches.hasNext()) {
        const auto match = matches.next();
        text.replace(match.capturedStart(),match.capturedLength(),QString(match.capturedLength(),QChar(0xe000)));
    }
    const bool examples = maskExamples(text);
    if (hasExample) *hasExample = examples;
    qsizetype offset = 0;
    while (paths.hasNext()) {
        const auto match = paths.next();
        const auto start = match.capturedStart(), size = match.capturedLength();
        const auto quote = match.capturedView();
        if (quote.startsWith(u"\x60\x60\x60") || quote.trimmed().startsWith('>')) {
            text.replace(start,size,QString(size,' '));
            continue;
        }
        if (!instructions || text.at(start) != QChar(0xe000)) continue;
        instructions->append(QStringView(text).sliced(offset,start-offset));
        const auto suffix = extension.matchView(quote.sliced(1,size-2));
        instructions->append(QChar(0xe000));
        if (suffix.hasMatch()) instructions->append(suffix.capturedView());
        offset = start + size;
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
        R"((?:为什么|为何|为啥|怎么回事|什么(?:情况|原因)|原因是什么|怎么又|(?:只|仅)(?:需|要)?(?:给出|解释|说明)原因|(?:解释|说明|说说|讲讲)(?:一下)?(?:刚才|上次|上轮|这(?:次|个(?:结果|问题|原因))|原因|为什么|为何))|)"
        R"(^(?:please )?(?:why|what (?:happened|went wrong|caused|(?:is|was) the (?:cause|reason))|explain (?:why|(?:this|that|the) (?:error|failure|issue)))\b)"));
    return text.contains(reason);
}

inline IntentText parseText(const QString& request) {
    IntentText result;
    result.shadow = maskQuotes(request,&result.instructions,&result.hasExample);
    // Split before folding whitespace. Keep colons in paths and diagnostics.
    static const QRegularExpression separate(QStringLiteral(
        R"([，,。；;！？!?\r\n]+|\.\s+|并(?!发|行)且?|然后|同时|另请|(?=接着)|\b(?:and|then)\s+)"));
    static const QRegularExpression colon(QStringLiteral("[：:]"));
    result.instructions = result.instructions.toLower();
    for (const auto& part : result.instructions.split(separate,Qt::SkipEmptyParts)) {
        auto clause = part.simplified();
        const auto at = clause.indexOf(colon);
        if (at > 0 && reasonQuestion(clause)) {
            result.clauses.append(clause.left(at));
            clause = clause.mid(at+1).trimmed();
        }
        if (!clause.isEmpty()) result.clauses.append(clause);
    }
    result.instructions = result.instructions.simplified();
    return result;
}
} // namespace TaskIntent::detail
