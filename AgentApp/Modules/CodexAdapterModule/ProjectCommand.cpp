#include "ProjectCommand.h"
#include <QDir>
#include <QFileInfo>
#include <QRegularExpression>
#include <QStandardPaths>

namespace ProjectCommand {
QJsonObject Definition() {
    const QJsonObject array{{"type", "array"}, {"items", QJsonObject{{"type", "string"}}}, {"minItems", 1}, {"maxItems", 40}};
    return {{"name", "run_project_command"},
            {"description", "Request one human approval to execute a project CMake or CTest command in the project root. "
                            "Use argv (no shell), e.g. [\"ctest\",\"--test-dir\",\"build\",\"--output-on-failure\"], "
                            "[\"cmake\",\"-S\",\".\",\"-B\",\"build\"], [\"cmake\",\"--build\",\"build\"] "
                            "or [\"cmake\",\"-P\",\"test.cmake\"]. "
                            "The response includes output and exit code. Respect a denial or cancellation; do not retry."},
            {"inputSchema", QJsonObject{{"type","object"}, {"additionalProperties",false},
                {"properties", QJsonObject{{"command",array}, {"reason",QJsonObject{{"type","string"}}}}},
                {"required",QJsonArray{"command","reason"}}}}};
}

bool Parse(const ProjectToolCall& call, QStringList& command, QString& reason, QString& error) {
    const auto args = call.arguments;
    reason = args["reason"].toString().trimmed();
    const auto argv = args["command"].toArray();
    error = QStringLiteral("命令须提供用途和有效的 CMake/CTest 参数列表。");
    if (args.size() != 2 || reason.isEmpty() || reason.size() > 1000 || argv.isEmpty() || argv.size() > 40) return false;
    static const QRegularExpression controls(QStringLiteral("[\\p{Cc}\\p{Cf}]"));
    for (const auto item : argv) {
        if (!item.isString() || item.toString().size() > 4096 || item.toString().contains(controls)) return false;
        command << item.toString();
    }
    if (reason.contains(controls)) return false;
    auto name = command.first().toLower();
    if (name.endsWith(".exe")) name.chop(4);
    if (name != "cmake" && name != "ctest") return false;
    const auto canonicalRoot = QFileInfo(call.cwd).canonicalFilePath();
    if (canonicalRoot.isEmpty() || QDir::cleanPath(call.cwd) != canonicalRoot) {
        error = QStringLiteral("原工作区已移走或被链接替换。");
        return false;
    }
    const auto inProject = [&canonicalRoot](const QString& target, bool directory, bool mayCreate = false) {
        const auto relative = QDir::fromNativeSeparators(target);
        if (relative.isEmpty() || relative.startsWith('/') || QDir::isAbsolutePath(relative) ||
            relative.contains(':') || relative.startsWith('-')) return false;
        QString path = canonicalRoot;
        const QString rootPrefix = canonicalRoot.endsWith('/') ? canonicalRoot : canonicalRoot + '/';
        static const QRegularExpression invalid(QStringLiteral(R"([<>:"|?*])"));
        static const QRegularExpression device(QStringLiteral(R"(^(CON|PRN|AUX|NUL|CONIN\$|CONOUT\$|(COM|LPT)[0-9¹²³])(\.|$))"),
                                              QRegularExpression::CaseInsensitiveOption);
        for (const auto& part : relative.split('/', Qt::SkipEmptyParts)) {
            if (part == ".") continue;
            if (part.endsWith('.') || part.endsWith(' ') || part.contains(invalid) || part.contains(device)) return false;
            if (QFileInfo(path).exists() && !QFileInfo(path).isDir()) return false;
            path = QDir(path).filePath(part);
            const QFileInfo info(path);
            if (info.isSymLink() || info.isJunction()) return false;
            if (info.exists() && !info.canonicalFilePath().startsWith(rootPrefix)) return false;
        }
        const QFileInfo info(path);
        return (mayCreate && !info.exists()) || (directory ? info.isDir() : info.isFile());
    };

    if (name == "cmake") {
        const auto mode = command.value(1);
        if (mode == "-S" || mode == "-B") {
            bool source = false, build = false;
            for (qsizetype i = 1; i < command.size(); ++i) {
                const auto opt = command[i];
                if (opt.startsWith("-DCMAKE_BUILD_TYPE=")) {
                    if (opt.endsWith('=')) return false;
                    continue;
                }
                if (++i >= command.size()) return false;
                if (opt == "-S" && !source) source = inProject(command[i], true);
                else if (opt == "-B" && !build) build = inProject(command[i], true, true);
                else if (opt == "-G" || opt == "-A") {
                    if (command[i].isEmpty() || command[i].startsWith('-')) return false;
                } else return false;
                if ((opt == "-S" && !source) || (opt == "-B" && !build)) return false;
            }
            if (!source || !build) return false;
        } else if (mode == "-P" && command.size() == 3 && inProject(command[2], false)) { /* project script */ }
        else if (mode == "--build" && command.size() >= 3 && inProject(command[2], true)) {
            for (qsizetype i = 3; i < command.size(); ++i) {
                const auto option = command[i];
                if (option != "--config" && option != "--target" && option != "--parallel" && option != "-j") return false;
                if (++i >= command.size() || command[i].isEmpty() || command[i].startsWith('-')) return false;
            }
        } else if (!(mode == "--version" && command.size() == 2) &&
                   !(mode == "-E" && command.size() >= 3 &&
                     (command[2] == "echo" || command[2] == "true" || command[2] == "false"))) return false;
    } else {
        for (qsizetype i = 1; i < command.size(); ++i) {
            const auto arg = command[i];
            if (arg == "--output-on-failure" || arg == "-N" || arg == "--version" || arg == "-V" || arg == "--verbose") continue;
            if (arg == "--test-dir") {
                if (++i >= command.size() || !inProject(command[i], true)) return false;
            } else if (arg == "-C" || arg == "--build-config" || arg == "-R" || arg == "--tests-regex" ||
                       arg == "-L" || arg == "--label-regex" || arg == "-j" || arg == "--parallel" || arg == "--timeout") {
                if (++i >= command.size() || command[i].isEmpty() || command[i].startsWith('-')) return false;
            } else return false;
        }
    }
    // Prefer the installation that built this client. Show the resolved executable in the approval.
    auto binary = QFileInfo(name == "cmake" ? QStringLiteral(AGENT_BUILD_CMAKE) : QStringLiteral(AGENT_BUILD_CTEST));
    if (!binary.isExecutable()) binary.setFile(QStandardPaths::findExecutable(name));
    const auto path = binary.canonicalFilePath();
    if (path.isEmpty() || !binary.isFile() || !binary.isExecutable()) {
        error = QStringLiteral("找不到已安装的 %1").arg(name);
        return false;
    }
    command[0] = path;
    error.clear();
    return true;
}
}
