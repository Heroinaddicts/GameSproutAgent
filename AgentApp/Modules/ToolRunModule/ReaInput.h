#pragma once

#include "../Shared/CommandScratch.h"
#include "../Shared/ProjectOutputPath.h"
#include "../Shared/TicketPaths.h"
#include <QCryptographicHash>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <functional>
#ifdef Q_OS_UNIX
#include <sys/stat.h>
#endif

namespace ReaInput {
constexpr int MaxBytes=32*1024*1024;
constexpr int MaxEntries=512;

inline bool allowed(const QString& target) {
    static const QRegularExpression sensitive(QStringLiteral(
        R"((?:^|/)(?:secrets?|tokens?|passwords?|auth|keystore|wallet)(?:[./]|$)|\.(?:kdbx|keystore|ppk)$)"),
        QRegularExpression::CaseInsensitiveOption);
    return target!="." && !ProjectOutputPath::isReserved(target) && TicketPaths::safeRelative(target)
        && TicketPaths::allowedName(target) && !sensitive.match(target).hasMatch() && target.isValidUtf16();
}

inline bool ordinaryFile(const QString& root,const QFile& file,const ProjectFileAccess::DriveBinding* drive = nullptr) {
    if (!ProjectFileAccess::openedWithin(root,file,drive)) return false;
#ifdef Q_OS_WIN
    BY_HANDLE_FILE_INFORMATION info{};
    const auto handle = reinterpret_cast<HANDLE>(_get_osfhandle(file.handle()));
    return GetFileInformationByHandle(handle,&info) && info.nNumberOfLinks==1
        && !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT))
        && ProjectFileAccess::handlePath(handle,drive)==file.fileName();
#elif defined(Q_OS_UNIX)
    struct stat info{};
    return ::fstat(file.handle(),&info)==0 && S_ISREG(info.st_mode) && info.st_nlink==1;
#else
    return false;
#endif
}
// The package never sees the real directory. Recreate only a checked, bounded
// subtree inside this call's scratch lease. A single rejected entry aborts the
// snapshot, rather than passing an edited layout to the provider as complete.
struct Snapshot {
    QString path, digest;
    int files=0;
    qint64 bytes=0;
};

inline QString snapshot(const QString& root,const QString& target,const CommandScratch& scratch,
                        const std::function<bool()>& stop,Snapshot& out,const ProjectFileAccess::DriveBinding* drive) {
    const auto base=ProjectFileAccess::resolve(root,target);
    if (base.isEmpty() || !QFileInfo(base).isDir()) return "INVALID_DIRECTORY";
    const auto privateRoot=scratch.filePath("layout");
    if (!QDir().mkdir(privateRoot)) return "REA_INPUT_FAILED";
    QElapsedTimer timer;
    timer.start();
    QJsonObject manifest;
    const auto walk=[&](auto&& self,const QString& tail,int depth)->QString {
        if (depth>16) return "DIRECTORY_LIMIT";
        const auto rel=tail.isEmpty() ? target : target+"/"+tail;
        const auto current=ProjectFileAccess::resolve(root,rel);
        if (current.isEmpty() || !QFileInfo(current).isReadable()) return "UNREADABLE";
        ProjectFileAccess::Directory pinned(current,drive);
        if (pinned.resolved!=current || !ProjectFileAccess::within(base,current)) return "OUT_OF_SCOPE";
        QDirIterator entries(current,QDir::AllEntries|QDir::NoDotAndDotDot|QDir::Hidden|QDir::System);
        while (entries.hasNext()) {
            if (stop()) return "CANCELLED";
            if (timer.elapsed()>15000 || manifest.size()>=MaxEntries) return "DIRECTORY_LIMIT";
            entries.next();
            const auto entry=entries.fileInfo();
            if (ProjectFileAccess::inScratch(entry.fileName())) continue;
            const auto name=tail.isEmpty() ? entry.fileName() : tail+"/"+entry.fileName();
            const auto projectPath=target+"/"+name;
            if (!allowed(projectPath) || ProjectFileAccess::isLink(entry) || manifest.contains(name))
                return "OUT_OF_SCOPE";
            const auto source=ProjectFileAccess::resolve(root,projectPath);
            const auto dest=scratch.filePath("layout/"+name);
            if (source.isEmpty() || dest.isEmpty() || !ProjectFileAccess::within(base,source)) return "OUT_OF_SCOPE";
            if (entry.isDir()) {
                if (!QDir().mkdir(dest)) return "REA_INPUT_FAILED";
                manifest.insert(name,"directory");
                const auto error=self(self,name,depth+1);
                if (!error.isEmpty()) return error;
                continue;
            }
            if (!entry.isFile()) return "OUT_OF_SCOPE";
            QFile from(source),to(dest);
            if (!from.open(QIODevice::ReadOnly)) return "UNREADABLE";
            if (!ordinaryFile(base,from,drive)) return "OUT_OF_SCOPE";
            const auto length=from.size();
            if (length<0 || length>MaxBytes-out.bytes) return "DIRECTORY_LIMIT";
            if (!to.open(QIODevice::WriteOnly|QIODevice::NewOnly) || !ordinaryFile(privateRoot,to,scratch.drive()))
                return "REA_INPUT_FAILED";
            QCryptographicHash hash(QCryptographicHash::Sha256);
            for (qint64 left=length;left>0;) {
                if (stop()) return "CANCELLED";
                if (timer.elapsed()>15000) return "DIRECTORY_LIMIT";
                const auto chunk=from.read(qMin<qint64>(left,128*1024));
                if (chunk.isEmpty() || from.error()!=QFile::NoError || to.write(chunk)!=chunk.size())
                    return "REA_INPUT_FAILED";
                hash.addData(chunk);
                left-=chunk.size();
            }
            if (!to.flush() || to.size()!=length) return "REA_INPUT_FAILED";
            if (from.size()!=length || !ordinaryFile(base,from,drive)) return "VERSION_CHANGED";
            manifest.insert(name,QString::fromLatin1(hash.result().toHex()));
            ++out.files;
            out.bytes+=length;
        }
        return {};
    };
    const auto error=walk(walk,{},0);
    if (!error.isEmpty()) return error;
    if (out.files==0) return "INVALID_DIRECTORY";
    out.path=QDir::toNativeSeparators(privateRoot);
    const auto payload=QJsonDocument(manifest).toJson(QJsonDocument::Compact);
    out.digest=QString::fromLatin1(QCryptographicHash::hash(payload,QCryptographicHash::Sha256).toHex());
    return {};
}
} // namespace ReaInput
