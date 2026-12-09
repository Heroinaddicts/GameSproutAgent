#include "TicketFileTools.h"
#include "ToolArguments.h"
#include "AgentStateFile.h"
#include "../Shared/TicketPaths.h"

#include <QCryptographicHash>
#include <QDirIterator>
#include <QQueue>
#include <QLockFile>
#include <optional>
#include <QSaveFile>
#include <QTemporaryFile>
#include <QStringConverter>
#include <QUuid>
#include <algorithm>

namespace TicketFileTools {
namespace {
using Result = ProjectReadTools::Result;
using namespace ProjectFileAccess;
constexpr int MaxFileBytes = 8 * 1024 * 1024;
constexpr int MaxEntries = 30000;
constexpr ToolArguments::PageSize FindPage{100,200};

Result result(bool ok, QJsonObject body) {
    body["ok"] = ok;
    return {ok,QString::fromUtf8(QJsonDocument(body).toJson(QJsonDocument::Compact))};
}
Result error(const QString& code, const QString& message, const QString& path = {}) {
    return result(false,{{"code",code},{"message",message},{"path",path}});
}
QString sha(const QByteArray& bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());
}
QJsonObject definition(const QString& name, const QString& description, QJsonObject props, QJsonArray required) {
    return {{"name",name},{"description",description},{"inputSchema",QJsonObject{{"type","object"},
            {"properties",props},{"required",required},{"additionalProperties",false}}}};
}

struct Workspace {
    QString root, baseline, imports, id, liveLedger;
};
bool bind(const ProjectToolCall& call, const QStringList& writable, const QString& ticket, Workspace& ws) {
    const QFileInfo root(call.cwd);
    const QDir order = call.ticketDirectory.isEmpty() ? root.dir() : QDir(call.ticketDirectory);
    const QDir tickets(QFileInfo(order.path()).absolutePath());
    const QDir store(QFileInfo(tickets.path()).absolutePath());
    QJsonObject id;
    QString failure;
    const auto identity = resolve(order.path(),"identity.json");
    if (writable.isEmpty() || !QDir::isAbsolutePath(call.cwd) || root.canonicalFilePath() != call.cwd
        || isLink(root) || !root.isDir() || order.dirName() != ticket
        || tickets.dirName() != "tickets" || QFileInfo(store.absolutePath()).dir().dirName() != "workspaces"
        || identity.isEmpty() || !AgentApp::StateFile::Load(identity,id,failure)) return false;
    const auto group = id.value("group").toString();
    static const QRegularExpression validGroup("^(?:[1-9][0-9]*|[a-f0-9]{64})$");
    if (id["projectId"].toString().isEmpty()
        || store.dirName() != sha(id["projectId"].toString().toUtf8()) || QUuid(id["workspaceId"].toString()).isNull()
        || id["actorId"].toString() != call.sessionId || id["number"].toInteger() <= 0
        || QString::number(id["number"].toInteger()) != ticket || id["writableDirectories"].toArray() != QJsonArray::fromStringList(writable)) return false;
    if (id.contains("projectRoot")) {
        if (call.ticketDirectory.isEmpty() || id["projectRoot"].toString()!=call.cwd) return false;
        ws = {call.cwd,resolve(order.path(),"originals"),{},id["workspaceId"].toString(),order.filePath("edits.json")};
        return !ws.baseline.isEmpty() && !isLink(QFileInfo(ws.liveLedger));
    }
    if (root.fileName()!="workspace" || root.dir()!=order || !validGroup.match(group).hasMatch()) return false;
    ws = {call.cwd, resolve(store.path(),"baselines/"+group),order.filePath("imports.json"),id["workspaceId"].toString()};
    return !ws.baseline.isEmpty() && QFileInfo(ws.baseline).isDir() && !isLink(QFileInfo(ws.imports));
}

// The adapter serializes this operation against every other operation on this order.
// The agent cannot modify the private tree directly: isolated processes publish ordinary files only.
QString targetPath(const QString& root, const QString& rel, bool createParents) {
    if (!TicketPaths::safeRelative(rel) || !TicketPaths::allowedName(rel)) return {};
    if (rel == ".") return root;
    auto current = root;
    const auto parts = rel.split('/');
    for (qsizetype i=0; i<parts.size(); ++i) {
        const auto next = QDir(current).filePath(parts[i]);
        QFileInfo info(next);
        if (isLink(info)) return {};
        if (i+1 < parts.size()) {
            if (!info.exists()) {
                if (!createParents) return {};
                QDir(current).mkdir(parts[i]); // Another creation may have made the same parent.
                info.refresh();
            }
            if (!info.isDir() || info.canonicalFilePath() != next) return {};
        }
        current = next;
    }
    return current;
}

// Persist only the original bytes of paths this ticket actually attempts to change.
bool recordIntent(const Workspace& ws, const QString& rel, const QString& previous,
                  const QByteArray& original, const QString& candidate, QString& failure) {
    if (ws.liveLedger.isEmpty()) return true;
    QJsonObject ledger;
    if (!AgentApp::StateFile::Load(ws.liveLedger,ledger,failure)) return false;
    auto files = ledger["files"].toObject();
    auto entry = files[rel].toObject();
    if (entry.isEmpty()) {
        if (previous != "absent") {
            const auto path = targetPath(ws.baseline,rel,true);
            QSaveFile out(path);
            if (path.isEmpty() || !out.open(QIODevice::WriteOnly) || out.write(original)!=original.size() || !out.commit()) {
                failure = out.errorString();
                return false;
            }
        }
        entry["base"] = previous;
    }
    entry["candidate"] = candidate;
    files[rel] = entry;
    return AgentApp::StateFile::Save(ws.liveLedger,{{"files",files}},failure);
}

Result createFile(const Workspace& ws, const QStringList& writable, const QString& rel, const QString& text,
                  const std::atomic_bool& cancelled, const QString& existsCode) {
    if (rel == "." || !TicketPaths::inScope(writable,rel))
        return error("OUT_OF_SCOPE","Path is outside this ticket's writable directories.",rel);
    if (text.size() > MaxFileBytes || text.contains(QChar::Null))
        return error("INVALID_ARGUMENT","Expected bounded UTF-8 text in content.",rel);
    QStringEncoder encoder(QStringConverter::Utf8,QStringConverter::Flag::Stateless);
    const QByteArray bytes = encoder(text);
    if (encoder.hasError() || bytes.size()>MaxFileBytes)
        return error("SIZE_OR_ENCODING","Result exceeds the text limit or cannot be encoded.",rel);
    const auto path = targetPath(ws.root,rel,true);
    if (path.isEmpty()) return error("INVALID_PATH","Invalid path or link in target ancestry.",rel);
    const auto exists = [&] { return error(existsCode,"File already exists. Use ticket_read_file then ticket_apply_patch to edit it.",rel); };
    if (QFileInfo::exists(path)) return exists();
    if (cancelled.load()) return error("CANCELLED","Operation cancelled.",rel);
    QTemporaryFile staged(QFileInfo(path).dir().filePath(".agentapp-create-XXXXXX"));
    if (!staged.open() || staged.write(bytes)!=bytes.size() || !staged.flush())
        return error("WRITE_FAILED",staged.errorString(),rel);
#ifndef Q_OS_WIN
    if (!staged.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadGroup | QFileDevice::ReadOther))
        return error("WRITE_FAILED",staged.errorString(),rel);
#endif
    if (cancelled.load()) return error("CANCELLED","Operation cancelled.",rel);
    // Publish complete bytes without replacing an entry created after the existence check.
    QString failure;
    if (!recordIntent(ws,rel,"absent",{},sha(bytes),failure)) return error("WRITE_FAILED",failure,rel);
    if (!staged.rename(path)) return QFileInfo::exists(path) ? exists() : error("WRITE_FAILED",staged.errorString(),rel);
    staged.setAutoRemove(false);
    return result(true,{{"path",rel},{"base_version","absent"},{"version",sha(bytes)},{"status","added"}});
}

