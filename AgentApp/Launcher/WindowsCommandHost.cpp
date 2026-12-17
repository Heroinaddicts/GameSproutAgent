// Private CODEX_POWERSHELL_PATH entry point. Codex owns the command, working
// directory, pipes, cancellation and receipt. Keep the per-command lease for
// the lifetime of the entire PowerShell job.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include "../Modules/Shared/CommandScratch.h"
#include "../Modules/Shared/NativeCommandEnvironment.h"
#include "../Modules/Shared/NativeCommandGrant.h"

#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

namespace {
namespace Native = NativeCommandEnvironment::detail;

int failure(const char* stage, DWORD code = GetLastError()) {
    std::fprintf(stderr, "GameSproutCommandHost: %s failed (Win32 %lu)\n", stage, code);
    return 125;
}

QString machinePath(const wchar_t* key, const wchar_t* value) {
    // Don't expand environment variables in installation paths.
    wchar_t path[32768]{};
    DWORD bytes = sizeof(path);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key, value,
                     RRF_SUBKEY_WOW6464KEY | RRF_RT_REG_SZ | RRF_NOEXPAND, nullptr, path, &bytes) != ERROR_SUCCESS)
        return {};
    const auto folder = QDir::fromNativeSeparators(QString::fromWCharArray(path));
    if (folder.isEmpty() || !Native::localDirectory(folder)) return {};
    return QDir::cleanPath(folder);
}

void addTool(QStringList& paths, const QString& base, const QString& relative) {
    if (base.isEmpty()) return;
    const auto tool = ProjectFileAccess::resolve(base, relative);
    if (tool.isEmpty() || !QFileInfo(tool).isFile()) return;
    const auto folder = QFileInfo(tool).absolutePath();
    const auto native = QDir::toNativeSeparators(folder);
    if (!paths.contains(native, Qt::CaseInsensitive) && Native::localDirectory(folder)) paths.append(native);
}

std::wstring childEnvironment(const QString& system, const CommandScratch& scratch) {
    QProcessEnvironment env;
    auto paths = Native::systemPaths(env, system);
    constexpr auto key = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion";
    const auto programs = machinePath(key, L"ProgramFilesDir");
    const auto programs32 = machinePath(key, L"ProgramFilesDir (x86)");
    if (!programs.isEmpty()) {
        env.insert("ProgramFiles", QDir::toNativeSeparators(programs));
        env.insert("ProgramW6432", QDir::toNativeSeparators(programs));
    }
    if (!programs32.isEmpty()) env.insert("ProgramFiles(x86)", QDir::toNativeSeparators(programs32));
    addTool(paths, machinePath(L"SOFTWARE\\GitForWindows", L"InstallPath"), "cmd/git.exe");
    for (const auto& base : {programs, programs32}) {
        if (base.isEmpty()) continue;
        for (const auto* name : {"dotnet/dotnet.exe", "Git/cmd/git.exe", "CMake/bin/cmake.exe",
                                 "Go/bin/go.exe", "nodejs/node.exe", "LLVM/bin/clang.exe"})
            addTool(paths, base, name);
        const auto installed = QDir(base).entryList({"Python3*"}, QDir::Dirs | QDir::NoSymLinks,
                                                     QDir::Name | QDir::Reversed);
        for (const auto& folder : installed) addTool(paths, base, folder + "/python.exe");
    }
    env.insert("PATH", paths.join(';'));
    env.insert("OS", "Windows_NT");
    env.insert("PSModulePath", QDir::toNativeSeparators(system + "/WindowsPowerShell/v1.0/Modules"));
    env.insert("GIT_CONFIG_GLOBAL", "NUL");
    env.insert("GIT_CONFIG_NOSYSTEM", "1");
    env.insert("GIT_TERMINAL_PROMPT", "0");
    env.insert("PYTHONNOUSERSITE", "1");
    env.insert("PYTHONDONTWRITEBYTECODE", "1");
    env.insert("DOTNET_NOLOGO", "1");
    env.insert("DOTNET_CLI_TELEMETRY_OPTOUT", "1");
    env.insert("DOTNET_SKIP_FIRST_TIME_EXPERIENCE", "1");
    scratch.apply(env);

    // CreateProcessW expects a sorted UTF-16 block with two trailing NULs.
    auto names = env.keys();
    names.sort(Qt::CaseInsensitive);
    std::wstring result;
    for (const auto& name : names) {
        result += (name + '=' + env.value(name)).toStdWString();
        result.push_back(L'\0');
    }
    return result; // std::wstring supplies the final terminator.
}

std::wstring commandLine(const std::wstring& executable, bool noProfile) {
    // Replace only argv[0]. Requoting the decoded argv would change nested
    // PowerShell quotes, empty strings or backslashes in a -Command argument.
    const auto* tail = GetCommandLineW();
    bool quoted = false;
    while (*tail && (quoted || (*tail != L' ' && *tail != L'\t'))) {
        if (*tail == L'"') quoted = !quoted;
        ++tail;
    }
    return L"\"" + executable + L"\"" + (noProfile ? L"" : L" -NoProfile") + tail;
}

