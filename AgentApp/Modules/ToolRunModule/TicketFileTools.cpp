#include "TicketFileTools.h"
#include "IIsolatedCommand.h"
#include "ProjectEditTools.h"
#include "ReaInspect.h"
#include "ToolArguments.h"
#include "AgentStateFile.h"
#include "../Shared/DocumentLimits.h"
#include "../Shared/ProjectOutputPath.h"
#include "../Shared/TicketPaths.h"
#include "../Shared/WorkspaceBinding.h"
#include "../Shared/WorkspaceAccess.h"
#include "../Shared/WorkflowRules.h"

#include <QCryptographicHash>
#include <QDebug>
#include <QDirIterator>
#include <QQueue>
#include <QSaveFile>
#include <QTemporaryFile>
#include <QStringConverter>
#include <algorithm>
#include <cerrno>
#include <cmath>

namespace TicketFileTools {
bool outputRequest(const ProjectToolCall& call) {
    const auto& args = call.arguments;
    const auto relative = ProjectOutputPath::relative(args.value("path").toString());
    return !call.verificationOnly && call.ticketNumber > 0 && call.ticketRevision > 0
        && !call.ticketDirectory.isEmpty() && !call.outputDirectory.isEmpty() && !call.outputDriveIdentity.isNull()
        && !args.contains("root") && !args.contains("cwd") && !relative.isEmpty() && !ProjectOutputPath::isReserved(relative)
        && (call.name == "ticket_create_file" || (call.name == "ticket_stage_text" && args["kind"] == "file"));
}

#ifdef AGENT_TEST_TICKET_WRITES
void beforePublish(QFileDevice& staged);
#endif

bool Binding::load(const ProjectToolCall& call, const QString& ticket, const QStringList* writable) {
    directory = call.ticketDirectory.isEmpty() ? QFileInfo(call.cwd).absolutePath() : call.ticketDirectory;
    QString error;
    if (!WorkspaceBinding::load(directory,identity,error)) return false;
    const auto project = identity.value("projectId").toString();
    const auto number = identity.value("number").toInteger();
    // The host passes a trusted ticket directory. Verify its entire project-relative suffix.
    const auto suffix = QDir::cleanPath(WorkspaceBinding::ticket(".",project,number));
    if (!directory.endsWith("/" + suffix) || QString::number(number) != ticket
        || (call.ticketNumber && call.ticketNumber != number) || identity.value("actorId") != call.sessionId)
        return false;
    store = WorkspaceBinding::store(directory.chopped(suffix.size()),project);
    const auto scope = identity.value("writableDirectories").toArray();
    if (scope.isEmpty() || (writable && scope != QJsonArray::fromStringList(*writable))) return false;
    for (const auto& dir : scope)
        if (!TicketPaths::safeRelative(dir.toString()) || !TicketPaths::allowedName(dir.toString())) return false;
    if (identity.contains("projectRoot"))
        return !call.ticketDirectory.isEmpty() && identity.value("projectRoot") == call.cwd
            && (call.rootDriveIdentity.isNull() || identity.value("rootDriveIdentity").toString()
                .compare(call.rootDriveIdentity,Qt::CaseInsensitive) == 0);
    static const QRegularExpression validGroup("^(?:[1-9][0-9]*|[a-f0-9]{64})$");
    return call.cwd == QDir(directory).filePath("workspace") && validGroup.match(identity.value("group").toString()).hasMatch();
}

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
    QStringList writable;
    const std::atomic_bool* rpcCancelled = nullptr;
    ProjectEditTools::Pins pins;
    const DriveBinding* drive() const { return pins.drive.get(); }
    bool stopped(const std::atomic_bool& job) const { return job.load() || (rpcCancelled && rpcCancelled->load()); }
};
bool bind(const ProjectToolCall& call, const QStringList& writable, const QString& ticket, Workspace& ws) {
    Binding binding;
    if (!binding.load(call,ticket,&writable)) return false;
    const QDir order(binding.directory);
    const auto& id = binding.identity;
    if (id.contains("projectRoot")) {
        ws = {call.cwd,resolve(order.path(),"originals"),{},id["workspaceId"].toString(),order.filePath("edits.json"),writable};
        return !ws.baseline.isEmpty() && !isLink(QFileInfo(ws.liveLedger))
            && ProjectEditTools::pinWorkspace(ws.root,ws.pins,true,id.value("rootDriveIdentity").toString(QStringLiteral("")));
    }
    ws = {call.cwd, resolve(binding.store,"baselines/"+id.value("group").toString()),order.filePath("imports.json"),id["workspaceId"].toString()};
    return !ws.baseline.isEmpty() && QFileInfo(ws.baseline).isDir() && !isLink(QFileInfo(ws.imports))
        && ProjectEditTools::pinWorkspace(ws.root,ws.pins,false);
}