bool readCovered(const QStringList& receipts, const Workspace& ws, const QString& rel,
                 const QString& version, int first, int last, const std::atomic_bool& cancelled, int& missing) {
    QSet<int> covered;
    for (const auto& receipt : receipts) {
        if (cancelled.load()) return false;
        QJsonObject row;
        QString failure;
        if (!AgentApp::StateFile::Load(receipt,row,failure) || row["workspaceId"] != ws.id) continue;
        const auto evidence = QJsonDocument::fromJson(row["output"].toString().toUtf8()).object();
        if (!evidence["ok"].toBool() || evidence["path"] != rel || evidence["version"] != version) continue;
        for (const auto& value : evidence["lines"].toArray()) {
            const auto line = value.toObject();
            const int n = line["number"].toInt();
            if (n >= first && n <= last && line["text"].isString() && line["truncated"] == false) covered.insert(n);
        }
        if (covered.size() == last-first+1) return true;
    }
    missing=first;
    while (missing<=last && covered.contains(missing)) ++missing;
    return false;
}

// ReadTools numbers physical LF-delimited lines; a trailing LF does not introduce a phantom line.
bool replaceLines(QString& content, int first, int last, QString replacement) {
    qsizetype begin = 0, end = 0, lastBegin = 0;
    for (int n = 1; n <= last; ++n) {
        if (end >= content.size()) return false;
        if (n == first) begin = end;
        lastBegin = end;
        const auto lf = content.indexOf('\n',end);
        end = lf < 0 ? content.size() : lf+1;
    }
    if (replacement.isEmpty()) {
        content.remove(begin,end-begin);
        return true;
    }
    auto eolAt = [&](qsizetype lf) -> QString {
        return lf > 0 && content.at(lf-1) == '\r' ? QStringLiteral("\r\n") : QStringLiteral("\n");
    };
    const QString ending = end > lastBegin && content.at(end-1) == '\n' ? eolAt(end-1) : QString{};
    // For an unterminated final range, carry the file's nearby LF/CRLF style for interior new lines.
    const auto previous = content.lastIndexOf('\n',end-1);
    const QString separator = ending.isEmpty() ? eolAt(previous) : ending;
    replacement.replace("\r\n","\n");
    if (replacement.endsWith('\n')) replacement.chop(1);
    if (separator == "\r\n") replacement.replace("\n","\r\n");
    content.replace(begin,end-begin,replacement+ending);
    return true;
}

