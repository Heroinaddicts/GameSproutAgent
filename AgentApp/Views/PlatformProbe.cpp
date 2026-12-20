#include "../Modules/Shared/PlatformCapabilities.h"
#include <QCoreApplication>
#include <QJsonDocument>
#include <cstdio>
#include <functional>
#ifdef Q_OS_MACOS
#include <cerrno>
#include <poll.h>
#include <unistd.h>
#endif

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    std::function<bool()> cancelled;
#ifdef Q_OS_MACOS
    // The UI keeps an otherwise empty pipe open for the lifetime of the request.
    // Standalone checks may legitimately run with standard input at EOF.
    if (app.arguments().contains(QStringLiteral("--watch-owner"))) {
        cancelled = [] {
            pollfd owner{STDIN_FILENO, POLLIN, 0};
            const int result = ::poll(&owner, 1, 0);
            return result > 0 || (result < 0 && errno != EINTR);
        };
    }
#endif
    const auto report = QJsonDocument(PlatformCapabilities::probe(cancelled)).toJson(QJsonDocument::Compact);
    const auto length = static_cast<std::size_t>(report.size());
    return std::fwrite(report.constData(), 1, length, stdout) == length ? 0 : 1;
}