// The adapter serializes this operation against every other operation on this order.
// The agent cannot modify the private tree directly: isolated processes publish ordinary files only.
QString targetPath(const QString& root, const QString& rel, bool createParents, ProjectEditTools::Pins* pins = nullptr) {
    if (!TicketPaths::safeRelative(rel) || !TicketPaths::allowedName(rel)) return {};
    if (rel == ".") return root;
    auto current = root;
    const auto parts = rel.split('/');
    for (qsizetype i=0; i<parts.size(); ++i) {
        if (pins && i+1 < parts.size()) {
            if (!ProjectEditTools::pinChild(current,parts[i],createParents,*pins)) return {};
            continue;
        }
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

// One writer owns the ticket ledger. Keep the last confirmed versions intact until
// the atomic rename/commit succeeds. A crash can leave at most one intent per ticket.
bool settleIntent(const Workspace& ws, QJsonObject& ledger, bool published, QString& failure) {
    const auto pending = ledger.take("pending").toObject();
    if (published) {
        auto files = ledger["files"].toObject();
        files[pending["path"].toString()] = QJsonObject{{"base",pending["base"]},{"committed",pending["version"]}};
        ledger["files"] = files;
    }
    return AgentApp::StateFile::Save(ws.liveLedger,ledger,failure);
}

// A missing entry is conclusive only in an accessible, still-bound parent.
// QFileInfo::exists() also returns false on connection and permission errors.
bool confirmedMissing(const Workspace& ws, const QString& rel) {
    const auto parent = resolve(ws.root,QFileInfo(rel).path());
    if (parent.isEmpty() || !ws.pins.current()) return false;
    const Directory pinned(parent,ws.drive());
    if (pinned.resolved != parent) return false;
    const auto target = QDir(ws.root).filePath(rel);
#ifdef Q_OS_WIN
    const auto native = nativeFileName(target);
    if (GetFileAttributesW(reinterpret_cast<LPCWSTR>(native.utf16())) != INVALID_FILE_ATTRIBUTES
        || GetLastError() != ERROR_FILE_NOT_FOUND) return false;
#elif defined(Q_OS_UNIX)
    struct stat info{};
    const auto name = QFile::encodeName(target);
    if (::lstat(name.constData(),&info) == 0 || errno != ENOENT) return false;
#else
    return false;
#endif
    return ws.pins.current() && Directory(parent,ws.drive()).resolved == parent;
}

// Hold the ticket ledger during recovery. A different path from an earlier
// interrupted write also needs a read reservation until its intent is settled.
bool loadEdits(const Workspace& ws, QJsonObject& ledger, QString& failure, const QString& writing = {}) {
    if (!AgentApp::StateFile::Load(ws.liveLedger,ledger,failure)) return false;
    const auto pending = ledger.value("pending").toObject();
    if (pending.isEmpty()) return true;
    const auto rel = pending["path"].toString();
    bool published = false;
    if (rel=="." || !TicketPaths::safeRelative(rel) || !TicketPaths::allowedName(rel)
            || !TicketPaths::inScope(ws.writable,rel) || pending["version"].toString().size()!=64) {
        failure = "Cannot resolve the interrupted ticket write.";
        return false;
    }
    WorkspaceAccess recovered;
    if (rel != writing && !recovered.acquire(ws.pins.lockPath(QDir(ws.root).filePath(rel)),WorkspaceAccess::Read)) {
        failure = rel + " " + recovered.reason();
        return false;
    }
    if (QFileInfo::exists(QDir(ws.root).filePath(rel))) {
        const auto path = resolve(ws.root,rel);
        QFile current(path);
        if (path.isEmpty() || !QFileInfo(path).isFile() || !current.open(QIODevice::ReadOnly) || !openedWithin(ws.root,current,ws.drive())) {
            failure = "Cannot verify the interrupted ticket write.";
            return false;
        }
        const auto bytes = current.read(MaxFileBytes+1);
        if (current.error()!=QFileDevice::NoError) { failure=current.errorString(); return false; }
        if (!ws.pins.current() || (bytes.size()<=MaxFileBytes && (!current.atEnd() || current.size()!=bytes.size()))) {
            failure = "Cannot confirm the complete contents of the interrupted ticket write.";
            return false;
        }
        published = bytes.size()<=MaxFileBytes && sha(bytes)==pending["version"].toString();
    } else if (!confirmedMissing(ws,rel)) {
        failure = "Cannot confirm whether the interrupted ticket write reached the workspace.";
        return false;
    }
    return settleIntent(ws,ledger,published,failure);
}

bool recordIntent(const Workspace& ws, const QString& rel, const QString& previous, const QByteArray& original,
                  const QString& candidate, QJsonObject& ledger, QString& failure) {
    if (!loadEdits(ws,ledger,failure,rel)) return false;
    const auto entry = ledger.value("files").toObject().value(rel).toObject();
    if (entry.isEmpty() && previous != "absent") {
        const auto path = targetPath(ws.baseline,rel,true);
        QSaveFile out(path);
        if (path.isEmpty() || !out.open(QIODevice::WriteOnly) || out.write(original)!=original.size() || !out.commit()) {
            failure = out.errorString();
            return false;
        }
    }
    ledger["pending"] = QJsonObject{{"path",rel},{"base",entry["base"].toString(previous)},{"version",candidate}};
    return AgentApp::StateFile::Save(ws.liveLedger,ledger,failure);
}

template<class File, class Commit>
Result publish(const Workspace& ws, const QString& rel, const QString& previous, const QByteArray& original,
               const QByteArray& updated, const std::atomic_bool& cancelled, File& staged, Commit commit) {
    const auto version = sha(updated);
    QString failure;
    QJsonObject ledger;
    if (!ws.liveLedger.isEmpty() && !recordIntent(ws,rel,previous,original,version,ledger,failure))
        return error("WRITE_FAILED",failure,rel);
#ifdef AGENT_TEST_TICKET_WRITES
    beforePublish(staged);
#endif
    auto outcome = ws.stopped(cancelled) ? error("CANCELLED","Operation cancelled.",rel) : commit(staged,version);
    // Publication cannot be undone by a failure to update the ledger. The durable
    // pending record will be resolved against actual bytes on the next access.
    if (!outcome.publicationUnverified && !ws.liveLedger.isEmpty() && !settleIntent(ws,ledger,outcome.success,failure))
        qWarning().noquote() << failure;
    return outcome;
}

// Qt's local temporary-file ACL and replacement path are not portable to SMB.
// Inherit the destination ACL, keep the ledger barrier and use the same atomic
// sibling rename and byte check as an ordinary project write.
Result publishMapped(const Workspace& ws, const QString& rel, const QString& path, const QString& previous,
                     const QByteArray& original, const QByteArray& updated, const std::atomic_bool& cancelled,
                     const QString& existsCode = {}) {
    const auto temporary = QFileInfo(path).dir().filePath(".agentapp-" + QUuid::createUuid().toString(QUuid::Id128));
    QFile out(temporary);
    if (!ws.pins.current() || !out.open(QIODevice::NewOnly|QIODevice::WriteOnly))
        return error("WRITE_FAILED","Cannot stage a file on the bound drive.",rel);
    auto cleanup = qScopeGuard([&] { out.close(); if (ws.pins.current()) QFile::remove(temporary); });
    if (!openedWithin(ws.root,out,ws.drive()) || out.write(updated)!=updated.size() || !out.flush())
        return error("WRITE_FAILED",out.errorString(),rel);
    return publish(ws,rel,previous,original,updated,cancelled,out,[&](QFile& file,const QString& version) {
        file.close();
        const bool create = previous=="absent";
        if (file.error()!=QFile::NoError || isLink(QFileInfo(path)) || !ws.pins.current()
            || !ProjectEditTools::matchesPublication(ws.root,temporary,version,MaxFileBytes,ws.pins))
            return error("WRITE_FAILED","The mapped working directory or staged file changed.",rel);
        QByteArray current;
        if (!create && (!ProjectEditTools::load(ws.root,path,MaxFileBytes,current,ws.drive()) || current!=original))
            return error("VERSION_CHANGED","The working file changed during the edit.",rel);
        if (ws.stopped(cancelled)) return error("CANCELLED","Operation cancelled.",rel);
        if (!ProjectEditTools::publish(temporary,path,create,true)) {
            if (!ws.pins.current()) return ProjectEditTools::unverified(rel);
            return create && QFileInfo::exists(path) ? error(existsCode,"File already exists.",rel)
                : error("WRITE_FAILED","Could not publish the staged file.",rel);
        }
        cleanup.dismiss();
        if (!ProjectEditTools::matchesPublication(ws.root,path,version,MaxFileBytes,ws.pins))
            return ProjectEditTools::unverified(rel);
        return result(true,{{"path",rel},{"base_version",previous},{"version",version},{"status",create?"added":"modified"}});
    });
}

Result createFile(Workspace& ws, const QStringList& writable, const QString& rel, const QString& text,
                  const std::atomic_bool& cancelled, const QString& existsCode) {
    if (rel == "." || !TicketPaths::inScope(writable,rel))
        return error("OUT_OF_SCOPE","Path is outside this ticket's writable directories.",rel);
    if (text.size() > MaxFileBytes || text.contains(QChar::Null))
        return error("INVALID_ARGUMENT","Expected bounded UTF-8 text in content.",rel);
    QStringEncoder encoder(QStringConverter::Utf8,QStringConverter::Flag::Stateless);
    const QByteArray bytes = encoder(text);
    if (encoder.hasError() || bytes.size()>MaxFileBytes)
        return error("SIZE_OR_ENCODING","Result exceeds the text limit or cannot be encoded.",rel);
    const auto path = targetPath(ws.root,rel,true,&ws.pins);
    if (path.isEmpty()) return error("INVALID_PATH","Invalid path or link in target ancestry.",rel);
    const auto exists = [&] { return error(existsCode,"File already exists. Use ticket_read_file then ticket_apply_patch to edit it.",rel); };
    if (QFileInfo::exists(path)) return exists();
    if (ws.stopped(cancelled)) return error("CANCELLED","Operation cancelled.",rel);
    if (ws.pins.mapped()) return publishMapped(ws,rel,path,"absent",{},bytes,cancelled,existsCode);
    QTemporaryFile staged(QFileInfo(path).dir().filePath(".agentapp-create-XXXXXX"));
    if (!staged.open() || staged.write(bytes)!=bytes.size() || !staged.flush())
        return error("WRITE_FAILED",staged.errorString(),rel);
#ifndef Q_OS_WIN
    if (!staged.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadGroup | QFileDevice::ReadOther))
        return error("WRITE_FAILED",staged.errorString(),rel);
#endif
    if (ws.stopped(cancelled)) return error("CANCELLED","Operation cancelled.",rel);
    // Publish complete bytes without replacing an entry created after the existence check.
    return publish(ws,rel,"absent",{},bytes,cancelled,staged,[&](QTemporaryFile& file,const QString& version) {
        if (!file.rename(path)) return QFileInfo::exists(path) ? exists() : error("WRITE_FAILED",file.errorString(),rel);
        file.setAutoRemove(false);
        return result(true,{{"path",rel},{"base_version","absent"},{"version",version},{"status","added"}});
    });
}

bool readCovered(const QStringList& receipts, const Workspace& ws, const QString& rel,
                 const QString& version, int first, int last, const std::atomic_bool& cancelled, int& missing) {
    QSet<int> covered;
    for (const auto& receipt : receipts) {
        if (ws.stopped(cancelled)) return false;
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

Result patch(Workspace& ws, const QStringList& writable, const QJsonObject& args,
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
    // The selector is removed, so it does not count against the encoded result size.
    if (!selectorValid || !args["new_text"].isString() || oldText.size() > MaxFileBytes || newText.size() > MaxFileBytes
        || newText.contains(QChar::Null) || oldText.contains(QChar::Null))
        return error("INVALID_ARGUMENT","Use a SHA-256 and either inclusive start_line/end_line or exact old_text. For a new file call ticket_create_file(path, content).",rel);
    if (expected=="absent") return createFile(ws,writable,rel,newText,cancelled,"VERSION_CHANGED");
    const auto path = targetPath(ws.root,rel,false,&ws.pins);
    if (path.isEmpty()) return error("INVALID_PATH","Invalid path or link in target ancestry.",rel);
    const QFileInfo info(path);
    if (!info.exists()) return error("VERSION_CHANGED","File does not exist. To create it use ticket_create_file(path, content).",rel);
    QByteArray bytes;
    {
        QFile f(path);
        if (!info.isFile() || !f.open(QIODevice::ReadOnly) || !openedWithin(ws.root,f,ws.drive()) || f.size()>MaxFileBytes)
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
            return result(false,{{"code",ws.stopped(cancelled)?"CANCELLED":"RANGE_NOT_READ"},{"path",rel},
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
    if (ws.stopped(cancelled)) return error("CANCELLED","Operation cancelled.",rel);
    if (changed) {
        if (ws.pins.mapped()) return publishMapped(ws,rel,path,expected,bytes,updated,cancelled);
        QSaveFile out(path);
        if (!out.open(QIODevice::WriteOnly) || out.write(updated)!=updated.size())
            return error("WRITE_FAILED",out.errorString(),rel);
        return publish(ws,rel,expected,bytes,updated,cancelled,out,[&](QSaveFile& file,const QString& version) {
            QFile current(targetPath(ws.root,rel,false));
            if (!current.open(QIODevice::ReadOnly) || !openedWithin(ws.root,current) || current.read(MaxFileBytes+1)!=bytes)
                return error("VERSION_CHANGED","The working file changed during the edit.",rel);
            current.close();
            if (ws.stopped(cancelled)) return error("CANCELLED","Operation cancelled.",rel);
            if (!file.commit()) return error("WRITE_FAILED",file.errorString(),rel);
            return result(true,{{"path",rel},{"base_version",expected},{"version",version},{"status","modified"}});
        });
    }
    return result(true,{{"path",rel},{"base_version",expected},{"version",expected},{"status","unchanged"}});
}

bool walk(const QString& root, const QString& start, const std::atomic_bool& cancel,
          const std::function<bool(const QString&, const QString&)>& visit, bool& stopped, QString& failure, int& seen,
          const DriveBinding* drive = nullptr) {
    QQueue<QString> dirs;
    dirs.enqueue(start);
    while (!dirs.isEmpty() && !stopped && !cancel.load()) {
        const auto current=dirs.dequeue();
        Directory dir(current,drive);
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
    if (drive && !drive->current()) failure="The bound workspace drive changed.";
    return !cancel.load() && failure.isEmpty();
}

QString digestFile(const QString& root, const QString& path, const std::atomic_bool& cancel, const DriveBinding* drive = nullptr) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || !openedWithin(root,file,drive)) return {};
    QCryptographicHash digest(QCryptographicHash::Sha256);
    while (!file.atEnd() && !cancel.load()) {
        const auto block=file.read(256*1024);
        if (file.error()!=QFile::NoError || block.isEmpty()) return {};
        digest.addData(block);
    }
    return cancel.load() ? QString{} : QString::fromLatin1(digest.result().toHex());
}

bool previewText(const QString& root, const QString& rel, const QString& version, QStringList& lines,
                 const DriveBinding* drive = nullptr) {
    if (version=="absent") return true;
    const auto path=resolve(root,rel);
    QFile file(path);
    constexpr int maxPreviewBytes=256*1024;
    if (path.isEmpty() || !file.open(QIODevice::ReadOnly) || !openedWithin(root,file,drive) || file.size()>maxPreviewBytes) return false;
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
    if (!previewText(ws.baseline,rel,oldVersion,before) || !previewText(ws.root,rel,newVersion,after,ws.drive()))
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
    if (!ledger.value("pending").toObject().isEmpty()) {
        if (ws.liveLedger.isEmpty()) return error("WORKSPACE_BUSY","An import must finish before inspecting the candidate.");
        WorkspaceAccess lock;
        if (!lock.acquire(ws.liveLedger,WorkspaceAccess::Write))
            return error(lock.busy() ? "WORKSPACE_BUSY" : "LOCK_UNAVAILABLE",lock.reason(),ledger["pending"].toObject()["path"].toString());
        ledger = {};
        if (!loadEdits(ws,ledger,failure)) return error("READ_FAILED",failure);
    }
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
    QSet<QString> paths;
    if (!ws.liveLedger.isEmpty()) {
        for (auto it=tracked.begin();it!=tracked.end();++it) {
            const auto rel=it.key();
            if ((!path.isEmpty() && path!=rel) || !TicketPaths::inScope(writable,rel)) continue;
            paths.insert(rel);
            const auto original=it.value().toObject()["base"].toString();
            if (original!="absent") base[rel]=original;
            if (!QFileInfo::exists(QDir(ws.root).filePath(rel))) {
                if (ws.pins.mapped() && !confirmedMissing(ws,rel))
                    return error("READ_FAILED","Cannot confirm whether the mapped file exists.",rel);
                continue;
            }
            const auto actual=resolve(ws.root,rel);
            const auto version=actual.isEmpty()?QString{}:digestFile(ws.root,actual,cancel,ws.drive());
            if (version.isEmpty()) return error("READ_FAILED","Cannot read current project file.",rel);
            current[rel]=version;
        }
    } else if (!inventory(ws.baseline,base) || !inventory(ws.root,current))
        return error("INCOMPLETE_INVENTORY",failure.isEmpty() ? "Cancelled or workspace scan limit exceeded." : failure);
    const auto imports=ws.liveLedger.isEmpty()?tracked:QJsonObject{};
    for (auto it=imports.begin(); it!=imports.end(); ++it)
        if (TicketPaths::inScope(writable,it.key())) base[it.key()]=it.value().toString();
    for(auto it=base.cbegin();it!=base.cend();++it) paths.insert(it.key());
    for(auto it=current.cbegin();it!=current.cend();++it) paths.insert(it.key());
    auto ordered=paths.values();
    ordered.sort();
    QJsonArray changed;
    int total=0;
    for (const auto& rel:ordered) {
        if (!path.isEmpty() && rel!=path) continue;
        const auto previous=base.value(rel,"absent"), version=current.value(rel,"absent");
        const bool external = !ws.liveLedger.isEmpty() && tracked[rel].toObject()["committed"].toString()!=version;
        if (!external && previous==version) continue;
        if (total++ < offset || changed.size()>=limit) continue;
        QJsonObject entry{{"path",rel},{"base_version",previous},{"version",version},
                          {"status",!base.contains(rel)?"added":!current.contains(rel)?"deleted":"modified"}};
        if (external) entry["status"]="changed_outside_ticket";
        if (!path.isEmpty()) entry["diff"]=changePreview(ws,rel,previous,version);
        changed.append(entry);
    }
    if (!ws.pins.current()) return error("INVALID_WORKSPACE","The bound workspace drive changed.");
    return result(true,{{"changes",changed},{"total",total},{"next_offset",total-offset>changed.size()?offset+changed.size():-1}});
}
}

QJsonArray Definitions() {
    QJsonArray defs;
    for (const auto& entry: ProjectReadTools::Definitions()) {
        auto def=entry.toObject();
        const auto name="ticket_"+def["name"].toString();
        if (TicketCapabilities::handler(name) != TicketCapabilities::Handler::File) continue;
        auto schema=def["inputSchema"].toObject(), props=schema["properties"].toObject();
        props.remove("root");
        def["description"]=def["description"].toString()+" Paths are relative to the bound project workspace.";
        props["path"]=QJsonObject{{"type","string"},{"description","Project-relative path in the ticket workspace."}};
        schema["properties"]=props;
        def["inputSchema"]=schema;
        def["name"]=name;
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
    auto findLimit = FindPage.schema();
    findLimit["default"] = FindPage.defaultSize;
    findLimit["maximum"] = FindPage.cap;
    defs.append(definition("ticket_find_files","Recursively find files under path by basename wildcard, e.g. *.go or **/*.go. "
        "If truncated, narrow path or pattern.",
        {{"pattern",str},{"path",str},{"limit",findLimit}},{"pattern"}));
    defs.append(definition("ticket_stage_text",QStringLiteral("Save one ordered chunk in this ticket without changing project files. "
        "Use up to 4096 characters per call (32768 UTF-8 bytes max, entire JSON request <=%1 bytes). "
        "Omit previous_id for the first part. For each next part pass the last returned draft_id as previous_id. "
        "Use kind=more until the last part, then kind=file for creation or replacement for a patch. "
        "Commit the final draft_id via ticket_create_file or ticket_apply_patch. Total <=8 MiB and <=2048 parts.").arg(DocumentLimits::CallBytes),
        {{"path",str},{"text",str},{"previous_id",str},
         {"kind",QJsonObject{{"type","string"},{"enum",QJsonArray{"more","file","replacement"}}}}},
        {"path","text","kind"}));
    defs.append(definition("ticket_read_draft","Read staged or failed text from this ticket revision. Offset counts UTF-16 units.",
        {{"path",str},{"draft_id",str},{"offset",QJsonObject{{"type","integer"},{"minimum",0},{"maximum",MaxFileBytes}}}},{"path","draft_id"}));
    defs.append(definition("ticket_create_file",QStringLiteral("Create a missing UTF-8 text file in an assigned directory. Provide exactly one of complete content or a saved full-file draft_id. An existing file is never overwritten. For large content use ticket_stage_text first (entire JSON request <=%1 bytes, file <=8 MiB).").arg(DocumentLimits::CallBytes),
        {{"path",str},{"content",str},{"draft_id",str}},{"path"}));
    const QJsonObject lineNumber{{"type","integer"},{"minimum",1}};
    defs.append(definition("ticket_apply_patch",QStringLiteral("Atomically edit a file using its ticket_read_file SHA-256. "
        "Replace complete lines using inclusive 1-based start_line and end_line already read on that version. "
        "new_text contains replacement lines without number prefixes; the final line ending is preserved, "
        "one trailing newline is optional, and empty text deletes the selected lines. "
        "Use draft_id instead of new_text to reuse a failed write or a ticket_stage_text replacement (entire JSON request <=%1 bytes). For a full-file creation draft, omit selectors to replace the entire observed file. "
        "Alternatively omit both line numbers and supply unique exact old_text for a substring replacement.").arg(DocumentLimits::CallBytes),
        {{"path",str},{"expected_version",str},{"start_line",lineNumber},{"end_line",lineNumber},{"old_text",str},{"new_text",str},{"draft_id",str}},
        {"path","expected_version"}));
    defs.append(definition("ticket_get_changes","List this ticket's changed paths and content versions; use path for a bounded textual diff of one file.",
        {{"path",str},{"offset",QJsonObject{{"type","integer"},{"minimum",0}}},
         {"limit",QJsonObject{{"type","integer"},{"minimum",1},{"maximum",100}}}},{}));
    return defs;
}

// Each immutable part lives in its normal persisted tool receipt. Extending a
// draft only reads the previous receipt. Assemble it once at read/commit time.
static bool loadDraft(const ProjectToolCall& call, const Workspace& ws, const QString& directory,
                      const QString& id, QJsonObject& row) {
    static const QRegularExpression hashId("^[a-f0-9]{64}\\z");
    if (directory.isEmpty() || !hashId.match(id).hasMatch()) return false;
    const auto file = resolve(directory,id+".json");
    QString failure;
    row = {};
    return !file.isEmpty() && AgentApp::StateFile::Load(file,row,failure)
        && row["session"] == call.sessionId && row["workspaceId"] == ws.id
        && row["ticketNumber"].toInteger() == call.ticketNumber && row["ticketRevision"].toInt() == call.ticketRevision
        && row.value("outputDirectory").toString() == call.outputDirectory
        && (call.outputDirectory.isEmpty() || (row["outputDriveIdentity"] == call.outputDriveIdentity
            && row["rootDriveIdentity"] == call.rootDriveIdentity
            && row["thread"] == call.threadId && row["ticketDirectory"] == call.ticketDirectory
            && row["cwd"] == call.cwd && row["verificationOnly"] == false
            && sha((call.threadId + QChar(0) + row["turn"].toString() + QChar(0) + row["id"].toString()).toUtf8()) == id))
        && row["args"].toObject()["path"] == call.arguments["path"];
}

static QJsonObject partInfo(const QJsonObject& row, const QString& id) {
    if (row["name"] != "ticket_stage_text" || row["status"] != "completed") return {};
    const auto body = QJsonDocument::fromJson(row["output"].toString().toUtf8()).object();
    if (body["draft_id"] != id || !body["ok"].toBool() || body["kind"] != row["args"].toObject()["kind"]
        || body["parts"].toInt() < 1 || body["parts"].toInt() > 2048
        || body["bytes"].toInt() < 1 || body["bytes"].toInt() > MaxFileBytes) return {};
    return body;
}

static Result stageText(const ProjectToolCall& call, const Workspace& ws, const QString& directory) {
    const auto& args = call.arguments;
    const auto path = args["path"].toString();
    const auto text = args["text"].toString();
    QStringEncoder encoder(QStringEncoder::Utf8);
    const QByteArray chunk = encoder(text);
    if (chunk.isEmpty() || chunk.size() > 32768 || encoder.hasError() || chunk.contains('\0'))
        return error("INVALID_CHUNK","Send 1..32768 UTF-8 bytes of text per chunk, without NUL.",path);
    int parts = 1, bytes = int(chunk.size());
    if (args.contains("previous_id")) {
        QJsonObject row;
        const auto prev = args["previous_id"].toString();
        if (!loadDraft(call,ws,directory,prev,row))
            return error("INVALID_DRAFT","Expected a previous part for this ticket revision and path.",path);
        const auto info = partInfo(row,prev);
        if (info["kind"] != "more") return error("INVALID_DRAFT","Only unfinished drafts can be extended.",path);
        parts += info["parts"].toInt();
        bytes += info["bytes"].toInt();
    }
    if (parts > 2048 || bytes > MaxFileBytes || (args["kind"] == "more" && (parts == 2048 || bytes == MaxFileBytes)))
        return error("DRAFT_LIMIT","Draft exceeds 2048 parts or 8 MiB.",path);
    const auto id = sha((call.threadId + QChar(0) + call.turnId + QChar(0) + call.callId).toUtf8());
    return result(true,{{"path",path},{"draft_id",id},{"kind",args["kind"]},{"parts",parts},{"bytes",bytes}});
}

static bool assembleDraft(const ProjectToolCall& call, const Workspace& ws, const QString& directory,
                          QString id, QJsonObject row, const std::atomic_bool& cancel, QString& text) {
    const auto head = partInfo(row,id);
    int remaining = head["bytes"].toInt(), count = head["parts"].toInt();
    if (!count) return false;
    QStringList chunks;
    while (count > 0) {
        const auto info = partInfo(row,id);
        if (cancel.load() || info["parts"].toInt() != count || info["bytes"].toInt() != remaining
            || (!chunks.isEmpty() && info["kind"] != "more")) return false;
        const auto args = row["args"].toObject();
        const auto chunk = args["text"].toString();
        remaining -= int(chunk.toUtf8().size());
        if (chunk.isEmpty() || remaining < 0) return false;
        chunks.prepend(chunk);
        id = args["previous_id"].toString();
        if (--count && !loadDraft(call,ws,directory,id,row)) return false;
    }
    if (!id.isEmpty() || remaining) return false;
    text = chunks.join(QString{});
    return true;
}

Result Execute(const ProjectToolCall& call,const QStringList& writable,const QString& ticket,
               const std::atomic_bool& cancel,const QStringList& readReceipts,const QString& receiptDirectory,
               const OutputGrant* grant) {
    if (call.verificationOnly && (!WorkflowRules::checkTool({{"verificationOnly",true}},call.name).isEmpty()
        || (call.name=="ticket_checkpoint" && call.arguments["next"]=="change")))
        return error("OUT_OF_SCOPE",QStringLiteral("验证任务不允许修改文件或暂存草稿。"));
    const bool output = !call.outputDirectory.isEmpty() || !call.outputDriveIdentity.isNull()
        || ProjectOutputPath::isReserved(call.arguments.value("path").toString());
    if (grant ? !outputRequest(call) : output)
        return error("OUT_OF_SCOPE","No ticket output grant for this operation.",call.arguments.value("path").toString());
    Workspace ws;
    if (IIsolatedCommand::IsInspection(call.name)) {
        if (call.ticketNumber<=0 || call.ticketRevision<=0 || call.ticketDirectory.isEmpty() || !bind(call,writable,ticket,ws))
            return ReaInspect::failure("INVALID_WORKSPACE",QStringLiteral("无法确认本次分析所属的工单、工作区或接单会话。"));
        for (const auto field : {"path","other"}) {
            if (!call.arguments.contains(field)) continue;
            const auto path = call.arguments.value(field);
            if (!path.isString()) return ReaInspect::failure("INVALID_ARGUMENT",QStringLiteral("文件路径必须为文本。"));
            if (!TicketPaths::safeRelative(path.toString()) || !TicketPaths::inScope(writable,path.toString()))
                return ReaInspect::failure("OUT_OF_SCOPE",QStringLiteral("仅允许分析本工单职责目录内的文件。"));
        }
        return ReaInspect::Execute(call,cancel,ws.drive());
    }
    if (!IIsolatedCommand::IsFileTool(call.name)) return error("UNKNOWN_TOOL","Unknown file tool.");
    if (!bind(call,writable,ticket,ws)) return error("INVALID_WORKSPACE","Ticket workspace, owner or scope no longer matches.");
    const auto& args=call.arguments;
    const auto name=call.name;
    const auto rel=args.value("path").toString(".");
    if (cancel.load()) return error("CANCELLED","Operation cancelled.");
    static const auto defs=Definitions();
    const auto entry=std::find_if(defs.begin(),defs.end(),[&](const auto& def){ return def.toObject()["name"]==name; });
    if (entry==defs.end()) return error("UNKNOWN_TOOL","Unknown file tool.");
    // The menu advertises the effective page. Direct readers also accept larger
    // integral requests and cap them, without coercing invalid values.
    auto checked = args;
    if (name == "ticket_find_files") {
        const auto limit = args.value("limit").toDouble();
        if (limit > FindPage.cap && std::isfinite(limit) && std::trunc(limit) == limit)
            checked["limit"] = FindPage.from(args,"limit");
    }
    const auto invalid = ToolArguments::Check(name,(*entry).toObject()["inputSchema"].toObject(),checked);
    if (!invalid.isEmpty()) return error("INVALID_ARGUMENT",invalid);
    if (!TicketPaths::safeRelative(rel) || !TicketPaths::allowedName(rel))
        return error("OUT_OF_SCOPE","Path must be a valid project-relative path.",rel);
    ProjectEditTools::Pins destination;
    if (grant && (ws.liveLedger.isEmpty() || ws.id != grant->workspaceId || ws.id.isEmpty()
        || !ProjectEditTools::bindOutput(call.outputDirectory,call.outputDriveIdentity,ws.pins,destination)))
        return error("INVALID_WORKSPACE","Ticket output binding changed.",rel);
    const bool inScope = grant || TicketPaths::inScope(writable,rel);
    auto edit = args;
    bool wholeDraft = false;
    if (name == "ticket_stage_text") {
        if (receiptDirectory.isEmpty() || rel == "." || !inScope)
            return error("OUT_OF_SCOPE","Stage only text for files in the assigned directories.",rel);
        return stageText(call,ws,receiptDirectory);
    }
    if (args.contains("draft_id")) {
        const auto id=args["draft_id"].toString();
        QJsonObject row;
        if (!inScope || !loadDraft(call,ws,receiptDirectory,id,row))
            return error("INVALID_DRAFT","Expected a draft from this ticket revision and path.",rel);
        const auto original=row["args"].toObject();
        const bool staged = row["name"] == "ticket_stage_text";
        const bool full = staged ? original["kind"] == "file" : row["name"] == "ticket_create_file";
        QString text;
        if (staged) {
            if (name != "ticket_read_draft" && !full && original["kind"] != "replacement")
                return error("INCOMPLETE_DRAFT","Stage a final file or replacement chunk before committing.",rel);
            if (!assembleDraft(call,ws,receiptDirectory,id,row,cancel,text))
                return error("INVALID_DRAFT","Incomplete or inconsistent staged text.",rel);
        } else {
            const auto value=original[full?"content":"new_text"];
            if ((row["status"]!="failed" && row["status"]!="cancelled")
                || (!full && row["name"]!="ticket_apply_patch") || !value.isString())
                return error("INVALID_DRAFT","Saved write does not match the path or type.",rel);
            text=value.toString();
        }
        if (name=="ticket_read_draft") {
            const int offset=args["offset"].toInt(0);
            if (offset<0 || offset>text.size() || (offset<text.size() && text.at(offset).isLowSurrogate()))
                return error("INVALID_ARGUMENT","Invalid draft offset. Use next_offset from the previous page.",rel);
            auto page=text.mid(offset,4096);
            if (!page.isEmpty() && page.back().isHighSurrogate()) page.chop(1);
            return result(true,{{"draft_id",id},{"path",rel},{"kind",staged?original["kind"]:QJsonValue(full?"file":"replacement")},{"text",page},
                {"length",text.size()},{"next_offset",offset+page.size()<text.size()?offset+page.size():-1}});
        }
        const auto field=name=="ticket_create_file"?"content":"new_text";
        if (args.contains(field) || (name=="ticket_create_file" && !full))
            return error("INVALID_ARGUMENT","Supply either saved draft_id or inline text of the appropriate kind.",rel);
        wholeDraft=full && name=="ticket_apply_patch" && !args.contains("old_text") && !args.contains("start_line") && !args.contains("end_line");
        edit.remove("draft_id");
        edit[field]=text;
    }
    if (grant) {
        if (name != "ticket_create_file" || edit.size() != 2 || !edit["content"].isString())
            return error("INVALID_ARGUMENT","Supply the new output file's content or a complete file draft.",rel);
        return ProjectEditTools::execute(ws.root,name,edit,cancel,MaxFileBytes,std::move(ws.pins),
                                         call.outputDirectory,nullptr,call.cancelled.get(),std::move(destination));
    }
    WorkspaceAccess ledger, target;
    if (IIsolatedCommand::IsFileEdit(name)) {
        if (rel=="." || !TicketPaths::inScope(writable,rel))
            return error("OUT_OF_SCOPE","Path is outside this ticket's writable directories.",rel);
        ws.rpcCancelled = call.cancelled.get();
        const auto stopped = [&] { return ws.stopped(cancel); };
        const auto blocked = [&](const WorkspaceAccess& lock) {
            return stopped() ? error("CANCELLED","Operation cancelled.",rel)
                             : error(lock.busy() ? "WORKSPACE_BUSY" : "LOCK_UNAVAILABLE",lock.reason(),rel);
        };
        if (!ws.liveLedger.isEmpty() && !ledger.acquire(ws.liveLedger,WorkspaceAccess::Write,stopped,WorkspaceAccess::WriteWaitMs))
            return blocked(ledger);
        if (!target.acquire(ws.pins.lockPath(QDir(ws.root).filePath(rel)),WorkspaceAccess::Write,stopped,WorkspaceAccess::WriteWaitMs))
            return blocked(target);
        if (stopped()) return error("CANCELLED","Operation cancelled.",rel);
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
        if (!matcher.isValid()) return error("INVALID_ARGUMENT","Expected a valid basename wildcard.",rel);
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
        },stopped,failure,seen,ws.drive())) return error(cancel.load()?"CANCELLED":"READ_FAILED",failure,rel);
        return result(true,{{"path",rel},{"matches",matches},{"truncated",stopped}});
    }
    const auto read=ProjectReadTools::Execute(ws.root,name.mid(7),args,cancel,true,{},nullptr,
                                              ws.drive() ? ws.drive()->identity() : QString{},ws.drive());
    if (!read.success) return error(cancel.load()?"CANCELLED":"READ_FAILED",read.text,rel);
    // The reader has already measured and serialized the entire public page.
    if (name=="ticket_read_file") return read;
    auto details=read.details;
    details.insert("path",rel);
    return result(true,details);
}
}
