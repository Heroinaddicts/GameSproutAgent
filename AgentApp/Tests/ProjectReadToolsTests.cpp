#include "ProjectReadTools.h"
#include "WslDiagnostics.h"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QTemporaryDir>
#ifdef Q_OS_WIN
#include <QProcess>
#endif
#include <cstdio>
#include <barrier>
#include <filesystem>
#include <future>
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
QByteArray readBytes(const QString& path) {
    QFile input(path);
    expect(input.open(QIODevice::ReadOnly), "File not readable after edit");
    return input.readAll();
}
QString sha(const QByteArray& bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}
void exerciseEdits() {
    QTemporaryDir temp;
    expect(temp.isValid(), "Could not create edit fixture");
    const auto root = QFileInfo(temp.path()).canonicalFilePath();
    expect(!root.isEmpty(), "Could not resolve edit fixture");
    std::atomic_bool cancel(false);
    auto call = [&](const QString& tool, const QJsonObject& args) {
        const auto r = ProjectReadTools::Execute(root, tool, args, cancel);
        const auto body = QJsonDocument::fromJson(r.text.toUtf8()).object();
        expect(body == r.details && body["ok"] == r.success && body["path"] == args["path"], "Bad edit receipt");
        return body;
    };
    const auto definitions = ProjectReadTools::Definitions(true);
    int edits = 0;
    for (const auto value : definitions) {
        const auto def = value.toObject();
        if (!ProjectReadTools::IsEditTool(def["name"].toString())) continue;
        const auto schema = def["inputSchema"].toObject();
        expect(schema["properties"].toObject().contains("root") && schema["additionalProperties"] == false, "Invalid edit schema");
        ++edits;
    }
    expect(definitions.size() == 5 && edits == 2, "Ordinary edit menu incomplete");
    const QString path = "src/sub/notes.txt";
    const auto file = temp.filePath(path);
    const auto original = QStringLiteral("\ufeff甲\r\nbeta\r\nbeta\r\nend").toUtf8();
    const auto modified = QStringLiteral("\ufeff乙\r\nnext\r\nbeta\r\nend").toUtf8();
    QJsonObject create{{"path", path}, {"content", QStringLiteral("\ufeff甲\r\nbeta\r\nbeta\r\nend")}};
    expect(!ProjectReadTools::Execute(root, "create_file", create, cancel, true).success, "Ticket mode admitted ordinary writes");
    auto spoof = create;
    spoof["root"] = "other";
    expect(call("create_file", spoof)["code"] == "INVALID_ARGUMENT", "Worker accepted an unresolved root");
    const auto added = call("create_file", create);
    expect(added["status"] == "added" && added["version"] == sha(original) && readBytes(file) == original, "Incorrect creation");
    create["content"] = "overwrite";
    expect(call("create_file", create)["code"] == "ALREADY_EXISTS" && readBytes(file) == original, "Creation overwrote a file");
    const auto read = ProjectReadTools::Execute(root, "read_file", {{"path", path}}, cancel);
    expect(read.success && read.details["version"] == sha(original) && read.text.startsWith("version=" + sha(original) + '\n'),
           "read_file did not expose the raw byte version");
    QJsonObject edit{{"path", path}, {"expected_version", read.details["version"]}, {"old_text", "beta"}, {"new_text", "n"}};
    expect(call("edit_file", edit)["code"] == "CONTEXT_MISMATCH", "Ambiguous text replaced");
    edit["old_text"] = "";
    expect(call("edit_file", edit)["code"] == "CONTEXT_MISMATCH", "Empty anchor matched nonempty file");
    edit["old_text"] = QStringLiteral("甲\nbeta");
    edit["new_text"] = QStringLiteral("乙\nnext");
    auto bad = edit;
    bad.remove("expected_version");
    expect(call("edit_file", bad)["code"] == "INVALID_ARGUMENT", "No version required");
    bad["expected_version"] = "absent";
    expect(call("edit_file", bad)["code"] == "INVALID_ARGUMENT", "Edit treated absent version as create");
    bad = edit;
    bad["extra"] = 1;
    expect(call("edit_file", bad)["code"] == "INVALID_ARGUMENT", "Unknown field accepted");
    bad = edit;
    bad["new_text"] = QString(QChar::Null);
    expect(call("edit_file", bad)["code"] == "INVALID_ARGUMENT", "Binary replacement accepted");
    cancel = true;
    expect(call("edit_file", edit)["code"] == "CANCELLED" && readBytes(file) == original, "Cancelled edit published");
    cancel = false;
#ifndef Q_OS_WIN
    expect(QFile::setPermissions(file, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner), "chmod failed");
#endif
    const auto permissions = QFile::permissions(file);
    const auto done = call("edit_file", edit);
    expect(done["status"] == "modified" && done["base_version"] == sha(original) && done["version"] == sha(modified)
           && readBytes(file) == modified && QFile::permissions(file) == permissions, "Edit changed permissions, BOM, CRLF or final newline");
    expect(call("edit_file", edit)["code"] == "VERSION_CHANGED", "Stale write accepted");
    edit["old_text"] = "end";
    edit["new_text"] = "end";
    expect(call("edit_file", edit)["code"] == "VERSION_CHANGED", "Matching substring bypassed whole-file version");
    edit["expected_version"] = done["version"];
    expect(call("edit_file", edit)["status"] == "unchanged", "No-op reported as mutation");
    edit["new_text"] = "tail";
    std::barrier start(2);
    auto race = [&] { start.arrive_and_wait(); return call("edit_file", edit); };
    auto other = std::async(std::launch::async, race);
    const auto a = race();
    const auto b = other.get();
    expect((a["status"] == "modified" && b["code"] == "VERSION_CHANGED")
        || (b["status"] == "modified" && a["code"] == "VERSION_CHANGED"), "Two writers committed against one version");

    for (const auto& target : QStringList{"../escape", "src/../../escape", "c:/other", "src/file:alt", "NUL", ".git/config",
                                         ".ENV.production", "src/.ssh/id_rsa", "src/secret.pem", "src/.codex/config.toml"}) {
        create["path"] = target;
        edit["path"] = target;
        expect(call("create_file", create)["code"] == "INVALID_PATH" && call("edit_file", edit)["code"] == "INVALID_PATH",
               "Accepted an escaping or sensitive write");
    }
    edit["path"] = "binary";
    const QByteArray binary("abc\0", 4);
    write(temp.filePath("binary"), binary);
    edit["old_text"] = "abc";
    edit["expected_version"] = sha(binary);
    expect(call("edit_file", edit)["code"] == "NON_TEXT" && readBytes(temp.filePath("binary")) == binary, "Binary file modified");
    const auto alias = temp.filePath("alias");
    std::filesystem::create_hard_link(QFileInfo(file).filesystemFilePath(), QFileInfo(alias).filesystemFilePath());
    edit["path"] = "alias";
    edit["old_text"] = "tail";
    edit["new_text"] = "wrong";
    edit["expected_version"] = sha(readBytes(file));
    expect(call("edit_file", edit)["code"] == "UNREADABLE" && readBytes(alias) == readBytes(file), "Hard link edited");
}
void exerciseOutput(const QDir& temp) {
    const auto root = temp.filePath("project");
    const auto output = temp.filePath(QStringLiteral("交付 文档/本周"));
    const auto path = QStringLiteral("@output/报告/摘要.md");
    const auto file = QDir(output).filePath(QStringLiteral("报告/摘要.md"));
    const auto content = QStringLiteral("# 工作摘要\r\n已完成。\n");
    std::atomic_bool cancel(false);
    const auto create = [&](const QString& target, const QString& directory, const QString& text) {
        return ProjectReadTools::Execute(root, "create_file", {{"path", target}, {"content", text}}, cancel, false, directory);
    };
    expect(!create(path, {}, content).success && !temp.exists("project/@output"), "Unconfigured output fell back to source");
    expect(!ProjectReadTools::Execute(root, "create_file", {{"path", path}, {"content", content}, {"output_directory", output}},
                                     cancel).success, "Tool arguments supplied their own output directory");
    expect(!ProjectReadTools::Execute(root, "create_file", {{"path", path}, {"content", content}, {"root", root}},
                                     cancel, false, output).success, "Output creation accepted a root selector");
    expect(!ProjectReadTools::Execute(root, "create_file", {{"path", path}, {"content", content}}, cancel, true, output).success,
           "Ticket mode accepted an ordinary output creation");
    expect(!create("src/ordinary.md", output, "wrong").success && !temp.exists("project/src/ordinary.md")
           && !QFileInfo::exists(output), "Output authorization applied to an ordinary path");
    expect(create("src/ordinary.md", {}, "source").success && readBytes(temp.filePath("project/src/ordinary.md")) == "source",
           "Ordinary creation no longer writes to the project");

    const auto added = create(path, output, content);
    const auto receipt = QJsonDocument::fromJson(added.text.toUtf8()).object();
    expect(added.success && receipt == added.details && receipt["ok"] == true && receipt["path"] == path
           && QDir::fromNativeSeparators(receipt["output_path"].toString()) == file
           && readBytes(file) == content.toUtf8(), "Output creation returned an incorrect path or changed UTF-8 content");
    const auto duplicate = create(path, output, "overwrite");
    expect(!duplicate.success && duplicate.details["code"] == "ALREADY_EXISTS" && readBytes(file) == content.toUtf8(),
           "Repeated output creation overwrote the original");
    for (const auto& bad : QStringList{"@output/", "@output/../escape.md", "@output/sub/../../escape.md",
                                      "@output/.git/config", "@output/NUL.txt", "@output\\alias.md"})
        expect(!create(bad, output, content).success, "Unsafe output path accepted");
    expect(!QFileInfo::exists(QDir(output).filePath("../escape.md")) && !temp.exists("project/@output"),
           "Output escaped the configured directory or created a literal @output folder");

    // Reuse the fixture's project/jump link to other, both inside and above the configured output directory.
    expect(!create("@output/jump/through.md", root, content).success && !temp.exists("other/through.md"),
           "Output creation followed a linked subdirectory");
    expect(!create(path, temp.filePath("project/jump/missing"), content).success && !temp.exists("other/missing"),
           "Output directory creation followed a linked ancestor");
}
void exercise() {
    QTemporaryDir fixture;
    expect(fixture.isValid(), "Could not make isolated directory");
    const auto path = QFileInfo(fixture.path()).canonicalFilePath();
    expect(!path.isEmpty(), "Could not resolve test root");
    QDir temp(path);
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
    expect(!invoke("create_file", {{"path", "jump/new"}, {"content", "outside"}}).success && !temp.exists("other/new"),
           "Created file through directory link");
    expect(!invoke("edit_file", {{"path", "jump/outside"}, {"expected_version", sha("OUTSIDE_SENTINEL")},
                                  {"old_text", "OUTSIDE_SENTINEL"}, {"new_text", "wrong"}}).success
           && readBytes(temp.filePath("other/outside")) == "OUTSIDE_SENTINEL", "Edited through directory link");
    expect(!invoke("list_directory", {{"path", "jump"}}).success, "Listed external directory");
    expect(!ProjectReadTools::Execute(link, "list_directory", {}, cancel).success,
           "Rebound an existing session root to a linked directory");
    const auto escaped = invoke("search_text", {{"query", "OUTSIDE_SENTINEL"}});
    expect(escaped.success && !escaped.text.contains("OUTSIDE_SENTINEL"), "Searched external directory");
    expect(invoke("list_directory", {}).text.contains("jump"), "Link missing from directory listing");
    exerciseOutput(temp);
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
        exerciseEdits();
        exerciseTicketFiles();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
    return 0;
}
