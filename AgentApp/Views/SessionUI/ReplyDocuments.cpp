#include "ReplyDocuments.h"
#include "../../Modules/Shared/ProjectFileAccess.h"
#include "../../Modules/Shared/ProjectOutputPath.h"
#include <QSet>
#include <QStringTokenizer>
#include <QUrl>

namespace {
#ifdef Q_OS_WIN
constexpr auto pathCase = Qt::CaseInsensitive;
constexpr int rootLength = 3;
bool localRoot(QStringView path) {
    return path.size() >= 3 && path[0].unicode() < 128 && path[0].isLetter()
        && path[1] == ':' && path[2] == '/' && (path.size() == 3 || path[3] != '/');
}
#else
constexpr auto pathCase = Qt::CaseSensitive;
constexpr int rootLength = 1;
bool localRoot(QStringView path) {
    return path.startsWith('/') && !path.startsWith(u"//");
}
#endif

QString linkPath(QString target) {
    static const QRegularExpression destination(QStringLiteral(
        R"rx(^(?:<([^>]+)>|(\S+))(?:\s+(?:"[^"]*"|'[^']*'))?$)rx"));
    const auto link = destination.match(target.trimmed());
    if (!link.hasMatch()) return {};
    target = link.captured(link.hasCaptured(1) ? 1 : 2).section('#', 0, 0);
    static const QRegularExpression badEscape(QStringLiteral("%(?![0-9a-fA-F]{2})"));
    if (target.contains(badEscape)) return {};
    target = QUrl::fromPercentEncoding(target.toUtf8());
#ifdef Q_OS_WIN
    if (target.startsWith('/') && localRoot(QStringView(target).sliced(1))) target.remove(0, 1);
#endif
    return target;
}

QString resolve(QString path, const QString& root) {
    // Check the spelling before QDir can remove a Windows device prefix.
    path.replace('\\', '/');
    if (path.isEmpty() || path.size() > 4096 || path.endsWith('/') || path.endsWith('.')
        || path.contains(QChar::ReplacementCharacter))
        return {};
    if (path.contains("/../")) {
        // Validate even components that cleanPath would discard.
        static const QRegularExpression parent(QStringLiteral(R"((?<=/)\.\.(?=/))"));
        auto parts = path.mid(localRoot(path) ? rootLength : 0);
        if (!ProjectFileAccess::validRelative(parts.replace(parent, "."))) return {};
    }
    if (!localRoot(path)) {
        if (!localRoot(root) || path.startsWith('/') || path.contains(':') || ProjectOutputPath::isReserved(path)) return {};
        const auto slash = path.indexOf('/');
        // Do not interpret host names or shell options as project directories.
        const auto first = path.left(slash);
        if (first.startsWith('-') || first.startsWith('~') || first.startsWith('$')
            || first.contains('=') || first.contains('%')
            || (slash >= 0 && first != "." && first.contains('.'))) return {};
        path = QDir::cleanPath(path);
        if (path == "." || path == ".." || path.startsWith("../") || ProjectOutputPath::isReserved(path)) return {};
        path = root + '/' + path;
    }
    path = QDir::cleanPath(path);
    return IsLocalReplyDocument(path) ? path : QString{};
}
} // namespace

bool IsReplyTextDocument(const QString& path) {
    static const QSet<QString> text{"md", "markdown", "txt", "csv", "tsv", "json"};
    return path.contains('.') && text.contains(path.section('.', -1).toLower());
}

bool IsLocalReplyDocument(const QString& absolutePath) {
    auto path = absolutePath;
    path.replace('\\', '/');
    return localRoot(path) && path.size() > rootLength && !path.endsWith('/')
        && !path.contains(QChar::ReplacementCharacter)
        && path == QDir::cleanPath(path) && ProjectFileAccess::validRelative(path.mid(rootLength));
}

// Collapse a path-only receipt into the card. Never hide commentary or a link label.
bool IsReplyDocumentOnly(const QString& text, const QString& resolvedPath) {
    auto literal = text.trimmed();
    if (literal.size() >= 2 && literal.startsWith('`') && literal.endsWith('`'))
        literal = literal.mid(1, literal.size() - 2);
    literal.replace('\\', '/');
    return IsLocalReplyDocument(literal) &&
           literal.compare(QString(resolvedPath).replace('\\', '/'), pathCase) == 0;
}

QStringList ReplyDocumentPaths(const QString& text, const QString& projectRoot) {
    // Match entire links, code spans and quoted paths before inspecting bare words.
    // This keeps labels and substrings of rejected URLs or commands out of the results.
    static const QRegularExpression tokens(QStringLiteral(
        R"rx(!?\[[^\[\]]*+\](?:\(([^()]*+(?:\([^()]*+\)[^()]*+)*+)\))?)rx"
        R"rx(|`([^`]*+)`|"([^"]*+)"|'([^']*+)'|“([^“”]*+)”|‘([^‘’]*+)’)rx"
        R"rx(|[^\s，、。；：（）【】“‘`"\[]++)rx"), QRegularExpression::UseUnicodePropertiesOption);
    static const QRegularExpression command(QStringLiteral(
        R"(^(?:[-*+]\s+)?(?:[$&>]|PS [^>]*>|[\w./\\-]+\s+--?\w|)"
        R"((?:[a-z]+-[a-z]+|cat|type|start|open|git|python3?|cmd|pwsh|powershell|echo|more|less|bash|sh|node)(?:\.exe)?\s|)"
        R"((?:(?:const|let|var|export)\s+)?\w+\s*=|(?:[a-z]:[/\\]|/).*?\.(?:exe|cmd|bat|ps1|sh)\s|)"
        R"([/\\]{2}|[a-z][a-z0-9+.-]*://|(?:javascript|data|file):))"),
        QRegularExpression::CaseInsensitiveOption);
    // A local path by itself or a labelled deliverable can have any suffix, or none.
    // In normal prose require a path-shaped reference rather than treating every
    // word, code identifier or sentence as a project file.
    static const QRegularExpression bullet(QStringLiteral(R"(^(?:[-*+]|\d+[.)、])\s+)"));
    static const QRegularExpression delivery(QStringLiteral(
        R"((?:(?:生成|交付|导出|输出|完整|结果|下载|附件|相关|最终|成品|保存|提供|报告|文件|产物|文档|资源))"
        R"((?:的)?(?:文件|报告|交付物|产物|附件|文档|路径|地址|链接|结果)?(?:已生成|已导出|已保存|已交付)?\s*(?:[：:]|(?:到|在|至|为)了?\s*[：:]?)|)"
        R"((?:下载(?:文件)?|附件|已生成|已导出|已保存|已交付|完整文件|生成文件)\s+|)"
        R"(\b(?:download|attachments?|artifacts?|output|files?|saved|exported|generated)(?: files?)?\s*(?:[:：]|(?: to| as| at)\s+)|\bdownload\s+)\s*)"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression reference(QStringLiteral(
        R"((?:目录|文件夹|源文件|源码|引用|示例|例如|已检查|查看了|读取了|修改了|未生成|生成失败|保存失败|没有生成|未保存)|)"
        R"(\b(?:directory|folder|source code|example|reference|inspected|modified|failed)\b)"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression separator(QStringLiteral(
        R"rx([，；。、\x60"'“”‘’\[\]]|[,;]\s|\.[a-zA-Z0-9]+\s| && )rx"));
    static const QRegularExpression pathStart(QStringLiteral(R"rx([\x60"'“‘\[/\\]|[a-zA-Z]:(?=[/\\]))rx"));
    static const QRegularExpression sourceLine(QStringLiteral("#L[0-9]+"));
    // A plain, extensionless name needs a file label. For instance,
    // "结果：通过" is a status update, while "附件：README" is a file.
    static const QRegularExpression fileLabel(QStringLiteral(
        R"(文件|附件|下载|交付物|路径|产物|\b(?:files?|artifacts?|attachments?|download)\b)"),
        QRegularExpression::CaseInsensitiveOption);
    const auto root = QString(projectRoot).replace('\\', '/');
    QStringList paths;
    QSet<QString> seen;
    const auto append = [&](const QString& path) {
        if (path.isEmpty()) return;
        const auto key = pathCase == Qt::CaseInsensitive ? path.toCaseFolded() : path;
        if (seen.contains(key)) return;
        seen.insert(key);
        paths.append(path);
    };
    QStringView fence;
    bool deliveryList = false;
    for (auto raw : QStringTokenizer(text, u'\n')) {
        auto line = raw.trimmed();
        if (line.startsWith(u"```") || line.startsWith(u"~~~")) {
            qsizetype end = 3;
            while (end < line.size() && line[end] == line[0]) ++end;
            if (fence.isEmpty()) fence = line.left(end);
            else if (line.startsWith(fence) && end == line.size()) fence = {};
            continue;
        }
        if (!fence.isEmpty() || line.isEmpty() || raw.startsWith(u"    ") || raw.startsWith(u'\t')) continue;
        const auto list = bullet.matchView(line);
        if (list.hasMatch()) line = line.sliced(list.capturedEnd());
        else deliveryList = false;
        if (command.matchView(line).hasMatch()) continue;
        const auto marker = pathStart.matchView(line);
        const auto prefix = marker.hasMatch() ? line.left(marker.capturedStart()) : line;
        if (reference.matchView(prefix).hasMatch()) continue;
        const auto label = delivery.matchView(prefix);
        const bool labelled = label.hasMatch() || deliveryList;
        const bool namedFile = deliveryList || (label.hasMatch() && fileLabel.matchView(label.capturedView()).hasMatch());
        if (label.hasMatch()) {
            line = line.sliced(label.capturedEnd()).trimmed();
            if (line.isEmpty()) { deliveryList = namedFile; continue; }
            if (command.matchView(line).hasMatch()) continue;
        }
        // A host receipt is a whole absolute path, including any spaces.
        // Do not split a directory name and resolve its tail against the project.
        if (line.size() <= 4096 && !separator.matchView(line).hasMatch()) {
            const auto literal = line.toString().replace('\\', '/');
            if (localRoot(literal) || namedFile || (labelled && (literal.contains('/') || literal.contains('.')))) {
                append(resolve(literal, root));
                continue;
            }
        }
        auto matches = tokens.globalMatchView(line);
        while (matches.hasNext()) {
            const auto match = matches.next();
            const auto span = match.capturedView();
            if (!match.hasCaptured(1) && (span.startsWith('[') || span.startsWith(u"!["))) continue;
            const auto start = match.capturedStart();
            if (start && QStringView(u"/\\:=?&#%`\"“‘").contains(line[start - 1])) continue;
            const int group = match.lastCapturedIndex();
            auto value = match.captured(group);
            if (group == 1) {
                if (!labelled && sourceLine.match(value).hasMatch()) continue;
                value = linkPath(value);
            }
            if (group == 0) {
                if (value.endsWith('.') || value.endsWith(',') || value.endsWith(';')) value.chop(1);
                if (value.startsWith("**") && value.endsWith("**")) value = value.mid(2, value.size() - 4);
                if (value.startsWith('(') && value.endsWith(')')) value = value.mid(1, value.size() - 2);
            }
            if (command.match(value).hasMatch()) continue;
            value.replace('\\', '/');
            const bool standalone = span.size() == line.size();
            const bool pathLike = value.contains('/') || value.contains('.');
            if (group != 1 && !localRoot(value) && !(labelled && (group != 0 || (standalone && (namedFile || pathLike)))) &&
                !(standalone && pathLike && (group != 0 || value.contains('/')))) continue;
            append(resolve(value, root));
        }
    }
    return paths;
}
