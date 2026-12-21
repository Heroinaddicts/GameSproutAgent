#pragma once

#ifndef AGENTAPP_TEST_HOST
#error TestHostBootstrap is reserved for AgentAppTestHost
#endif

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QVariant>

#include <cstdio>
#include <filesystem>
#include <optional>

namespace AgentApp {

class TestHostBootstrap {
public:
    bool configure() {
        auto* app = QCoreApplication::instance();
        QString data = path("AGENTAPP_DATA_DIR");
        if (data.isEmpty()) {
            temporary_.emplace();
            if (!temporary_->isValid()) return fail("cannot create an isolated data directory");
            data = temporary_->path();
        }
        if (!absolute(data)) return fail("AGENTAPP_DATA_DIR must be absolute");
        app->setProperty("agentapp.dataDirectory", data);

        const auto codex = path("AGENTAPP_CODEX_EXE");
        const auto rea = path("AGENTAPP_REA_ROOT");
        if (!codex.isEmpty()) {
            if (!absolute(codex)) return fail("AGENTAPP_CODEX_EXE must be absolute");
            if (!bundled(codex)) app->setProperty("agentapp.codexProgram", codex);
        }
        if (!rea.isEmpty()) {
            if (!absolute(rea)) return fail("AGENTAPP_REA_ROOT must be absolute");
            app->setProperty("agentapp.reaRoot", rea);
        }
        app->setProperty("agentapp.toolTrace", qEnvironmentVariable("AGENTAPP_TOOL_TRACE") == QStringLiteral("1"));
        return true;
    }

    static bool uiTiming() { return qEnvironmentVariableIntValue("AGENTAPP_UI_TIMING") == 1; }

private:
    static QString path(const char* name) { return QDir::fromNativeSeparators(qEnvironmentVariable(name)); }
    static bool absolute(const QString& path) { return QFileInfo(path).filesystemFilePath().is_absolute(); }

    static bool bundled(const QString& program) {
        QDir dir(QCoreApplication::applicationDirPath());
#ifdef Q_OS_WIN
        const auto installed = dir.filePath(QStringLiteral("codex-runtime/codex.exe"));
        constexpr auto sensitivity = Qt::CaseInsensitive;
#else
        const auto installed = dir.filePath(QStringLiteral("codex-runtime/codex"));
        constexpr auto sensitivity = Qt::CaseSensitive;
#endif
        if (QDir::cleanPath(program).compare(installed, sensitivity) == 0) return true;
        std::error_code error;
        return std::filesystem::equivalent(QFileInfo(program).filesystemFilePath(),
                                           QFileInfo(installed).filesystemFilePath(), error);
    }

    static bool fail(const char* message) {
        std::fprintf(stderr, "AgentAppTestHost: %s.\n", message);
        return false;
    }

    std::optional<QTemporaryDir> temporary_;
};

} // namespace AgentApp
