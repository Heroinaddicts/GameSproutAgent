#pragma once

#include <QString>

#ifdef Q_OS_WIN
#include <QCryptographicHash>
#include <QDeadlineTimer>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QScopeGuard>
#include <iterator>
#include <qt_windows.h>
#include <tlhelp32.h>

namespace NativeCommandGrant {
// Only the original command host and its launcher use this rendezvous. The
// kernel supplies the two IDs. Neither ID contains a path or grants access.
inline QString channel(DWORD kernel, const QString& thread, const QString& call) {
    const auto bytes = QJsonDocument(QJsonArray{QString::number(kernel),thread,call}).toJson(QJsonDocument::Compact);
    return QStringLiteral("GameSprout-") + QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());
}
inline QString pipeName(const QString& key) { return QStringLiteral("\\\\.\\pipe\\") + key; }
inline HANDLE readyEvent(const QString& key) {
    const auto name = QStringLiteral("Local\\") + key;
    return CreateEventW(nullptr, TRUE, FALSE, reinterpret_cast<LPCWSTR>(name.utf16()));
}
inline constexpr DWORD Capacity = 256 * 1024;

inline DWORD parentId(DWORD pid) {
    const auto snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return 0;
    const auto close = qScopeGuard([&] { CloseHandle(snapshot); });
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot,&entry)) do {
        if (entry.th32ProcessID == pid) return entry.th32ParentProcessID;
    } while (Process32NextW(snapshot,&entry));
    return 0;
}

inline bool matchesImage(HANDLE process, const QString& path, quint64 earliest = 0) {
    if (!process) return false;
    FILETIME start{}, exit{}, kernel{}, user{};
    if (!GetProcessTimes(process,&start,&exit,&kernel,&user) ||
        ((quint64(start.dwHighDateTime) << 32) | start.dwLowDateTime) < earliest) return false;
    wchar_t image[32768];
    DWORD size = DWORD(std::size(image));
    return QueryFullProcessImageNameW(process,0,image,&size) &&
           QDir::fromNativeSeparators(QString::fromWCharArray(image,int(size))).compare(path,Qt::CaseInsensitive) == 0;
}

// The helper starts before item/started. Only this helper waits for the host,
// never the protocol thread. No PowerShell or scratch directory exists yet.
inline bool receive(QString& directory, QString& driveIdentity, QString& dataDirectory, QString& error) {
    directory.clear();
    driveIdentity.clear();
    dataDirectory.clear();
    error = QStringLiteral("未能核对本轮原生命令的宿主授权，未执行命令。");
    const auto thread = qEnvironmentVariable("CODEX_THREAD_ID");
    const auto call = qEnvironmentVariable("CODEX_TOOL_CALL_ID");
    if (thread.isEmpty() || call.isEmpty()) return false;
    wchar_t image[32768];
    const auto size = GetModuleFileNameW(nullptr,image,DWORD(std::size(image)));
    if (!size || size == std::size(image)) return false;
    const auto app = QDir::fromNativeSeparators(QString::fromWCharArray(image,int(size))).section('/',0,-3);
    const auto kernel = parentId(GetCurrentProcessId());
    if (!kernel || app.isEmpty()) return false;
    const auto parent = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,FALSE,kernel);
    if (!parent) return false;
    const auto closeParent = qScopeGuard([&] { CloseHandle(parent); });
    if (!matchesImage(parent,app + "/codex-runtime/codex.exe")) return false;
    const auto host = parentId(kernel);
    if (!host) return false;
    const auto key = channel(kernel,thread,call);
    const auto name = pipeName(key);
    const auto pipe = CreateNamedPipeW(reinterpret_cast<LPCWSTR>(name.utf16()),
        PIPE_ACCESS_INBOUND | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_REJECT_REMOTE_CLIENTS,1,0,Capacity,0,nullptr);
    if (pipe == INVALID_HANDLE_VALUE) return false;
    const auto closePipe = qScopeGuard([&] { CloseHandle(pipe); });
    const auto ready = readyEvent(key);
    if (!ready) return false;
    const auto closeReady = qScopeGuard([&] { CloseHandle(ready); });
    OVERLAPPED io{};
    io.hEvent = CreateEventW(nullptr,TRUE,FALSE,nullptr);
    if (!io.hEvent) return false;
    const auto closeIo = qScopeGuard([&] { CloseHandle(io.hEvent); });
    const QDeadlineTimer deadline(10000);
    DWORD count = 0;
    const auto finish = [&] {
        if (WaitForSingleObject(io.hEvent,DWORD(deadline.remainingTime())) == WAIT_OBJECT_0)
            return GetOverlappedResult(pipe,&io,&count,FALSE) != FALSE;
        CancelIoEx(pipe,&io);
        GetOverlappedResult(pipe,&io,&count,TRUE);
        return false;
    };
    if (ConnectNamedPipe(pipe,&io) || GetLastError() != ERROR_IO_PENDING) return false;
    SetEvent(ready);
    if (!finish()) return false;
    ULONG sender = 0;
    if (!GetNamedPipeClientProcessId(pipe,&sender) || sender != host) return false;
    QByteArray bytes(int(Capacity),Qt::Uninitialized);
    ResetEvent(io.hEvent);
    if (!ReadFile(pipe,bytes.data(),Capacity,&count,&io) && (GetLastError() != ERROR_IO_PENDING || !finish()))
        return false;
    bytes.resize(count);
    const auto grant = QJsonDocument::fromJson(bytes).array();
    if (grant.size() != 6 || grant.at(0) != thread || grant.at(1).toString().isEmpty() || grant.at(2) != call ||
        !QDir::isAbsolutePath(grant.at(3).toString()) || !grant.at(4).isString()) return false;
    // Private lease ledger only. Never copy this root to the shell environment.
    const auto data = QDir::fromNativeSeparators(grant.at(5).toString());
    if (!QDir::isAbsolutePath(data) || data.mid(1,2) != ":/" || !data.isValidUtf16() ||
        data.contains(QChar::Null) || QDir::cleanPath(data) != data) return false;
    directory = grant.at(3).toString();
    driveIdentity = grant.at(4).toString();
    dataDirectory = data;
    if (driveIdentity.isEmpty()) driveIdentity = QStringLiteral("");
    error.clear();
    return true;
}
} // namespace NativeCommandGrant
#endif
