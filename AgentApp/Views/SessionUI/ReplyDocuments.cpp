#include "ReplyDocuments.h"
#include "../../Modules/Shared/ProjectFileAccess.h"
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

QString resolve(QString path, const QString& root, bool plain) {
    // Check the spelling before QDir can remove a Windows device prefix.
    path.replace('\\', '/');
    if (!path.contains('.') || path.size() > 4096 || path.endsWith('/') || path.endsWith('.')
        || path.contains(QChar::ReplacementCharacter))
        return {};
    if (path.contains("/../")) {
        // Validate even components that cleanPath would discard.
        static const QRegularExpression parent(QStringLiteral(R"((?<=/)\.\.(?=/))"));
        auto parts = path.mid(localRoot(path) ? rootLength : 0);
        if (!ProjectFileAccess::validRelative(parts.replace(parent, "."))) return {};
    }
    if (!localRoot(path)) {
        if (!localRoot(root) || path.startsWith('/') || path.contains(':')) return {};
        const auto slash = path.indexOf('/');
        if (plain && slash < 0) return {};
        // Do not interpret host names or shell options as project directories.
        const auto first = path.left(slash);
        if (first.startsWith('-') || first.startsWith('~') || first.contains('=') || first.contains('%')
            || (slash >= 0 && first != "." && first.contains('.'))) return {};
        path = QDir::cleanPath(path);
        if (path == ".." || path.startsWith("../")) return {};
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
    static const QSet<QString> binary{"pdf", "docx", "xlsx", "pptx"};
    auto path = absolutePath;
    path.replace('\\', '/');
    return localRoot(path) && (IsReplyTextDocument(path) || binary.contains(path.section('.', -1).toLower()))
        && path == QDir::cleanPath(path) && ProjectFileAccess::validRelative(path.mid(rootLength));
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
        R"((?:[a-z]+-[a-z]+|cat|type|start|open|git|python3?|cmd|pwsh|powershell|echo|more|less)(?:\.exe)?\s))"),
        QRegularExpression::CaseInsensitiveOption);
    const auto root = QString(projectRoot).replace('\\', '/');
    QStringList paths;
    QSet<QString> seen;
    QStringView fence;
    for (auto raw : QStringTokenizer(text, u'\n')) {
        const auto line = raw.trimmed();
        if (line.startsWith(u"```") || line.startsWith(u"~~~")) {
            qsizetype end = 3;
            while (end < line.size() && line[end] == line[0]) ++end;
            if (fence.isEmpty()) fence = line.left(end);
            else if (line.startsWith(fence) && end == line.size()) fence = {};
            continue;
        }
        if (!fence.isEmpty() || (!line.contains('.') && !line.contains(u"%2e", Qt::CaseInsensitive))
            || raw.startsWith(u"    ") || raw.startsWith(u'\t')
            || command.matchView(line).hasMatch())
            continue;
        auto matches = tokens.globalMatchView(line);
        while (matches.hasNext()) {
            const auto match = matches.next();
            const auto span = match.capturedView();
            if (span.startsWith(u"![") || (!match.hasCaptured(1) && (!span.contains('.') || span.startsWith('['))))
                continue;
            const auto start = match.capturedStart();
            if (start && QStringView(u"/\\:=?&#%`\"“‘").contains(line[start - 1])) continue;
            const int group = match.lastCapturedIndex();
            auto value = match.captured(group);
            if (group == 1) value = linkPath(value);
            if (group == 0) {
                if (value.endsWith('.') || value.endsWith(',') || value.endsWith(';')) value.chop(1);
                if (value.startsWith("**") && value.endsWith("**")) value = value.mid(2, value.size() - 4);
                if (value.startsWith('(') && value.endsWith(')')) value = value.mid(1, value.size() - 2);
            }
            if (command.match(value).hasMatch()) continue;
            const auto path = resolve(value, root, group == 0);
            if (path.isEmpty()) continue;
            const auto key = pathCase == Qt::CaseInsensitive ? path.toCaseFolded() : path;
            if (!seen.contains(key)) {
                seen.insert(key);
                paths.append(path);
            }
        }
    }
    return paths;
}