Result patch(const Workspace& ws, const QStringList& writable, const QJsonObject& args,
             const QStringList& readReceipts, const std::atomic_bool& cancelled, bool wholeDraft = false) {
    const auto rel = args["path"].toString(), expected = args["expected_version"].toString();
    const auto oldText = args["old_text"].toString(), newText = args["new_text"].toString();
    static const QRegularExpression version("^[a-f0-9]{64}$");
    if (rel == "." || !TicketPaths::inScope(writable,rel)) return error("OUT_OF_SCOPE","Path is outside this ticket's writable directories.",rel);
    const bool range = wholeDraft || args.contains("start_line") || args.contains("end_line");
    const int first = wholeDraft ? 1 : args["start_line"].toInt(-1);
    int last = wholeDraft ? 1 : args["end_line"].toInt(-1);
    const bool selectorValid = range
        ? !args.contains("old_text") && first >= 1 && last >= first && last <= MaxFileBytes && version.match(expected).hasMatch()
        : args["old_text"].isString() && (version.match(expected).hasMatch() || (expected=="absent" && oldText.isEmpty()));
    if (!selectorValid || !args["new_text"].isString() || oldText.size()+newText.size() > MaxFileBytes
        || newText.contains(QChar::Null) || oldText.contains(QChar::Null))
        return error("INVALID_ARGUMENT","Use a SHA-256 and either inclusive start_line/end_line or exact old_text. For a new file call ticket_create_file(path, content).",rel);
    if (expected=="absent") return createFile(ws,writable,rel,newText,cancelled,"VERSION_CHANGED");
    const auto path = targetPath(ws.root,rel,false);
    if (path.isEmpty()) return error("INVALID_PATH","Invalid path or link in target ancestry.",rel);
    const QFileInfo info(path);
    if (!info.exists()) return error("VERSION_CHANGED","File does not exist. To create it use ticket_create_file(path, content).",rel);
    QByteArray bytes;
    {
        QFile f(path);
        if (!info.isFile() || !f.open(QIODevice::ReadOnly) || !openedWithin(ws.root,f) || f.size()>MaxFileBytes)
            return error("UNREADABLE","Expected a bounded ordinary text file.",rel);
        bytes=f.read(MaxFileBytes+1);
        if (f.error()!=QFile::NoError || bytes.size()>MaxFileBytes) return error("READ_FAILED",f.errorString(),rel);
        if (sha(bytes)!=expected) return error("VERSION_CHANGED","Contents have changed; read the file again.",rel);
    }
    const auto encoding = QStringConverter::encodingForData(bytes).value_or(QStringConverter::Utf8);
    QStringDecoder decoder(encoding,QStringConverter::Flag::Stateless);
    QString content = decoder(bytes);
    if (decoder.hasError() || content.contains(QChar::Null)) return error("NON_TEXT","Expected a UTF text file.",rel);
    int bomBytes = 0;
    if (bytes.startsWith(QByteArray("\xff\xfe\x00\x00",4)) || bytes.startsWith(QByteArray("\x00\x00\xfe\xff",4))) bomBytes=4;
    else if (bytes.startsWith("\xef\xbb\xbf")) bomBytes=3;
    else if (bytes.startsWith("\xff\xfe") || bytes.startsWith("\xfe\xff")) bomBytes=2;
    // Preserve this file's newline convention. For mixed endings only explicit byte-equivalent text matches.
    const bool crlf = content.contains("\r\n") && content.count('\n') == content.count("\r\n");
    auto asFileText = [crlf](QString s) {
        if (crlf) s.replace("\r\n","\n").replace("\n","\r\n");
        return s;
    };
    if (range) {
        const auto lineCount = int(content.count('\n')) + (!content.isEmpty() && !content.endsWith('\n'));
        if (wholeDraft) last = lineCount;
        else if (last > lineCount)
            return error("INVALID_RANGE","Selected lines do not exist in this file version.",rel);
    }
    if (wholeDraft && last==0) {
        content = asFileText(newText);
    } else if (range) {
        int missing = first;
        if (!readCovered(readReceipts,ws,rel,expected,first,last,cancelled,missing))
            return result(false,{{"code",cancelled.load()?"CANCELLED":"RANGE_NOT_READ"},{"path",rel},
                {"message","Read the missing working-file lines, then retry with the same draft_id and version."},
                {"start_line",missing},{"line_count",std::min(200,last-missing+1)}});
        if (wholeDraft) content=asFileText(newText);
        else if (!replaceLines(content,first,last,newText))
            return error("INVALID_RANGE","Selected lines do not exist in this file version.",rel);
    } else {
        const auto from = asFileText(oldText), to = asFileText(newText);
        const auto index = content.indexOf(from);
        if (index<0 || (from.isEmpty() && !content.isEmpty()) || (!from.isEmpty() && content.indexOf(from,index+1)>=0))
            return error("CONTEXT_MISMATCH","old_text must identify exactly one range. Read the target, then use start_line/end_line and new_text.",rel);
        content.replace(index,from.size(),to);
    }
    QStringEncoder encoder(encoding,QStringConverter::Flag::Stateless);
    QByteArray updated = encoder(content);
    updated.prepend(bytes.first(bomBytes));
    if (encoder.hasError() || updated.size()>MaxFileBytes) return error("SIZE_OR_ENCODING","Result exceeds the text limit or cannot be encoded.",rel);
    const bool changed = updated!=bytes;
    if (cancelled.load()) return error("CANCELLED","Operation cancelled.",rel);
    if (changed) {
        QString failure;
        if (!recordIntent(ws,rel,expected,bytes,sha(updated),failure)) return error("WRITE_FAILED",failure,rel);
        QSaveFile out(path);
        if (!out.open(QIODevice::WriteOnly) || out.write(updated)!=updated.size() || cancelled.load())
            return error("WRITE_FAILED",out.errorString(),rel);
        QFile current(targetPath(ws.root,rel,false));
        if (!current.open(QIODevice::ReadOnly) || !openedWithin(ws.root,current) || current.read(MaxFileBytes+1)!=bytes)
            return error("VERSION_CHANGED","The working file changed during the edit.",rel);
        current.close();
        if (!out.commit())
            return error("WRITE_FAILED",out.errorString(),rel);
    }
    return result(true,{{"path",rel},{"base_version",expected},{"version",sha(updated)},
            {"status",changed ? "modified" : "unchanged"}});
}