HANDLE standardStream(DWORD id) {
    const auto source = GetStdHandle(id);
    if (!source || source == INVALID_HANDLE_VALUE) {
        SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        return CreateFileW(L"NUL", id == STD_INPUT_HANDLE ? GENERIC_READ : GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, &security, OPEN_EXISTING, 0, nullptr);
    }
    HANDLE copy = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), source, GetCurrentProcess(), &copy, 0, TRUE, DUPLICATE_SAME_ACCESS))
        return INVALID_HANDLE_VALUE;
    return copy;
}

// A successful shell can leave background processes holding files open.
// KILL_ON_JOB_CLOSE also handles a killed host, but closing the handle alone
// does not let us observe when it is safe to release the lease on normal exit.
bool stopJob(HANDLE job) {
    if (!TerminateJobObject(job, ERROR_CANCELLED)) return false;
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION accounting{};
    for (;;) {
        if (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation,
                                       &accounting, sizeof(accounting), nullptr)) return false;
        if (!accounting.ActiveProcesses) return true;
        Sleep(1);
    }
}

int run(const std::wstring& executable, std::wstring args, std::wstring environment,
        CommandScratch& scratch) {
    const auto job = CreateJobObjectW(nullptr, nullptr);
    if (!job) return failure("create job");
    const auto closeJob = qScopeGuard([&] { CloseHandle(job); });
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
        return failure("set job limits");

    HANDLE streams[3]{};
    const auto closeStreams = qScopeGuard([&] {
        for (auto stream : streams) if (stream && stream != INVALID_HANDLE_VALUE) CloseHandle(stream);
    });
    for (const auto id : {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE}) {
        auto& stream = streams[STD_INPUT_HANDLE - id];
        stream = standardStream(id);
        if (stream == INVALID_HANDLE_VALUE) return failure("copy standard stream");
    }

    // The process must be born inside the job. An asynchronous turn interrupt
    // can kill this host even between CreateProcess and an explicit assignment.
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 2, 0, &size);
    if (!size) return failure("size process attributes");
    std::vector<BYTE> buffer(size);
    const auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buffer.data());
    if (!InitializeProcThreadAttributeList(attributes, 2, 0, &size)) return failure("init process attributes");
    const auto clear = qScopeGuard([&] { DeleteProcThreadAttributeList(attributes); });
    HANDLE jobs[]{job};
    if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, jobs, sizeof(jobs), nullptr, nullptr) ||
        !UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, streams, sizeof(streams), nullptr, nullptr))
        return failure("bind job and streams");
    STARTUPINFOEXW start{};
    start.StartupInfo.cb = sizeof(start);
    start.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    start.StartupInfo.hStdInput = streams[0];
    start.StartupInfo.hStdOutput = streams[1];
    start.StartupInfo.hStdError = streams[2];
    start.lpAttributeList = attributes;
    PROCESS_INFORMATION child{};
    const DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW;
    // Keep the checked directory in place until the whole job has stopped.
    if (!scratch.pinForExecution()) return failure("validate command scratch", ERROR_DIRECTORY);
    if (!CreateProcessW(executable.c_str(), args.data(), nullptr, nullptr, TRUE, flags, environment.data(),
                        nullptr, &start.StartupInfo, &child)) return failure("start Windows PowerShell");
    CloseHandle(child.hThread);
    const auto closeProcess = qScopeGuard([&] { CloseHandle(child.hProcess); });
    const auto waited = WaitForSingleObject(child.hProcess, INFINITE);
    const auto waitError = GetLastError();
    if (!stopJob(job)) return failure("stop PowerShell job");
    if (waited != WAIT_OBJECT_0) return failure("wait for Windows PowerShell", waitError);
    DWORD code = 0;
    if (!GetExitCodeProcess(child.hProcess, &code)) return failure("read PowerShell exit code");
    return static_cast<int>(code);
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    const auto system = Native::systemDirectory();
    if (system.isEmpty() || !Native::localDirectory(system)) return failure("locate System32", ERROR_PATH_NOT_FOUND);
    const auto executable = Native::powershell(system);
    if (ProjectFileAccess::resolve(system, QDir(system).relativeFilePath(executable)).isEmpty() ||
        !QFileInfo(executable).isFile()) return failure("locate Windows PowerShell", ERROR_FILE_NOT_FOUND);
    CommandScratch::Target target;
    QString error;
    if (!NativeCommandGrant::receive(target.directory, target.driveIdentity, target.dataDirectory, error)) {
        std::fprintf(stderr, "GameSproutCommandHost: %s\n", error.toUtf8().constData());
        return 125;
    }
    CommandScratch scratch(target);
    if (!scratch.isValid()) return failure("prepare command scratch", ERROR_CANNOT_MAKE);
    const auto program = QDir::toNativeSeparators(executable).toStdWString();
    const bool noProfile = argc > 1 && _wcsicmp(argv[1], L"-NoProfile") == 0;
    return run(program, commandLine(program, noProfile), childEnvironment(system, scratch), scratch);
}
