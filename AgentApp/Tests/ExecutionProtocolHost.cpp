#include <cstdlib>
#ifdef _WIN32
#include <windows.h>
#include <string>
int wmain(int argc, wchar_t** argv) {
    // Stand in for the shell in the offline native recovery test. No script
    // interpreter or subprocess: every invocation leaves a countable receipt.
    const std::wstring program=argv[0];
    if (program.substr(program.find_last_of(L"\\/")+1)==L"powershell.exe") {
        wchar_t exe[MAX_PATH];
        const DWORD size=GetModuleFileNameW(nullptr,exe,MAX_PATH);
        if (!size || size>=MAX_PATH) return 2;
        const auto log=std::wstring(exe,size)+L".calls";
        const auto file=CreateFileW(log.c_str(),FILE_APPEND_DATA,FILE_SHARE_READ|FILE_SHARE_WRITE,
                                    nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
        if (file==INVALID_HANDLE_VALUE) return 3;
        const bool expected=argc>=2 && std::wstring(argv[argc-1]).find(L"fixture-receipt-only")!=std::wstring::npos;
        DWORD written=0;
        const bool saved=WriteFile(file,expected ? "+" : "!",1,&written,nullptr) && written==1;
        CloseHandle(file);
        if (!expected || !saved) return 4;
        constexpr char result[]="offline-receipt-verified\n";
        return WriteFile(GetStdHandle(STD_OUTPUT_HANDLE),result,sizeof(result)-1,&written,nullptr) ? 0 : 5;
    }
    if (_wgetenv(L"AGENT_SESSION_ROUTE_PHASE")) {
        for (int i = 1; i < argc; ++i)
            if (std::wstring(argv[i]).find(L"model_providers.gamesprout=") == 0)
                _wputenv_s(L"AGENT_PROTOCOL_PROVIDER", argv[i]);
    }
    const auto* python = _wgetenv(L"AGENT_PROTOCOL_PYTHON");
    const auto* script = _wgetenv(L"AGENT_PROTOCOL_SCRIPT");
    if (!python || !script) return 1;
    std::wstring command = L"\"" + std::wstring(python) + L"\" -B -u \"" + script + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION child{};
    if (!CreateProcessW(python, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &startup, &child)) return 1;
    CloseHandle(child.hThread);
    WaitForSingleObject(child.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(child.hProcess, &code);
    CloseHandle(child.hProcess);
    return static_cast<int>(code);
}
#else
#include <unistd.h>
#include <string>
int main(int argc, char** argv) {
    if (std::getenv("AGENT_SESSION_ROUTE_PHASE")) {
        for (int i = 1; i < argc; ++i)
            if (std::string(argv[i]).find("model_providers.gamesprout=") == 0)
                setenv("AGENT_PROTOCOL_PROVIDER", argv[i], 1);
    }
    const auto* python = std::getenv("AGENT_PROTOCOL_PYTHON");
    const auto* script = std::getenv("AGENT_PROTOCOL_SCRIPT");
    if (python && script) execl(python, python, "-B", "-u", script, static_cast<const char*>(nullptr));
    return 1;
}
#endif