bool walk(const QString& root, const QString& start, const std::atomic_bool& cancel,
          const std::function<bool(const QString&, const QString&)>& visit, bool& stopped, QString& failure, int& seen) {
    QQueue<QString> dirs;
    dirs.enqueue(start);
    while (!dirs.isEmpty() && !stopped && !cancel.load()) {
        const auto current=dirs.dequeue();
        Directory dir(current);
        if (dir.resolved != current || !within(root,dir.resolved) || !QFileInfo(current).isReadable()) {
            failure="Cannot enumerate workspace directory."; return false;
        }
        QDirIterator entries(current,QDir::AllEntries|QDir::NoDotAndDotDot|QDir::Hidden|QDir::System);
        while (entries.hasNext() && !cancel.load()) {
            if (++seen>MaxEntries) { stopped=true; break; }
            const auto info=entries.nextFileInfo();
            const auto rel=QDir(root).relativeFilePath(info.absoluteFilePath());
            if (!TicketPaths::safeRelative(rel) || !TicketPaths::allowedName(rel) || isLink(info)) continue;
            if (info.isDir()) dirs.enqueue(info.absoluteFilePath());
            else if (info.isFile() && !visit(rel,info.absoluteFilePath())) { stopped=true; break; }
        }
    }
    return !cancel.load() && failure.isEmpty();
}

