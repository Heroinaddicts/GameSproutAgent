#include "ProjectReadTools.h"
#include "WslDiagnostics.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#ifdef Q_OS_WIN
#include <QProcess>
#endif
#include <cstdio>
#include <stdexcept>

void exerciseTicketFiles();

namespace {
void expect(bool condition, const char* check) {
    if (!condition) throw std::runtime_error(check);
}
void write(const QString& path, const QByteArray& contents) {
    QFile file(path);
    expect(file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size(), "Could not make test file");
}
void exercise() {
    QTemporaryDir fixture;
    expect(fixture.isValid(), "Could not make isolated directory");
    QDir temp(fixture.path());
    expect(temp.mkpath("project/src") && temp.mkpath("project/.git") && temp.mkpath("other"), "Could not make subdirectories");
    const auto root = temp.filePath("project");
    write(temp.filePath("project/src/example.cpp"), QStringLiteral("头一行\r\n\r\n第三行 唯一记号\n第四行").toUtf8());
    write(temp.filePath("project/binary"), QByteArray("b\0inary", 7));
    write(temp.filePath("project/notes16"), QByteArray::fromHex("fffe41000a004200"));
    write(temp.filePath("project/.git/internal"), "HIDDEN_MARKER");
    write(temp.filePath("other/outside"), "OUTSIDE_SENTINEL");
    {
        QFile large(temp.filePath("project/large"));
        expect(large.open(QIODevice::WriteOnly) && large.resize(8 * 1024 * 1024 + 1), "Could not make size fixture");
    }
    write(temp.filePath("project/long-line"), QByteArray(30000, 'x') + "LATE_MATCH");
    std::atomic_bool cancel(false);
    const auto invoke = [&](const QString& name, const QJsonObject& args) {
        return ProjectReadTools::Execute(root, name, args, cancel);
    };
    expect(ProjectReadTools::Definitions().size() == 3, "Tool definitions missing");
    write(temp.filePath("project/pages"), QByteArray("a\n").repeated(300));
    const auto bounded = invoke("read_file", {{"path","pages"},{"start_line",81},{"line_count",220}});
    expect(bounded.success && bounded.details["lines"].toArray().size()==200 && bounded.details["next_line"]==281,
           "Oversized read must return one bounded page from requested start");
    const auto remaining = invoke("read_file", {{"path","pages"},{"start_line",281},{"line_count",1e30}});
    expect(remaining.success && remaining.details["lines"].toArray().size()==20 && remaining.details["next_line"]==0,
           "Oversized request lost the end of the file");
    expect(invoke("list_directory", {{"limit",400}}).success && invoke("search_text", {{"path","pages"},{"query","a"},{"limit",400}}).details["matches"].toArray().size()==100,
           "Large inventory requests should respect bounded output");
    const auto folders = invoke("list_directory", {});
    expect(folders.success && folders.text.contains("src/") && folders.text.contains("notes16"), "Directory listing incomplete");
    const auto page = invoke("list_directory", {{"limit", 1}});
    expect(page.success && page.text.contains("offset=1"), "Missing directory continuation");
    const auto source = invoke("read_file", {{"path", "src/example.cpp"}, {"start_line", 2}, {"line_count", 2}});
    expect(source.success && source.text.contains("src/example.cpp:2: \n")
           && source.text.contains(QStringLiteral("src/example.cpp:3: 第三行 唯一记号")) && source.text.contains("start_line=4"),
           "Numbering, unicode or read continuation incorrect");
    const auto utf16 = invoke("read_file", {{"path", "notes16"}});
    expect(utf16.success && utf16.text.contains("notes16:2: B"), "UTF-16 BOM text decoding failed");
    expect(!invoke("read_file", {{"path", "binary"}}).success, "Binary file accepted");
    expect(!invoke("read_file", {{"path", "large"}}).success, "Oversized file accepted");
    const auto longLine = invoke("search_text", {{"path", "long-line"}, {"query", "late_match"}});
    expect(longLine.success && longLine.text.size() < 1000 && longLine.text.contains("LATE_MATCH"),
           "Search excerpt omitted the late match or returned an unbounded line");
    const auto match = invoke("search_text", {{"query", QStringLiteral("唯一记号")}});
    expect(match.success && match.text.contains(QStringLiteral("src/example.cpp:3: 第三行 唯一记号")), "Missing source evidence");
    const auto hidden = invoke("search_text", {{"query", "HIDDEN_MARKER"}});
    expect(hidden.success && !hidden.text.contains("HIDDEN_MARKER"), "VCS metadata searched recursively");

    for (const auto& suspicious : QStringList{"../other/outside", "src/../../other", "//server/share", "C:/", "C:relative",
             "//?/C:/hidden", "src/example.cpp:secret", "NUL.txt", "CONIN$", QStringLiteral("COM¹.log"), "src/.. "}) {
        expect(!invoke("read_file", {{"path", suspicious}}).success, "Invalid Windows or escaping path accepted");
    }
    expect(!invoke("read_file", {{"path", "src/example.cpp"}, {"line_count", 2.5}}).success, "Fractional count accepted");
    expect(!invoke("read_file", {{"path", "src/example.cpp"}, {"cwd", "../other"}}).success, "Alternate root accepted");
    expect(!invoke("unknown", {}).success, "Unknown tool accepted");

    const auto link = temp.filePath("project/jump");
#ifdef Q_OS_WIN
    QProcess junction;
    junction.setWorkingDirectory(temp.path());
    junction.start("cmd.exe", {"/d", "/c", "mklink", "/J", "project\\jump", "other"});
    expect(junction.waitForFinished() && junction.exitCode() == 0, "Could not create isolated junction");
#else
    expect(QFile::link(temp.filePath("other"), link), "Could not create isolated symlink");
#endif
    expect(!invoke("read_file", {{"path", "jump/outside"}}).success, "Followed linked file");
    expect(!invoke("list_directory", {{"path", "jump"}}).success, "Listed external directory");
    expect(!ProjectReadTools::Execute(link, "list_directory", {}, cancel).success,
           "Rebound an existing session root to a linked directory");
    const auto escaped = invoke("search_text", {{"query", "OUTSIDE_SENTINEL"}});
    expect(escaped.success && !escaped.text.contains("OUTSIDE_SENTINEL"), "Searched external directory");
    expect(invoke("list_directory", {}).text.contains("jump"), "Link missing from directory listing");
    cancel = true;
    expect(!invoke("search_text", {{"query", "third"}}).success, "Cancelled operation succeeded");
}
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    try {
        const auto diagnostic = QStringLiteral("wsl: 检测到代理配置。\r\n");
        QByteArray native;
        for (QChar c : diagnostic) {
            native.append(static_cast<char>(c.unicode() & 0xff));
            native.append(static_cast<char>(c.unicode() >> 8));
        }
        const auto guest = QStringLiteral("go: 构建失败\n");
        expect(WslDiagnostics(native+native+guest.toUtf8()) == diagnostic+diagnostic+guest,
               "Mixed WSL UTF-16LE lines and Linux UTF-8 stderr were not preserved");
        expect(WslDiagnostics((diagnostic+guest).toUtf8()) == diagnostic+guest, "WSL UTF-8 stderr was changed");
        exercise();
        exerciseTicketFiles();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
    return 0;
}
