#include "DeliverySummary.h"
#include <QRegularExpression>
#include <QStringTokenizer>

namespace {
constexpr qsizetype MaxExcerptLine = 280;
enum class Topic { Other, Conclusion, Check, ThisRun, Limit, Finding, RunDetails, History };

Topic headingTopic(const QString& title) {
    // Match section titles, not mentions of tests or conclusions in arbitrary prose.
    if (title.size() > 48) return Topic::Other;
    static const QRegularExpression conclusions(QStringLiteral(
        R"(^(?:(?:本次|本轮|主要|核心|关键|总体)?(?:结论|发现|总结|摘要)(?:与建议)?|(?:executive )?summary|(?:key |main )?findings|conclusions?(?: and recommendations)?)$)"));
    static const QRegularExpression checks(QStringLiteral(
        R"(^(?:(?:构建与运行|构建|运行|测试)?验证(?:结果|情况|[与和及/／]限制)?|测试结果|verification(?:\s*(?:and|/|&)\s*limitations)?|validation(?: results)?|test results?)$)"));
    static const QRegularExpression current(QStringLiteral(
        R"(^(?:(?:本轮|本次)(?:实际)?(?:执行|验证|测试|运行)(?:结果|情况)?|this run|current run(?: results)?|tests run this time)$)"));
    static const QRegularExpression limits(QStringLiteral(
        R"(^(?:(?:覆盖范围与|已知|本轮|本次)?限制|(?:无法|未能)重跑的原因(?:与证据)?|阻塞点|limitations?|blockers?)$)"));
    static const QRegularExpression findings(QStringLiteral(
        R"(^(?:(?:风险|缺陷|覆盖薄弱点|薄弱|未覆盖面?)(?:与(?:缺陷|覆盖薄弱点|未覆盖面?))?|覆盖缺口|risks?|coverage gaps?)$)"));
    const auto name = title.trimmed().toLower();
    if (conclusions.match(name).hasMatch()) return Topic::Conclusion;
    if (current.match(name).hasMatch()) return Topic::ThisRun;
    if (checks.match(name).hasMatch()) return Topic::Check;
    if (limits.match(name).hasMatch()) return Topic::Limit;
    if (findings.match(name).hasMatch()) return Topic::Finding;
    if (name == QStringLiteral("运行结果") || name == QStringLiteral("实际运行结果")) return Topic::RunDetails;
    if (name.startsWith(QStringLiteral("历史")) || name.startsWith("historical") || name.startsWith("previous run"))
        return Topic::History;
    return Topic::Other;
}

struct Excerpts {
    QStringList conclusions, checks, thisRun, limits, findings, runDetails, plain;