QString digestFile(const QString& root, const QString& path, const std::atomic_bool& cancel) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || !openedWithin(root,file)) return {};
    QCryptographicHash digest(QCryptographicHash::Sha256);
    while (!file.atEnd() && !cancel.load()) {
        const auto block=file.read(256*1024);
        if (file.error()!=QFile::NoError || block.isEmpty()) return {};
        digest.addData(block);
    }
    return cancel.load() ? QString{} : QString::fromLatin1(digest.result().toHex());
}

bool previewText(const QString& root, const QString& rel, const QString& version, QStringList& lines) {
    if (version=="absent") return true;
    const auto path=resolve(root,rel);
    QFile file(path);
    constexpr int maxPreviewBytes=256*1024;
    if (path.isEmpty() || !file.open(QIODevice::ReadOnly) || !openedWithin(root,file) || file.size()>maxPreviewBytes) return false;
    const auto bytes=file.read(maxPreviewBytes+1);
    if (file.error()!=QFile::NoError || bytes.size()>maxPreviewBytes || sha(bytes)!=version) return false;
    QStringDecoder decoder(QStringConverter::encodingForData(bytes).value_or(QStringConverter::Utf8),QStringConverter::Flag::Stateless);
    const QString text=decoder(bytes);
    if (decoder.hasError() || text.contains(QChar::Null)) return false;
    lines=text.split('\n');
    return true;
}

// Keep unmodified context out of the receipt. A non-contiguous change can include unchanged
// lines between the first and last difference. Both complete file versions remain addressable.
QJsonObject changePreview(const Workspace& ws, const QString& rel, const QString& oldVersion, const QString& newVersion) {
    QStringList before,after;
    if (!previewText(ws.baseline,rel,oldVersion,before) || !previewText(ws.root,rel,newVersion,after))
        return {{"available",false},{"reason","Imported base, binary or large file; use the recorded content versions."}};
    qsizetype prefix=0, suffix=0;
    const auto common=std::min(before.size(),after.size());
    while (prefix<common && before[prefix]==after[prefix]) ++prefix;
    while (suffix<common-prefix && before[before.size()-suffix-1]==after[after.size()-suffix-1]) ++suffix;
    auto section=[&](const QStringList& source) {
        const auto count=source.size()-prefix-suffix;
        QString text;
        qsizetype n=0;
        for (;n<count && n<80 && text.size()<6000;++n) {
            if (n) text+='\n';
            text+=source[prefix+n].left(6001-text.size());
        }
        return QJsonObject{{"line_count",count},{"text",text.left(6000)},{"truncated",n<count || text.size()>6000}};
    };
    return {{"available",true},{"start_line",prefix+1},{"before",section(before)},{"after",section(after)}};
}

