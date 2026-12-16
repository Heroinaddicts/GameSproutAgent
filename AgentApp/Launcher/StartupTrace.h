#pragma once

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <optional>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace AgentApp::StartupTrace {

// Available before QApplication exists and after it has been destroyed.
inline bool enabled() noexcept {
#ifdef AGENTAPP_TEST_HOST
    static const bool active = [] {
#ifdef _MSC_VER
        char value[2]{};
        std::size_t size = 0;
        return getenv_s(&size, value, sizeof(value), "AGENTAPP_STARTUP_TRACE") == 0 &&
               size == sizeof(value) && value[0] == '1';
#else
        const char* value = std::getenv("AGENTAPP_STARTUP_TRACE");
        return value && value[0] == '1' && value[1] == '\0';
#endif
    }();
    return active;
#else
    return false;
#endif
}

// Only fixed phase/event labels and numeric fields belong here. Plugin file
// names, command lines and exception messages can contain private data.
inline void mark(const char* phase, const char* event, std::size_t module = 0,
                 std::optional<int> code = {}) noexcept {
    if (!enabled()) return;
    using Clock = std::chrono::steady_clock;
    static const auto start = Clock::now();
#ifdef _WIN32
    static const auto pid = _getpid();
#else
    static const auto pid = getpid();
#endif
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    char extra[48]{};
    if (module) std::snprintf(extra, sizeof(extra), " module=%zu", module);
    else if (code) std::snprintf(extra, sizeof(extra), " exit_code=%d", *code);
    std::fprintf(stderr, "AgentApp startup pid=%lld phase=%s event=%s elapsed_ms=%lld%s\n",
                 static_cast<long long>(pid), phase, event, static_cast<long long>(ms), extra);
    std::fflush(stderr);
}

class Phase {
public:
    explicit Phase(const char* name, std::size_t module = 0) noexcept
        : name_(name && enabled() ? name : nullptr), module_(module) {
        if (name_) mark(name_, "begin", module_);
    }
    ~Phase() {
        if (name_) mark(name_, failed_ || std::uncaught_exceptions() ? "failed" : "end", module_);
    }
    Phase(const Phase&) = delete;
    Phase& operator=(const Phase&) = delete;
    void fail() noexcept { failed_ = true; }

private:
    const char* name_;
    std::size_t module_;
    bool failed_ = false;
};

template<class Action>
bool check(const char* name, Action action) {
    Phase phase(name);
    if (action()) return true;
    phase.fail();
    return false;
}

inline int finish(const char* phase, int code) noexcept {
    mark(phase, code == EXIT_SUCCESS ? "end" : "failed", 0, code);
    return code;
}

} // namespace AgentApp::StartupTrace
