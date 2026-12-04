#include "ProjectReadTools.h"

#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QQueue>
#include <QRegularExpression>
#include <QStringConverter>
#include <algorithm>
#include <cmath>
#include <limits>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <io.h>
#endif

namespace ProjectReadTools {
namespace {
constexpr int MaxFileBytes = 8 * 1024 * 1024;
constexpr int MaxSearchBytes = 64 * 1024 * 1024;
constexpr int MaxEntries = 30000;
constexpr int MaxOffset = std::numeric_limits<int>::max() - 200;
constexpr int MaxOutput = 16000;
constexpr int MaxLine = 600;

Result fail(const QString& reason) { return {false, reason}; }
Result stopped() { return fail(QStringLiteral("工具调用已取消。")); }

QJsonObject text(const QString& description) {
    return {{"type", "string"}, {"description", description}};
}
QJsonObject integer(int min, int max) {
    return {{"type", "integer"}, {"minimum", min}, {"maximum", max}};
}
QJsonObject tool(const QString& name, const QString& description, const QJsonObject& props, QJsonArray required) {
    return {{"name", name}, {"description", description},
            {"inputSchema", QJsonObject{{"type", "object"}, {"properties", props}, {"required", required},
                                        {"additionalProperties", false}}}};
}

bool within(const QString& root, const QString& path) {
    const auto prefix = root.endsWith('/') ? root : root + '/';
    return path == root || path.startsWith(prefix);
}

bool isLink(const QFileInfo& info) {
#ifdef Q_OS_WIN
    const auto name = QDir::toNativeSeparators(info.absoluteFilePath());
    const DWORD attrs = GetFileAttributesW(reinterpret_cast<LPCWSTR>(name.utf16()));
    return (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) || info.isSymLink();
#else
    return info.isSymLink();
#endif
}

#ifdef Q_OS_WIN
QString handlePath(HANDLE handle) {
    if (!handle || handle == INVALID_HANDLE_VALUE) return {};
    const DWORD size = GetFinalPathNameByHandleW(handle, nullptr, 0, FILE_NAME_NORMALIZED);
    if (!size) return {};
    std::wstring buffer(size, L'\0');
    const DWORD written = GetFinalPathNameByHandleW(handle, buffer.data(), size, FILE_NAME_NORMALIZED);
    if (!written || written >= size) return {};
    auto path = QDir::fromNativeSeparators(QString::fromWCharArray(buffer.data(), written));
    if (path.startsWith("//?/UNC/")) return "//" + path.mid(8);
    if (path.startsWith("//?/")) path.remove(0, 4);
    return path;
}
#endif

// Keep the enumerated directory in place on Windows and verify the opened target.
class Directory {
public:
    explicit Directory(const QString& path) {
#ifdef Q_OS_WIN
        const auto name = QDir::toNativeSeparators(path);
        handle_ = CreateFileW(reinterpret_cast<LPCWSTR>(name.utf16()), FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        resolved = handlePath(handle_);
#else
        resolved = QFileInfo(path).canonicalFilePath();
#endif
    }
    ~Directory() {
#ifdef Q_OS_WIN
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
#endif
    }
    Directory(const Directory&) = delete;
    Directory& operator=(const Directory&) = delete;
    QString resolved;
private:
#ifdef Q_OS_WIN
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#endif
};

bool validRelative(QString path) {
    if (path.isEmpty() || path.size() > 4096) return false;
    path.replace('\\', '/');
    if (path.startsWith('/') || path.contains(QChar::Null)) return false;
    static const QRegularExpression invalid(QStringLiteral(R"([<>:"|?*\x00-\x1f])"));
    static const QRegularExpression device(
        QStringLiteral(R"(^(CON|PRN|AUX|NUL|CONIN\$|CONOUT\$|CLOCK\$|(COM|LPT)[0-9¹²³])\s*(\.|$))"),
        QRegularExpression::CaseInsensitiveOption);
    for (const auto& part : path.split('/')) {
        if (part.isEmpty() || part == ".") continue;
        if (part.endsWith('.') || part.endsWith(' ') || part.contains(invalid) || part.contains(device)) return false;
    }
    return true;
}

QString resolve(const QString& root, QString path) {
    if (!validRelative(path)) return {};
    path.replace('\\', '/');
    auto current = root;
    for (const auto& part : path.split('/', Qt::SkipEmptyParts)) {
        if (part == ".") continue;
        QFileInfo next(QDir(current).filePath(part));
        if (isLink(next) || !next.exists()) return {};
        current = next.absoluteFilePath();
    }
    return current;
}

int number(const QJsonObject& args, const QString& key, int fallback, int minimum, int maximum) {
    if (!args.contains(key)) return fallback;
    const auto raw = args.value(key);
    const double n = raw.toDouble(-1);
    if (!raw.isDouble() || n < minimum || n > maximum || n != std::floor(n)) return -1;
    return static_cast<int>(n);
}

// search and read share text decoding, resource limits and the final opened-file check.
Result loadText(const QString& root, const QString& path, const std::atomic_bool& cancel, QString& content,
                int& bytesRead, int budget) {
    if (!QFileInfo(path).isFile()) return fail(QStringLiteral("路径不是普通文件。"));
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return fail(QStringLiteral("无法打开文件：") + file.errorString());
#ifdef Q_OS_WIN
    const auto resolved = handlePath(reinterpret_cast<HANDLE>(_get_osfhandle(file.handle())));
#elif defined(Q_OS_LINUX)
    const auto resolved = QFileInfo(QStringLiteral("/proc/self/fd/%1").arg(file.handle())).canonicalFilePath();
#else
    const auto resolved = QFileInfo(path).canonicalFilePath();
#endif
    if (!within(root, resolved)) return fail(QStringLiteral("打开的文件不在当前项目内。"));
    const int cap = std::min(MaxFileBytes, budget);
    if (file.size() > cap) return fail(QStringLiteral("超过本次文本读取的大小上限。"));
    QByteArray buffer;
    while (!file.atEnd()) {
        if (cancel.load()) return stopped();
        auto block = file.read(64 * 1024);
        if (block.isNull() && file.error() != QFile::NoError) return fail(file.errorString());
        if (block.isEmpty()) break;
        bytesRead += static_cast<int>(block.size());
        if (buffer.size() + block.size() > cap) return fail(QStringLiteral("文件超过读取上限。"));
        buffer += block;
    }
    const auto encoding = QStringConverter::encodingForData(buffer).value_or(QStringConverter::Utf8);
    QStringDecoder decoder(encoding, QStringConverter::Flag::Stateless);
    content = decoder(buffer);
    if (decoder.hasError()) return fail(QStringLiteral("文件不是有效的 UTF 文本。"));
    for (const auto c : content) {
        if (c.unicode() < 32 && c != '\n' && c != '\r' && c != '\t' && c != '\f')
            return fail(QStringLiteral("跳过二进制文件。"));
    }
    return {true, {}};
}

QString excerpt(QStringView line, qsizetype match = 0) {
    if (line.size() <= MaxLine) return line.toString();
    const qsizetype start = std::clamp(match - 64, qsizetype(0), line.size() - MaxLine);
    return (start ? QStringLiteral("…") : QString()) + line.sliced(start, MaxLine).toString()
         + (start + MaxLine < line.size() ? QStringLiteral("…") : QString());
}

template<typename F>
void eachLine(const QString& content, const std::atomic_bool& cancel, F visit) {
    const QStringView data(content);
    qsizetype start = 0;
    int number = 1;
    while (start < data.size() && !cancel.load()) {
        auto end = data.indexOf('\n', start);
        if (end == -1) end = data.size();
        auto line = data.sliced(start, end - start);
        if (line.endsWith('\r')) line.chop(1);
        if (!visit(number++, line)) break;
        start = end + 1;
    }
}

Result read(const QString& root, const QString& path, const QJsonObject& args, const std::atomic_bool& cancel) {
    const int start = number(args, "start_line", 1, 1, MaxFileBytes);
    const int count = number(args, "line_count", 80, 1, 200);
    if (start < 0 || count < 0) return fail(QStringLiteral("start_line 或 line_count 超出范围。"));
    QString content;
    int bytes = 0;
    const auto loaded = loadText(root, path, cancel, content, bytes, MaxFileBytes);
    if (!loaded.success) return loaded;
    QString output;
    bool more = false;
    const auto relative = QDir(root).relativeFilePath(path);
    int hits = 0;
    eachLine(content, cancel, [&](int n, QStringView line) {
        if (n < start) return true;
        const auto row = relative + ':' + QString::number(n) + ": " + excerpt(line) + '\n';
        if (hits >= count || output.size() + row.size() > MaxOutput) { more = true; return false; }
        output += row;
        ++hits;
        return true;
    });
    if (cancel.load()) return stopped();
    if (more) output += QStringLiteral("结果已截断。下一页 start_line=%1。").arg(start + hits);
    if (output.isEmpty()) output = QStringLiteral("所选行范围没有内容。");
    return {true, output};
}

constexpr auto Entries = QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System;

Result list(const QString& root, const QString& path, const QJsonObject& args, const std::atomic_bool& cancel) {
    const int offset = number(args, "offset", 0, 0, MaxOffset);
    const int limit = number(args, "limit", 80, 1, 200);
    if (offset < 0 || limit < 0) return fail(QStringLiteral("offset 或 limit 超出范围。"));
    if (!QFileInfo(path).isDir() || !QFileInfo(path).isReadable()) return fail(QStringLiteral("路径不是可读目录。"));
    Directory dir(path);
    if (!within(root, dir.resolved)) return fail(QStringLiteral("项目目录无法访问。"));
    QDirIterator entries(dir.resolved, Entries);
    int skipped = 0, emitted = 0;
    QString output;
    while (entries.hasNext()) {
        if (cancel.load()) return stopped();
        const auto item = entries.nextFileInfo();
        if (skipped++ < offset) continue;
        QString row = QDir(root).relativeFilePath(item.absoluteFilePath());
        if (isLink(item)) row += QStringLiteral(" [链接，跳过目标]");
        else if (item.isDir()) row += '/';
        if (emitted == limit || output.size() + row.size() > MaxOutput) {
            output += QStringLiteral("结果已截断。下一页 offset=%1。").arg(offset + emitted);
            break;
        }
        output += row + '\n';
        ++emitted;
    }
    if (output.isEmpty()) output = QStringLiteral("此页没有目录条目。");
    return {true, output};
}

bool omitSubtree(const QString& name) {
    return name == ".git" || name == "node_modules" || name == "__pycache__";
}

Result search(const QString& root, const QString& path, const QJsonObject& args, const std::atomic_bool& cancel) {
    const QString query = args.value("query").toString();
    const int limit = number(args, "limit", 30, 1, 100);
    if (query.isEmpty() || query.size() > 512 || query.contains('\n') || query.contains('\r') || limit < 0)
        return fail(QStringLiteral("query 应为 1–512 字的单行文本，limit 为 1–100。"));
    QString output;
    int hits = 0, entriesSeen = 0, bytes = 0, ignored = 0;
    bool truncated = false;
    auto searchFile = [&](const QString& file) -> Result {
        QString content;
        auto result = loadText(root, file, cancel, content, bytes, MaxSearchBytes - bytes);
        if (!result.success) { ++ignored; return result; }
        const auto relative = QDir(root).relativeFilePath(file);
        eachLine(content, cancel, [&](int n, QStringView line) {
            const auto match = line.indexOf(query, 0, Qt::CaseInsensitive);
            if (match < 0) return true;
            const auto row = relative + ':' + QString::number(n) + ": " + excerpt(line, match) + '\n';
            if (output.size() + row.size() > MaxOutput) { truncated = true; return false; }
            output += row;
            ++hits;
            if (hits >= limit) truncated = true;
            return !truncated;
        });
        return {true, {}};
    };
    if (QFileInfo(path).isFile()) {
        const auto result = searchFile(path);
        if (!result.success) return result;
    } else if (QFileInfo(path).isDir()) {
        QQueue<QString> pending;
        pending.enqueue(path);
        while (!pending.isEmpty() && !truncated && !cancel.load()) {
            const auto next = pending.dequeue();
            Directory directory(next);
            if (!within(root, directory.resolved) || !QFileInfo(next).isReadable()) {
                if (next == path) return fail(QStringLiteral("项目目录无法读取。"));
                ++ignored;
                continue;
            }
            QDirIterator entries(directory.resolved, Entries);
            while (entries.hasNext() && !truncated && !cancel.load()) {
                if (++entriesSeen > MaxEntries || bytes >= MaxSearchBytes) { truncated = true; break; }
                const auto item = entries.nextFileInfo();
                if (!validRelative(item.fileName()) || isLink(item)) { ++ignored; continue; }
                if (item.isDir()) {
                    if (!omitSubtree(item.fileName())) pending.enqueue(item.absoluteFilePath());
                    else ++ignored;
                } else if (item.isFile()) {
                    searchFile(item.absoluteFilePath());
                }
            }
        }
    } else return fail(QStringLiteral("搜索目标不是目录或普通文件。"));
    if (cancel.load()) return stopped();
    if (!hits) output += QStringLiteral("在已检查的文本中没有匹配。\n");
    if (truncated) output += QStringLiteral("达到搜索或输出上限，请缩小 path 或细化 query。\n");
    if (ignored) output += QStringLiteral("跳过 %1 个链接、忽略目录或不可读文本。").arg(ignored);
    return {true, output};
}
}

QJsonArray Definitions() {
    const auto path = text("Path relative to the selected project root. Use . for the root.");
    return {
        tool("list_directory", "List one directory of the current project. Use returned relative paths for further calls.",
             {{"path", path}, {"offset", integer(0, MaxOffset)}, {"limit", integer(1, 200)}}, {}),
        tool("search_text", "Find a literal, case-insensitive string in project text files. Returns path:line matches. "
             "Recursive search skips .git, node_modules, __pycache__, links and files over 8 MiB; narrow path to search more.",
             {{"query", text("Literal single-line search text.")}, {"path", path}, {"limit", integer(1, 100)}}, {"query"}),
        tool("read_file", "Read numbered lines from a UTF text file in this project (up to 8 MiB). Line numbers start at 1.",
             {{"path", path}, {"start_line", integer(1, MaxFileBytes)}, {"line_count", integer(1, 200)}}, {"path"})
    };
}

Result Execute(const QString& projectRoot, const QString& name, const QJsonObject& args, const std::atomic_bool& cancel) {
    if (cancel.load()) return stopped();
    static const auto specs = Definitions();
    QJsonObject properties;
    for (const auto& spec : specs) {
        const auto def = spec.toObject();
        if (def.value("name").toString() == name) {
            properties = def.value("inputSchema").toObject().value("properties").toObject();
            break;
        }
    }
    if (properties.isEmpty()) return fail(QStringLiteral("未注册的项目工具。"));
    for (auto it = args.constBegin(); it != args.constEnd(); ++it) {
        if (!properties.contains(it.key())) return fail(QStringLiteral("包含未知的工具参数。"));
    }
    if (projectRoot.isEmpty() || !QDir::isAbsolutePath(projectRoot) || !QFileInfo(projectRoot).isDir())
        return fail(QStringLiteral("会话未绑定有效的项目目录。"));
    // ProjectModule stores the canonical root when the user opens the project. If a
    // link later replaces that directory, an existing session must not adopt its target.
    const auto boundRoot = QDir::cleanPath(QDir::fromNativeSeparators(projectRoot));
    Directory root(boundRoot);
    if (root.resolved.isEmpty() || isLink(QFileInfo(boundRoot)) || root.resolved != boundRoot)
        return fail(QStringLiteral("项目目录无法访问或已改为其他目标，请重新打开项目。"));
    const auto pathArg = args.value("path");
    if ((!pathArg.isUndefined() && !pathArg.isString()) || (name == "read_file" && pathArg.isUndefined()))
        return fail(QStringLiteral("path 必须是项目相对路径。"));
    const auto path = resolve(root.resolved, pathArg.toString("."));
    if (path.isEmpty()) return fail(QStringLiteral("项目路径无效、不存在、越界或经过链接。"));
    if (name == "list_directory") return list(root.resolved, path, args, cancel);
    if (name == "read_file") return read(root.resolved, path, args, cancel);
    return search(root.resolved, path, args, cancel);
}
}