Result changes(const Workspace& ws, const QStringList& writable, const QJsonObject& args, const std::atomic_bool& cancel) {
    const auto path=args["path"].toString();
    const int offset=args.contains("offset") ? args["offset"].toInt(-1) : 0;
    const int limit=args.contains("limit") ? args["limit"].toInt(-1) : 40;
    if (offset<0 || limit<1 || limit>100) return error("INVALID_ARGUMENT","Expected offset >= 0 and limit 1..100.");
    if (!path.isEmpty() && !TicketPaths::inScope(writable,path)) return error("OUT_OF_SCOPE","Path is outside this order.",path);
    QJsonObject ledger;
    QString failure;
    if (!AgentApp::StateFile::Load(ws.liveLedger.isEmpty()?ws.imports:ws.liveLedger,ledger,failure)) return error("READ_FAILED",failure);
    if (!ledger["pending"].toObject().isEmpty()) return error("WORKSPACE_BUSY","An import must finish before inspecting the candidate.");
    QMap<QString,QString> base, current;
    auto inventory = [&](const QString& root, QMap<QString,QString>& files) {
        if (!path.isEmpty()) {
            if (!QFileInfo::exists(QDir(root).filePath(path))) return true;
            const auto resolved=resolve(root,path);
            if (resolved.isEmpty() || !QFileInfo(resolved).isFile()) return false;
            const auto hash=digestFile(root,resolved,cancel);
            if (hash.isEmpty()) return false;
            files[path]=hash;
            return true;
        }
        int seen=0;
        bool stopped=false;
        for (const auto& scope : writable) {
            if (std::any_of(writable.cbegin(),writable.cend(),[&](const QString& other) {
                return other!=scope && (other=="." || within(other,scope)); })) continue;
            const auto start=resolve(root,scope);
            if (start.isEmpty()) {
                // Git does not track empty directories; a configured scope can be absent in the baseline.
                if (!QFileInfo::exists(QDir(root).filePath(scope))) continue;
                return false;
            }
            if (!walk(root,start,cancel,[&](const QString& rel,const QString& path) {
                const auto hash=digestFile(root,path,cancel);
                if (hash.isEmpty()) { failure="Cannot hash "+rel; return false; }
                files[rel]=hash;
                return true;
            },stopped,failure,seen) || stopped) return false;
        }
        return true;
    };
    const auto tracked = ledger["files"].toObject();
    if (!ws.liveLedger.isEmpty()) {
        for (auto it=tracked.begin();it!=tracked.end();++it) {
            const auto rel=it.key();
            if ((!path.isEmpty() && path!=rel) || !TicketPaths::inScope(writable,rel)) continue;
            const auto original=it.value().toObject()["base"].toString();
            if (original!="absent") base[rel]=original;
            if (!QFileInfo::exists(QDir(ws.root).filePath(rel))) continue;
            const auto actual=resolve(ws.root,rel);
            const auto version=actual.isEmpty()?QString{}:digestFile(ws.root,actual,cancel);
            if (version.isEmpty()) return error("READ_FAILED","Cannot read current project file.",rel);
            current[rel]=version;
        }
    } else if (!inventory(ws.baseline,base) || !inventory(ws.root,current))
        return error("INCOMPLETE_INVENTORY",failure.isEmpty() ? "Cancelled or workspace scan limit exceeded." : failure);
    const auto imports=ws.liveLedger.isEmpty()?tracked:QJsonObject{};
    for (auto it=imports.begin(); it!=imports.end(); ++it)
        if (TicketPaths::inScope(writable,it.key())) base[it.key()]=it.value().toString();
    QSet<QString> paths;
    for(auto it=base.cbegin();it!=base.cend();++it) paths.insert(it.key());
    for(auto it=current.cbegin();it!=current.cend();++it) paths.insert(it.key());
    auto ordered=paths.values();
    ordered.sort();
    QJsonArray changed;
    int total=0;
    for (const auto& rel:ordered) {
        if (!path.isEmpty() && rel!=path) continue;
        if (base.value(rel)==current.value(rel)) continue;
        if (total++ < offset || changed.size()>=limit) continue;
        const auto previous=base.value(rel,"absent"), version=current.value(rel,"absent");
        QJsonObject entry{{"path",rel},{"base_version",previous},{"version",version},
                          {"status",!base.contains(rel)?"added":!current.contains(rel)?"deleted":"modified"}};
        if (!ws.liveLedger.isEmpty() && tracked[rel].toObject()["candidate"].toString()!=version)
            entry["status"]="changed_outside_ticket";
        if (!path.isEmpty()) entry["diff"]=changePreview(ws,rel,previous,version);
        changed.append(entry);
    }
    return result(true,{{"changes",changed},{"total",total},{"next_offset",total-offset>changed.size()?offset+changed.size():-1}});
}
}

