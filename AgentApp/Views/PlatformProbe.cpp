#include "../Modules/Shared/PlatformCapabilities.h"
#include <QCoreApplication>
#include <QJsonDocument>
#include <cstdio>

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    const auto report = QJsonDocument(PlatformCapabilities::probe()).toJson(QJsonDocument::Compact);
    const auto length = static_cast<std::size_t>(report.size());
    return std::fwrite(report.constData(), 1, length, stdout) == length ? 0 : 1;
}
