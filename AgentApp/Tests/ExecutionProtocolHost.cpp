#include <cstdlib>
#ifdef _WIN32
#include <windows.h>
#include <string>
int wmain(int argc, wchar_t** argv) {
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