QJsonArray Definitions() {
    QJsonArray defs;
    for (const auto& entry: ProjectReadTools::Definitions()) {
        auto def=entry.toObject();
        auto schema=def["inputSchema"].toObject(), props=schema["properties"].toObject();
        props.remove("root");
        def["description"]=def["description"].toString()+" Paths are relative to the bound project workspace.";
        props["path"]=QJsonObject{{"type","string"},{"description","Project-relative path in the ticket workspace."}};
        schema["properties"]=props;
        def["inputSchema"]=schema;
        def["name"]="ticket_"+def["name"].toString();
        defs.append(def);
    }
    const QJsonObject str{{"type","string"}};
    defs.append(definition("ticket_checkpoint",
        "When this tool appears on the current menu, call it on its own to choose the ticket's next action "
        "voluntarily or to answer a required checkpoint. State the specific missing fact, change, check or finding. "
        "The host binds the next inference to the selected action. All actions stay within the ticket's permissions. "
        "Delivery and sign-off require separate authorized calls.",
        {{"next",QJsonObject{{"type","string"},{"enum",QJsonArray{"inspect","change","verify","report"}}}},
         {"reason",QJsonObject{{"type","string"},{"minLength",1},{"maxLength",500}}}},{"next","reason"}));
    defs.append(definition("ticket_find_files","Recursively find files under path by basename wildcard, e.g. *.go or **/*.go. "
        "If truncated, narrow path or pattern.",
        {{"pattern",str},{"path",str},{"limit",FindPage.schema()}},{"pattern"}));
    defs.append(definition("ticket_read_draft","Read saved text from a failed write in this ticket revision. Offset counts UTF-16 units.",
        {{"path",str},{"draft_id",str},{"offset",QJsonObject{{"type","integer"},{"minimum",0}}}},{"path","draft_id"}));
    defs.append(definition("ticket_create_file","Create a missing UTF-8 text file in an assigned directory. Provide exactly one of complete content or a saved full-file draft_id. An existing file is never overwritten.",
        {{"path",str},{"content",str},{"draft_id",str}},{"path"}));
    const QJsonObject lineNumber{{"type","integer"},{"minimum",1}};
    defs.append(definition("ticket_apply_patch","Atomically edit a file using its ticket_read_file SHA-256. "
        "Replace complete lines using inclusive 1-based start_line and end_line already read on that version. "
        "new_text contains replacement lines without number prefixes; the final line ending is preserved, "
        "one trailing newline is optional, and empty text deletes the selected lines. "
        "Use draft_id instead of new_text to reuse a failed write. For a full-file creation draft, omit selectors to replace the entire observed file. "
        "Alternatively omit both line numbers and supply unique exact old_text for a substring replacement.",
        {{"path",str},{"expected_version",str},{"start_line",lineNumber},{"end_line",lineNumber},{"old_text",str},{"new_text",str},{"draft_id",str}},
        {"path","expected_version"}));
    defs.append(definition("ticket_get_changes","List this ticket's changed paths and content versions; use path for a bounded textual diff of one file.",
        {{"path",str},{"offset",QJsonObject{{"type","integer"},{"minimum",0}}},
         {"limit",QJsonObject{{"type","integer"},{"minimum",1},{"maximum",100}}}},{}));
    return defs;
}

