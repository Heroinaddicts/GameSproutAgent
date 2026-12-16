#pragma once
#include <QUrl>
#include <algorithm>

// Native compaction, the budget view and the relay snapshot use this policy.
namespace ContextWindowPolicy {
inline constexpr int InputMargin = 8;
inline constexpr int RemoteFallback = 131072;
inline bool deepSeekEndpoint(const QString& baseUrl) {
    const QUrl url(baseUrl);
    const auto path = url.adjusted(QUrl::StripTrailingSlash).path();
    return url.scheme() == "https" && url.host() == "api.deepseek.com" && url.port(443) == 443 &&
           (path.isEmpty() || path == "/" || path == "/v1");
}

struct Limits {
    int window;
    int reserve;

    int input() const { return std::max(0, window - reserve - InputMargin); }
    int compact(qint64 configured = 0) const {
        // Leave space for growth between native usage samples (tool results,
        // instructions and the next message). A single oversize input still
        // has to pass the relay's own preflight.
        const int headroom = std::min(window / 20, 4096);
        const int threshold = std::min(int(qint64(window) * 9 / 10), std::max(0, input() - headroom));
        return configured > 0 && configured < threshold ? int(configured) : threshold;
    }
};

inline Limits limits(int capacity, int target, bool deepseek, int capability = 0, int budget = 0) {
    const int window = target > 0 ? std::min(capacity, target) : capacity;
    const int automatic = deepseek && window >= 65536 ? 16384 : 4096;
    return {window, std::min({window / 4, capability > 0 ? capability : automatic, budget > 0 ? budget : window})};
}
}