    QString verification() const;
};

QString excerpt(const QStringList& lines) {
    QStringList visible;
    static const QRegularExpression stop(QStringLiteral(R"([。！？；;]|[.!?](?=\s))"));
    for (auto line : lines.first(qMin<qsizetype>(3, lines.size()))) {
        if (line.size() > MaxExcerptLine) {
            const auto end = line.left(MaxExcerptLine).lastIndexOf(stop);
            line = line.left(end >= MaxExcerptLine / 3 ? end + 1 : MaxExcerptLine).trimmed() + QStringLiteral("…");
        }
        visible.append(line);
    }
    return visible.join(u'\n');
}

QString Excerpts::verification() const {
    const auto& evidence = !thisRun.isEmpty() ? thisRun : !checks.isEmpty() ? checks : runDetails;
    static const QRegularExpression sentences(QStringLiteral(R"((?<=。)|(?<=[.!?])\s+)"));
    QStringList selected;
    for (const auto& line : evidence) {
        // Split long prose first, so a later sentence recording an unrun test stays visible.
        if (line.size() > MaxExcerptLine) selected.append(line.split(sentences, Qt::SkipEmptyParts));
        else selected.append(line);
    }
    return excerpt(selected.first(qMin<qsizetype>(limits.isEmpty() ? 3 : 2, selected.size())) + limits);
}

Excerpts parse(const QString& source, bool note) {
    static const QRegularExpression heading(QStringLiteral(R"(^(#{1,6})\s+(.+?)\s*#*$)"));
    static const QRegularExpression marker(QStringLiteral(R"(^(?:[-*+]\s+|\d+(?:\.\d+)*[.)、）]\s*))"));
    static const QRegularExpression sectionNumber(QStringLiteral(R"(^\d+(?:\.\d+)*(?:[.)、）]\s*|\s+))"));
    static const QRegularExpression label(QStringLiteral(R"(^([^:：]{1,35})[:：]\s*(.*)$)"));
    static const QRegularExpression detailSeparator(QStringLiteral("[（(—：:]"));
    static const QRegularExpression bold(QStringLiteral(R"(\*\*(.+?)\*\*)"));
    static const QRegularExpression metadata(QStringLiteral(
        R"(^(?:交付物|交付文件|交付.*报告[:：]|路径说明|报告覆盖验收|报告按验收|验收|文件清单|目录|附件[:：]|deliverables?[:：]|acceptance criteria|requirements$|table of contents|contents$))"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression onlyPath(QStringLiteral(R"(^(?:[^\s/\\]+[/\\])*[^\s/\\]+\.[a-z0-9]{1,10}$)"),
                                             QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression historicalIntro(QStringLiteral(
        R"(不是本轮新执行|并非本轮执行|历史运行(?:记录|结果)|historical (?:runs|results)|results from (?:a )?previous run)"),
        QRegularExpression::CaseInsensitiveOption);

    Excerpts result;
    Topic section = Topic::Other;
    int historyLevel = 0;
    int depth = 0;
    bool inventory = false;
    QString fence;
    for (const auto raw : QStringTokenizer(source, u'\n')) {
        auto line = raw.trimmed().toString();
        if (!fence.isEmpty()) {
            if (line.startsWith(fence) && line.sliced(fence.size()).trimmed().isEmpty()) fence.clear();
            continue;
        }
        if (line.startsWith("```") || line.startsWith("~~~")) {
            qsizetype end = 3;
            while (end < line.size() && line[end] == line[0]) ++end;
            fence = line.left(end);
            continue;
        }
        if (line.isEmpty() || line == "---") continue;
        line.replace(bold, "\\1").remove("`");
        const auto h = heading.match(line);
        if (h.hasMatch()) {
            depth = h.capturedLength(1);
            if (historyLevel && depth <= historyLevel) historyLevel = 0;
            auto title = h.captured(2).remove(sectionNumber);
            section = headingTopic(title);
            if (section == Topic::History) historyLevel = depth;
            inventory = note || metadata.match(title).hasMatch();
            continue;
        }
        if (historyLevel && section != Topic::ThisRun && section != Topic::Limit) continue;
        const bool listItem = marker.match(line).hasMatch();
        line.remove(marker);
        if (line.startsWith('|') || (line.startsWith('[') && line.contains("](#"))) continue;
        if (historicalIntro.match(line).hasMatch() && (section == Topic::RunDetails || section == Topic::Check)) {
            section = Topic::History;
            historyLevel = depth;
            continue;
        }
        if ((note || section == Topic::Other) && metadata.match(line).hasMatch()) {
            inventory = true;
            section = Topic::Other;
            continue;
        }
        Topic topic = section;
        if (note) {
            const auto tag = label.match(line);
            const auto title = tag.hasMatch() ? tag.captured(1) : line;
            const auto tagged = headingTopic(title);
            if (tagged != Topic::Other) {
                section = topic = tagged;
                line = tag.captured(2).trimmed();
            } else if (listItem) {
                // A numbered note can describe findings or an actual run after its item title.
                const auto detail = headingTopic(line.section(detailSeparator, 0, 0));
                if (detail == Topic::Finding) topic = Topic::Finding;
                if (detail == Topic::Check || detail == Topic::RunDetails) topic = Topic::RunDetails;
                if (topic != section) section = Topic::Other;
            }
        }
        if (line.isEmpty() || line.endsWith(u'：') || line.endsWith(':') || onlyPath.match(line).hasMatch()) continue;
        QStringList* destination = nullptr;
        switch (topic) {
        case Topic::Conclusion: destination = &result.conclusions; break;
        case Topic::Check: destination = &result.checks; break;
        case Topic::ThisRun: destination = &result.thisRun; break;
        case Topic::Limit: destination = &result.limits; break;
        case Topic::Finding: destination = &result.findings; break;
        case Topic::RunDetails: destination = &result.runDetails; break;
        case Topic::Other:
            if (!inventory && (note || (!listItem && QStringLiteral("。！？.!?").contains(line.back()))))
                destination = &result.plain;
            break;
        case Topic::History: break;
        }
        if (destination && destination->size() < 3) destination->append(line);
    }
    return result;
}
} // namespace

DeliverySummary SummarizeDelivery(const QString& deliveryNote, const QList<ChangeSetFile>& files) {
    const auto note = parse(deliveryNote, true);
    DeliverySummary summary{excerpt(note.conclusions), {}};
    if (!note.thisRun.isEmpty() || !note.checks.isEmpty() || !note.limits.isEmpty())
        summary.verification = note.verification();
    QString reportExcerpt;
    for (const auto& file : files) {
        if (!summary.conclusions.isEmpty() && !summary.verification.isEmpty()) break;
        if (!file.path.endsWith(".md", Qt::CaseInsensitive) && !file.path.endsWith(".markdown", Qt::CaseInsensitive))
            continue;
        if (file.content.contains('\0') || !file.content.isValidUtf8()) continue;
        const auto report = parse(QString::fromUtf8(file.content), false);
        if (summary.conclusions.isEmpty())
            summary.conclusions = excerpt(report.conclusions.isEmpty() ? report.findings : report.conclusions);
        if (summary.verification.isEmpty()) summary.verification = report.verification();
        if (reportExcerpt.isEmpty() && !report.plain.isEmpty())
            reportExcerpt = QStringLiteral("报告摘录：") + excerpt(report.plain);
    }
    if (summary.conclusions.isEmpty()) summary.conclusions = excerpt(note.findings.isEmpty() ? note.plain : note.findings);
    if (summary.conclusions.isEmpty()) summary.conclusions = reportExcerpt;
    if (summary.verification.isEmpty()) summary.verification = note.verification();
    return summary;
}
