#include "ProjectReadTools.h"
#include "ProjectEditTools.h"
#include "ToolArguments.h"
#include "../Shared/DocumentLimits.h"
#include "../Shared/ProjectFileAccess.h"
#include "../Shared/ProjectOutputPath.h"
#include "../Shared/TicketPaths.h"

#include <QDirIterator>
#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QQueue>
#include <QRegularExpression>
#include <QStringConverter>
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace ProjectReadTools {
namespace {
using namespace ProjectFileAccess;
constexpr int MaxFileBytes = 8 * 1024 * 1024;
constexpr int MaxSearchBytes = 64 * 1024 * 1024;
constexpr int MaxEntries = 30000;
constexpr int MaxOffset = std::numeric_limits<int>::max() - 200;
constexpr int MaxOutput = 16000;
constexpr int MaxLine = 600;
constexpr ToolArguments::PageSize ReadPage{80,200}, DirectoryPage{80,200}, SearchPage{30,100};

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

// search and read share text decoding, resource limits and the final opened-file check.
Result loadText(const QString& root, const DriveBinding* drive, const QString& path, const std::atomic_bool& cancel, QString& content,
                int& bytesRead, int budget, QString* version = nullptr) {
    if (!QFileInfo(path).isFile()) return fail(QStringLiteral("路径不是普通文件。"));
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return fail(QStringLiteral("无法打开文件：") + file.errorString());
    if (!openedWithin(root, file, drive)) return fail(QStringLiteral("打开的文件不在当前项目内。"));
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
    if (version) *version = QString::fromLatin1(QCryptographicHash::hash(buffer, QCryptographicHash::Sha256).toHex());
    return {true, {}};
}

QString excerpt(QStringView line, qsizetype match = 0) {
    if (line.size() <= MaxLine) return line.toString();
    auto start = std::clamp(match - 64, qsizetype(0), line.size() - MaxLine);
    auto end = start + MaxLine;
    if (line[start].isLowSurrogate()) ++start;
    if (line[end-1].isHighSurrogate()) --end;
    return (start ? QStringLiteral("…") : QString()) + line.sliced(start, end-start).toString()
         + (end < line.size() ? QStringLiteral("…") : QString());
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
        if (!visit(number++, line, end + 1 < data.size())) break;
        start = end + 1;
    }
}

Result read(const QString& root, const DriveBinding* drive, const QString& path, const QJsonObject& args,
            const std::atomic_bool& cancel, bool ticket) {
    const int start = args.value("start_line").toInt(1);
    QString content;
    int bytes = 0;
    QString version;
    const auto loaded = loadText(root, drive, path, cancel, content, bytes, MaxFileBytes, &version);
    if (!loaded.success) return loaded;
    const auto field = QStringLiteral("line_count");
    const int count = ReadPage.from(args, field);
    const auto relative = ticket ? args["path"].toString() : QDir(root).relativeFilePath(path);
    const auto continuation = [](int next) {
        return next ? QStringLiteral("结果已截断。下一页 start_line=%1。").arg(next).toUtf8() : QByteArray{};
    };
    QJsonObject body{{"path",relative},{"version",version},{"lines",QJsonArray{}},{"next_line",0}};
    const auto compact = [](const QJsonObject& object) { return QJsonDocument(object).toJson(QJsonDocument::Compact); };
    QByteArray output;
    qsizetype used = 0;
    if (ticket) {
        body["ok"] = true;
        // The empty array already includes both brackets. Replace the single
        // zero in next_line with its actual digit count as we admit rows.
        used = compact(body).size() - 1;
    } else {
        output = "version=" + version.toUtf8() + '\n';
        used = output.size();
    }
    bool more = false;
    bool abbreviated = false;
    ReadPageEvidence page;
    int hits = 0;
    QJsonArray lines;
    eachLine(content, cancel, [&](int n, QStringView line, bool hasNext) {
        if (n < start) return true;
        const auto text = excerpt(line);
        const QJsonObject item{{"number",n},{"text",text},{"truncated",line.size()>MaxLine}};
        const auto row = ticket ? compact(item) : (relative + ':' + QString::number(n) + ": " + text + '\n').toUtf8();
        const int next = hasNext ? n + 1 : 0;
        const auto trailer = ticket ? QByteArray::number(next) : continuation(next);
        const auto size = row.size() + (ticket && hits ? 1 : 0); // JSON array separator
        const bool full = hits == count;
        const bool overflow = used + size + trailer.size() > MaxReadPageBytes;
        if (full || overflow) {
            more = true;
            // A further row proves this was not EOF. If both limits bind,
            // or rows were shortened, no single page-size effect is proven.
            if (full != overflow && hits > 0 && !abbreviated && args.contains(field))
                page = {field,version,count,hits};
            return false;
        }
        abbreviated |= line.size() > MaxLine;
        used += size;
        if (!ticket) output += row;
        lines.append(item);
        ++hits;
        return true;
    });
    if (cancel.load()) return stopped();
    const int next = more ? start + hits : 0;
    body["lines"] = lines;
    body["next_line"] = next;
    if (ticket) output = compact(body);
    else if (!hits) output += QStringLiteral("所选行范围没有内容。").toUtf8();
    else output += continuation(next);
    if ((more && !hits) || output.size() > MaxReadPageBytes)
        return fail(QStringLiteral("路径和单页内容超过读取回执的字节上限，无法返回完整页面。"));
    return {true,QString::fromUtf8(output),body,page};
}

constexpr auto Entries = QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System;

Result list(const QString& root, const DriveBinding* drive, const QString& path, const QJsonObject& args,
            const std::atomic_bool& cancel, bool ticketPathsOnly) {
    const int offset = args.value("offset").toInt(0);
    const int limit = DirectoryPage.from(args, "limit");
    if (!QFileInfo(path).isDir() || !QFileInfo(path).isReadable()) return fail(QStringLiteral("路径不是可读目录。"));
    Directory dir(path, drive);
    if (!within(root, dir.resolved) || inScratch(dir.resolved)) return fail(QStringLiteral("项目目录无法访问。"));
    QDirIterator entries(dir.resolved, Entries);
    int skipped = 0, emitted = 0;
    QString output;
    QJsonArray rows;
    bool more = false;
    while (entries.hasNext()) {
        if (cancel.load()) return stopped();
        const auto item = entries.nextFileInfo();
        if (ProjectFileAccess::inScratch(item.fileName())) continue;
        if (ticketPathsOnly && (!TicketPaths::allowedName(item.fileName()) || isLink(item))) continue;
        if (skipped++ < offset) continue;
        QString row = QDir(root).relativeFilePath(item.absoluteFilePath());
        if (isLink(item)) row += QStringLiteral(" [链接，跳过目标]");
        else if (item.isDir()) row += '/';
        if (emitted == limit || output.size() + row.size() > MaxOutput) {
            more = true;
            output += QStringLiteral("结果已截断。下一页 offset=%1。").arg(offset + emitted);
            break;
        }
        output += row + '\n';
        rows.append(QJsonObject{{"path",QDir(root).relativeFilePath(item.absoluteFilePath())},
                                {"type",isLink(item) ? "link" : item.isDir() ? "directory" : "file"}});
        ++emitted;
    }
    if (output.isEmpty()) output = QStringLiteral("此页没有目录条目。");
    return {true, output, {{"entries",rows},{"next_offset",more ? offset+emitted : -1}}};
}

bool omitSubtree(const QString& name) {
    return name == ".git" || name == "node_modules" || name == "__pycache__";
}

Result search(const QString& root, const DriveBinding* drive, const QString& path, const QJsonObject& args,
              const std::atomic_bool& cancel, bool ticketPathsOnly) {
    const QString query = args.value("query").toString();
    const int limit = SearchPage.from(args, "limit");
    if (query.isEmpty() || query.size() > 512 || query.contains('\n') || query.contains('\r'))
        return fail(QStringLiteral("query 应为 1–512 字的单行文本。"));
    QString output;
    int hits = 0, entriesSeen = 0, bytes = 0, ignored = 0;
    QJsonArray matches;
    bool truncated = false;
    auto searchFile = [&](const QString& file) -> Result {
        QString content;
        auto result = loadText(root, drive, file, cancel, content, bytes, MaxSearchBytes - bytes);
        if (!result.success) { ++ignored; return result; }
        const auto relative = QDir(root).relativeFilePath(file);
        eachLine(content, cancel, [&](int n, QStringView line, bool) {
            const auto match = line.indexOf(query, 0, Qt::CaseInsensitive);
            if (match < 0) return true;
            const auto row = relative + ':' + QString::number(n) + ": " + excerpt(line, match) + '\n';
            if (output.size() + row.size() > MaxOutput) { truncated = true; return false; }
            output += row;
            matches.append(QJsonObject{{"path",relative},{"line",n},{"text",excerpt(line,match)}});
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
            Directory directory(next, drive);
            if (!within(root, directory.resolved) || inScratch(directory.resolved) || !QFileInfo(next).isReadable()) {
                if (next == path) return fail(QStringLiteral("项目目录无法读取。"));
                ++ignored;
                continue;
            }
            QDirIterator entries(directory.resolved, Entries);
            while (entries.hasNext() && !truncated && !cancel.load()) {
                if (++entriesSeen > MaxEntries || bytes >= MaxSearchBytes) { truncated = true; break; }
                const auto item = entries.nextFileInfo();
                if (ProjectFileAccess::inScratch(item.fileName())) continue;
                if (ticketPathsOnly && !TicketPaths::allowedName(item.fileName())) { ++ignored; continue; }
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
    return {true, output, {{"matches",matches},{"truncated",truncated},{"skipped",ignored}}};
}
}

QJsonArray Definitions(bool includeEdits) {
    const auto root = text("An exact label from agent_runtime_context.workspace_labels. "
                           "Defaults to its first entry. For a peer-owned directory, dispatch work to its session with collaboration_request.");
    const auto path = text("Path relative to the selected root. Use . for that directory.");
    QJsonArray definitions{
        tool("list_directory", "List one directory of the current project. Use returned relative paths for further calls.",
             {{"root", root}, {"path", path}, {"offset", integer(0, MaxOffset)}, {"limit", DirectoryPage.schema()}}, {}),
        tool("search_text", "Find a literal, case-insensitive string in project text files. Returns path:line matches. "
             "Recursive search skips .git, node_modules, __pycache__, links and files over 8 MiB; narrow path to search more.",
             {{"root", root}, {"query", text("Literal single-line search text.")}, {"path", path}, {"limit", SearchPage.schema()}}, {"query"}),
        tool("read_file", "Read one bounded page of numbered lines and the SHA-256 version of a UTF text file (up to 8 MiB). "
             "Continue at the returned next_line when positive; zero means end of file.",
             {{"root", root}, {"path", path}, {"start_line", integer(1, MaxFileBytes)}, {"line_count", ReadPage.versionedSchema()}}, {"path"})
    };
    if (includeEdits) {
        const auto target = text("File path relative to the selected root. Use / separators. Links and sensitive paths are excluded.");
        definitions.append(tool("create_file", QStringLiteral("Create a missing UTF-8 text file. Never overwrites an existing file. "
            "For an authorized output file use @output/name.md without root. This destination only accepts new files. "
            "The entire JSON request including metadata must fit in %1 bytes. For large project files only, start small and use versioned edits.")
             .arg(DocumentLimits::CallBytes),
            {{"root", root}, {"path", target}, {"content", text("Complete file content.")}}, {"path", "content"}));
        definitions.append(tool("edit_file", QStringLiteral("Atomically replace one unique exact substring in an existing UTF-8 file. "
            "If its version changed, read the file again before editing. Keep the whole JSON request within %1 bytes. "
            "For sequential edits use the version returned by the previous successful edit.").arg(DocumentLimits::CallBytes),
            {{"root", root}, {"path", target}, {"expected_version", text("SHA-256 from read_file's version line.")},
             {"old_text", text("Unique text without line number prefixes. Empty only for an empty file.")},
             {"new_text", text("Replacement text. Empty deletes the matched text.")}},
            {"path", "expected_version", "old_text", "new_text"}));
    }
    return definitions;
}

Result Execute(const QString& workingDirectory, const QString& name, const QJsonObject& args, const std::atomic_bool& cancel,
               bool ticketPathsOnly, const QString& outputDirectory, const std::atomic_bool* rpcCancelled,
               const QString& rootDriveIdentity, const DriveBinding* ticketDrive, const QString& outputDriveIdentity) {
    const bool edit = IsEditTool(name);
    const auto reject = [&](const QString& message, const QString& code = "INVALID_ARGUMENT") {
        return edit ? ProjectEditTools::error(code, message, args["path"].toString()) : fail(message);
    };
    if (cancel.load()) return reject(QStringLiteral("工具调用已取消。"), "CANCELLED");
    if (edit && ticketPathsOnly) return reject(QStringLiteral("工单必须使用专属写入工具。"), "OUT_OF_SCOPE");
    static const auto specs = Definitions(true);
    QJsonObject schema;
    for (const auto& spec : specs) {
        const auto def = spec.toObject();
        if (def.value("name").toString() == name) {
            schema = def.value("inputSchema").toObject();
            break;
        }
    }
    if (schema.isEmpty()) return fail(QStringLiteral("未注册的项目工具。"));
    const auto invalid = ToolArguments::Check(name,schema,args);
    if (!invalid.isEmpty()) return reject(invalid);
    // The worker receives one trusted physical root. A textual selector must already have been resolved by the host.
    if (args.contains("root")) return reject(QStringLiteral("工作目录选择尚未解析。"));
    const auto pathArg = args.value("path");
    if (ProjectFileAccess::inScratch(workingDirectory) || ProjectFileAccess::inScratch(pathArg.toString())
        || ProjectFileAccess::inScratch(outputDirectory))
        return reject(QStringLiteral("任务临时目录不能作为项目文件访问。"),"OUT_OF_SCOPE");
    if ((!outputDirectory.isEmpty() || ProjectOutputPath::isReserved(pathArg.toString())) &&
        (ticketPathsOnly || name != "create_file" || outputDirectory.isEmpty() || !pathArg.toString().startsWith(ProjectOutputPath::Prefix)))
        return reject(QStringLiteral("仅允许在已授权的输出目录中新建文件。"), "OUT_OF_SCOPE");
    // The product validated this binding before starting the turn. Check again when opening the directory.
    const auto root = QDir::cleanPath(QDir::fromNativeSeparators(workingDirectory));
    ProjectEditTools::Pins pins;
    // Only a validated live ticket can supply its pinned drive. The flag alone
    // must never opt a private ticket workspace into mapped access.
    const bool authorized = ticketDrive
        ? ticketPathsOnly && ticketDrive->matches(rootDriveIdentity) && Directory(root,ticketDrive).resolved == root
        : ProjectEditTools::pinWorkspace(root, pins, !ticketPathsOnly,rootDriveIdentity);
    if (!authorized)
        return reject(QStringLiteral("会话工作目录无法访问或已改为其他目标，请检查目录配置。"), "INVALID_WORKSPACE");
    if (edit) {
        ProjectEditTools::Pins destination;
        if (!outputDirectory.isEmpty() && !ProjectEditTools::bindOutput(outputDirectory,outputDriveIdentity,pins,destination))
            return reject(QStringLiteral("输出目录的驱动器已变化或无法访问。"), "INVALID_WORKSPACE");
        return ProjectEditTools::execute(root,name,args,cancel,MaxFileBytes,std::move(pins),outputDirectory,
                                         nullptr,rpcCancelled,std::move(destination));
    }
    if ((!pathArg.isUndefined() && !pathArg.isString()) || (name == "read_file" && pathArg.isUndefined()))
        return fail(QStringLiteral("path 必须是会话工作目录的相对路径。"));
    const auto path = resolve(root, pathArg.toString("."));
    if (path.isEmpty()) return fail(QStringLiteral("项目路径无效、不存在、越界或经过链接。"));
    if (ticketPathsOnly && !TicketPaths::allowedName(QDir(root).relativeFilePath(path)))
        return fail(QStringLiteral("目标不在工单可访问范围内。"));
    const auto* drive = ticketDrive ? ticketDrive : pins.drive.get();
    auto result = name == "list_directory" ? list(root, drive, path, args, cancel, ticketPathsOnly)
                : name == "read_file" ? read(root, drive, path, args, cancel, ticketPathsOnly)
                : search(root, drive, path, args, cancel, ticketPathsOnly);
    if (result.success && drive && drive->mapped() && !drive->current())
        return fail(QStringLiteral("读取期间工作目录的驱动器映射已变化。"));
    return result;
}
}