Result Execute(const ProjectToolCall& call,const QStringList& writable,const QString& ticket,
               const std::atomic_bool& cancel,const QStringList& readReceipts,const QString& receiptDirectory) {
    Workspace ws;
    if (!bind(call,writable,ticket,ws)) return error("INVALID_WORKSPACE","Ticket workspace, owner or scope no longer matches.");
    const auto& args=call.arguments;
    const auto name=call.name;
    const auto rel=args.value("path").toString(".");
    if (cancel.load()) return error("CANCELLED","Operation cancelled.");
    static const auto defs=Definitions();
    const auto entry=std::find_if(defs.begin(),defs.end(),[&](const auto& def){ return def.toObject()["name"]==name; });
    if (entry==defs.end()) return error("UNKNOWN_TOOL","Unknown file tool.");
    const auto invalid = ToolArguments::Check(name,(*entry).toObject()["inputSchema"].toObject(),args);
    if (!invalid.isEmpty()) return error("INVALID_ARGUMENT",invalid);
    if (!TicketPaths::safeRelative(rel) || !TicketPaths::allowedName(rel))
        return error("OUT_OF_SCOPE","Path must be a valid project-relative path.",rel);
    auto edit = args;
    bool wholeDraft = false;
    if (args.contains("draft_id")) {
        const auto id=args["draft_id"].toString();
        static const QRegularExpression hashId("^[a-f0-9]{64}\\z");
        if (receiptDirectory.isEmpty() || !hashId.match(id).hasMatch() || !TicketPaths::inScope(writable,rel))
            return error("INVALID_DRAFT","Expected a draft from this ticket and path.",rel);
        QJsonObject row;
        QString failure;
        const auto recordPath=resolve(receiptDirectory,id+".json");
        if (recordPath.isEmpty() || !AgentApp::StateFile::Load(recordPath,row,failure)
            || row["session"]!=call.sessionId || row["workspaceId"]!=ws.id
            || row["ticketNumber"].toInteger()!=call.ticketNumber || row["ticketRevision"].toInt()!=call.ticketRevision
            || (row["status"]!="failed" && row["status"]!="cancelled"))
            return error("INVALID_DRAFT","No matching failed write in this ticket revision.",rel);
        const auto original=row["args"].toObject();
        const bool full=row["name"]=="ticket_create_file";
        const auto value=original[full?"content":"new_text"];
        if ((!full && row["name"]!="ticket_apply_patch") || original["path"]!=rel || !value.isString())
            return error("INVALID_DRAFT","Saved write does not match the path or type.",rel);
        const auto text=value.toString();
        if (name=="ticket_read_draft") {
            const int offset=args["offset"].toInt(0);
            if (offset<0 || offset>text.size()) return error("INVALID_ARGUMENT","Invalid draft offset.",rel);
            const auto page=text.mid(offset,4096);
            return result(true,{{"draft_id",id},{"path",rel},{"kind",full?"file":"replacement"},{"text",page},
                {"length",text.size()},{"next_offset",offset+page.size()<text.size()?offset+page.size():-1}});
        }
        const auto field=name=="ticket_create_file"?"content":"new_text";
        if (args.contains(field) || (name=="ticket_create_file" && !full))
            return error("INVALID_ARGUMENT","Supply either saved draft_id or inline text of the appropriate kind.",rel);
        wholeDraft=full && name=="ticket_apply_patch" && !args.contains("old_text") && !args.contains("start_line") && !args.contains("end_line");
        edit.remove("draft_id");
        edit[field]=text;
    }
    std::optional<QLockFile> writeLock;
    if (!ws.liveLedger.isEmpty() && (name=="ticket_create_file" || name=="ticket_apply_patch")) {
        // Shared by every live ticket in this project; short held across the version check and commit.
        writeLock.emplace(QDir(call.ticketDirectory).absoluteFilePath("../../source-write.lock"));
        if (!writeLock->tryLock(5000)) return error("WORKSPACE_BUSY","Another ticket is writing to the project.",rel);
    }
    if (name == "ticket_checkpoint") {
        const QString action = args.value("next").toString(), reason = args.value("reason").toString().trimmed();
        const QStringList choices{"inspect","change","verify","report"};
        if (!choices.contains(action) || reason.isEmpty() || reason.size() > 500)
            return error("INVALID_ARGUMENT","Select an advertised action and describe it in 1..500 characters.");
        return result(true,{{"next",action},{"reason",reason}});
    }
    if (name=="ticket_create_file") {
        if (edit.size()!=2 || !edit.contains("path") || !edit.contains("content"))
            return error("INVALID_ARGUMENT","Supply path and complete content for the new file.",rel);
        return createFile(ws,writable,rel,edit["content"].toString(),cancel,"ALREADY_EXISTS");
    }
    if (name=="ticket_apply_patch") return patch(ws,writable,edit,readReceipts,cancel,wholeDraft);
    if (name=="ticket_get_changes") return changes(ws,writable,args,cancel);
    const auto path=resolve(ws.root,rel);
    if(path.isEmpty()) return error("NOT_FOUND","No accessible entry at this path.",rel);
    if(name=="ticket_find_files") {
        auto pattern=args["pattern"].toString();
        if (pattern.startsWith("**/")) pattern.remove(0,3);
        const int limit=FindPage.from(args,"limit");
        if (pattern.isEmpty() || pattern.size()>255 || pattern.contains('/') || pattern.contains('\\') || !QFileInfo(path).isDir())
            return error("INVALID_ARGUMENT","Use a basename glob such as *.go, and supply the directory in path.",rel);
        const auto matcher=QRegularExpression::fromWildcard(pattern,Qt::CaseInsensitive);
        QJsonArray matches;
        bool stopped=false;
        int seen=0;
        QString failure;
        if (!walk(ws.root,path,cancel,[&](const QString& file,const QString& physical) {
            if (matcher.match(QFileInfo(physical).fileName()).hasMatch()) {
                if (matches.size()==limit) return false;
                matches.append(file);
            }
            return true;
        },stopped,failure,seen)) return error(cancel.load()?"CANCELLED":"READ_FAILED",failure,rel);
        return result(true,{{"path",rel},{"matches",matches},{"truncated",stopped}});
    }
    const auto read=ProjectReadTools::Execute(ws.root,name.mid(7),args,cancel,true);
    if (!read.success) return error(cancel.load()?"CANCELLED":"READ_FAILED",read.text,rel);
    auto details=read.details;
    details.insert("path",rel);
    return result(true,details);
}
}
