#include "Guest.h"
#include "../../Modules/Shared/BuildCandidate.h"
#include "../../Modules/Shared/CommandScratch.h"
#include "../../Modules/Shared/ProjectOutputPath.h"
#include "../../Modules/Shared/TicketPaths.h"
#include "../../Modules/Shared/WorkspaceBinding.h"

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QDateTime>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QSet>
#include <CommonCrypto/CommonDigest.h>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <fcntl.h>
#include <poll.h>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
constexpr qint64 MiB = 1024 * 1024;
volatile std::sig_atomic_t stopping = 0;
void interrupt(int) { stopping = 1; }

void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

QByteArray hash(const QByteArray& data) {
    return QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex();
}

// The owner's pipe carries exactly two bounded frames, then one optional
// execution grant. EOF revokes the VM even while the guest is still booting.
bool readable(int timeout) {
    pollfd item{STDIN_FILENO, POLLIN, 0};
    const auto count = ::poll(&item, 1, timeout);
    require(!stopping && count >= 0, "owner disconnected");
    return count != 0;
}

QByteArray receive(int size, bool optional = false) {
    QByteArray data(size, Qt::Uninitialized);
    for (int pos = 0; pos < size;) {
        require(readable(5000), "owner input timed out");
        const auto count = ::read(STDIN_FILENO, data.data() + pos, size - pos);
        if (optional && !pos && !count) return {};
        require(count > 0, "owner disconnected");
        pos += int(count);
    }
    return data;
}

bool frame(const QByteArray& expected, bool optional = false) {
    int size = 0;
    for (int digits = 0;; ++digits) {
        const auto data = receive(1,optional && !digits);
        if (data.isEmpty()) return false;
        const char c = data.at(0);
        if (c == '\n') break;
        require(digits < 7 && c >= '0' && c <= '9', "invalid frame");
        size = size * 10 + c - '0';
    }
    require(size > 0 && size <= MiB && hash(receive(size)) == expected, "supervisor or limits do not match the guest");
    return true;
}

void directory(const QString& path) {
    const QFileInfo info(path);
    require(info.isAbsolute() && info.isDir() && info.canonicalFilePath() == path && !info.isSymLink(),
            "invalid staging directory");
}

void create(const QString& path) {
    if (!QFileInfo::exists(path)) require(QDir().mkdir(path), "cannot create staging directory");
    directory(path);
}

struct File {
    const QString name;
    QFile file;
    struct stat initial{};
    explicit File(const QString& path, qint64 limit = TicketPaths::IsolationFileBytes) : name(path) {
        const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_NOFOLLOW_ANY | O_NONBLOCK | O_CLOEXEC);
        require(fd >= 0, "cannot open isolated input");
        if (!file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
            ::close(fd);
            throw std::runtime_error("cannot read isolated input");
        }
        require(!::fstat(fd,&initial) && S_ISREG(initial.st_mode) && initial.st_nlink == 1 &&
                initial.st_size >= 0 && initial.st_size <= limit, "invalid isolated input");
    }
    bool current() const {
        struct stat now{};
        return !::lstat(QFile::encodeName(name).constData(), &now) &&
               now.st_dev == initial.st_dev && now.st_ino == initial.st_ino && now.st_nlink == 1 &&
               now.st_size == initial.st_size && now.st_ctimespec.tv_sec == initial.st_ctimespec.tv_sec &&
               now.st_ctimespec.tv_nsec == initial.st_ctimespec.tv_nsec;
    }
    void verify(const QByteArray& expected, bool managed = false) {
        // Hash the pinned descriptor in chunks. A large initramfs must not
        // delay revocation while the owner is cancelling a capability probe.
        CC_SHA256_CTX context;
        require(CC_SHA256_Init(&context), "cannot initialize guest verification");
        QByteArray block(MiB,Qt::Uninitialized);
        while (file.pos() < initial.st_size) {
            require(!stopping && (!managed || !readable(0)), "owner disconnected");
            const auto count = file.read(block.data(),block.size());
            require(count > 0 && CC_SHA256_Update(&context,block.constData(),CC_LONG(count)),
                    "cannot hash guest component");
        }
        QByteArray result(CC_SHA256_DIGEST_LENGTH,Qt::Uninitialized);
        require(CC_SHA256_Final(reinterpret_cast<unsigned char*>(result.data()),&context) &&
                result.toHex() == expected && current(), "guest component mismatch");
    }
};

void save(const QString& path, const QByteArray& bytes) {
    require(!QFileInfo(path).isSymLink(), "invalid metadata destination");
    QSaveFile target(path);
    require(target.open(QIODevice::WriteOnly) && target.write(bytes) == bytes.size() && target.commit(),
            "cannot publish VM metadata");
}

// Never copy a user-supplied link or special file. Keep executable bits and
// timestamps stable for the supervisor's build witness, strip privileged modes.
void transfer(const QString& source, const QString& destination, qint64 limit = TicketPaths::IsolationFileBytes) {
    require(!QFileInfo(destination).isSymLink(), "invalid VM copy destination");
    File input(source,limit);
    QSaveFile output(destination);
    require(output.open(QIODevice::WriteOnly), "cannot create VM copy");
    while (!input.file.atEnd()) {
        const auto part = input.file.read(MiB);
        require(!stopping && !part.isEmpty() && output.write(part) == part.size(), "VM copy failed");
    }
    const timespec times[]{input.initial.st_atimespec, input.initial.st_mtimespec};
    require(input.current() && input.file.pos() == input.initial.st_size && output.flush() &&
            !::fchmod(output.handle(),(input.initial.st_mode & 0111) ? 0755 : 0644) &&
            !::futimens(output.handle(),times) && output.commit(), "VM copy changed or could not be published");
}

bool workspace(const QString& source, const QString& dest, bool build) {
    directory(source);
    struct stat before{}, after{};
    const auto name = QFile::encodeName(source);
    require(!::lstat(name.constData(), &before) && S_ISDIR(before.st_mode), "invalid source");
    create(dest);
    bool populated=false;
    const auto children = QDir(source).entryInfoList(QDir::AllEntries | QDir::System | QDir::Hidden | QDir::NoDotAndDotDot);
    for (const auto& item : children) {
        require(!stopping && !readable(0) && !item.isSymLink() && !ProjectFileAccess::inScratch(item.fileName()) &&
                item.fileName().compare(".git", Qt::CaseInsensitive) != 0, "invalid or cancelled workspace");
        const auto path = dest + '/' + item.fileName();
        if (item.isDir()) {
            const bool files=workspace(item.absoluteFilePath(),path,build);
            if (build && !files) require(QDir().rmdir(path), "cannot normalize empty build directory");
            populated|=files;
        } else {
            transfer(item.absoluteFilePath(),path);
            populated=true;
        }
    }
    const timespec times[]{before.st_atimespec, before.st_mtimespec};
    require(!::lstat(name.constData(), &after) && before.st_dev == after.st_dev && before.st_ino == after.st_ino &&
            before.st_ctimespec.tv_sec == after.st_ctimespec.tv_sec && before.st_ctimespec.tv_nsec == after.st_ctimespec.tv_nsec &&
            !::utimensat(AT_FDCWD,QFile::encodeName(dest).constData(),times,AT_SYMLINK_NOFOLLOW), "workspace changed");
    return populated;
}

const QRegularExpression stateName("\\Aisolation-[0-9a-f]{64}\\z");
const QRegularExpression pluginName("\\Abuild-([0-9a-f]{64})\\z");

// Qt normalizes e.g. 1.0 and 1e0 to the integer 1. Build inputs have
// exactly two numeric values, both integer literals (version and revision).
// Check the spelling before the JSON parser discards that distinction.
bool integerFields(QByteArrayView data) {
    int count = 0;
    bool quoted = false;
    for (qsizetype i = 0; i < data.size(); ++i) {
        const char c = data[i];
        if (quoted && c == '\\') ++i;
        else if (c == '"') quoted = !quoted;
        else if (!quoted && c >= '0' && c <= '9') {
            ++count;
            while (i + 1 < data.size() && data[i+1] >= '0' && data[i+1] <= '9') ++i;
            if (i + 1 < data.size() && (data[i+1] == '.' || data[i+1] == 'e' || data[i+1] == 'E')) return false;
        }
    }
    return count == 2;
}

// An expired directory is eligible only with a complete, readable set of
// references. Guest omissions and guest timestamps never authorize deletion.
void retire(const QString& ticket, const QJsonObject& identity) {
    static const QRegularExpression digest("\\A[0-9a-f]{64}\\z");
    const auto read = [](const QString& path, bool buildInputs) {
        File input(path,64 * MiB);
        const auto data = input.file.readAll();
        require(input.current() && data.size() == input.initial.st_size, "changed plugin references");
        if (buildInputs && !integerFields(data)) return QJsonObject{};
        return QJsonDocument::fromJson(data).object();
    };
    QSet<QString> keep;
    const auto entries = QDir::AllEntries | QDir::System | QDir::Hidden | QDir::NoDotAndDotDot;
    int latestPending = 0, latestSuccess = 0;
    for (const auto& name : QDir(ticket).entryList({"build-inputs-*.json"},entries)) {
        const auto record = read(ticket + '/' + name,true);
        const int revision = record["revision"].toInt();
        if (record["version"] != 1 || revision < 1 || name != QStringLiteral("build-inputs-%1.json").arg(revision) ||
            record["workspaceId"] != identity["workspaceId"] || record["callId"].toString().trimmed().isEmpty()) return;
        // Only the exact marker written before a grant is known to contain
        // no plugin reference. A later verified revision may supersede it.
        if (record.contains("pending")) {
            if (record["pending"] != true || record.size() != 5) return;
            latestPending = qMax(latestPending,revision);
            continue;
        }
        const auto mode = record["mode"].toString();
        const auto system = record["system"].toString();
        const auto files = record["files"].toObject();
        if (record["root"] != identity["projectRoot"] || (system != "cmake" && system != "go") ||
            (mode != "test" && mode != "plugin" && mode != "default") ||
            (mode == "plugin" && system != "go") || files.isEmpty()) return;
        for (auto it = files.constBegin(); it != files.constEnd(); ++it) {
            const auto path = it.key();
            if (path == "." || !path.isValidUtf16() || !TicketPaths::safeRelative(path) ||
                !TicketPaths::allowedName(path) || ProjectOutputPath::isReserved(path) ||
                !digest.match(it.value().toString()).hasMatch()) return;
        }
        if (record["candidate"] != BuildCandidate::version(files)) return;
        if (mode == "plugin") {
            const auto sha = record["pluginSha256"].toString();
            if (!digest.match(sha).hasMatch()) return;
            keep.insert(sha);
        } else if (record.contains("pluginSha256")) return;
        latestSuccess = qMax(latestSuccess,revision);
    }
    if (latestPending && latestPending >= latestSuccess) return;
    const auto states = QDir(ticket).entryList({"isolation-*"},entries);
    for (const auto& name : states) {
        if (!stateName.match(name).hasMatch()) return;
        directory(ticket + '/' + name);
        const auto path = ticket + '/' + name + "/last-success.json";
        if (QFileInfo(path).isSymLink()) return;
        if (!QFileInfo::exists(path)) continue;
        const auto record = read(path,false);
        if (record.isEmpty() || record.contains("pending")) return;
        if (record["plugin"].isNull()) continue;
        const auto plugin = record["plugin"].toObject();
        const auto sha = plugin["sha256"].toString();
        if (!digest.match(sha).hasMatch() || plugin["name"] != "build-" + sha) return;
        keep.insert(sha);
    }
    const auto cutoff = QDateTime::currentDateTimeUtc().addDays(-7);
    for (const auto& name : states) {
        const auto path = ticket + '/' + name + "/plugins";
        if (!QFileInfo::exists(path)) continue;
        directory(path);
        for (const auto& item : QDir(path).entryInfoList(entries)) {
            const auto match = pluginName.match(item.fileName());
            if (!match.hasMatch() || keep.contains(match.captured(1)) ||
                !item.lastModified().isValid() || item.lastModified() >= cutoff) continue;
            const auto product = item.absoluteFilePath();
            directory(product);
            if (QDir(product).entryList(entries,QDir::Name) != QStringList{"plugin.so","sha256"}) continue;
            const auto sha = match.captured(1).toLatin1();
            File bytes(product + "/plugin.so"), stamp(product + "/sha256",64);
            bytes.verify(sha);
            if (stamp.file.readAll() != sha || !stamp.current()) continue;
            QTemporaryDir trash(path + "/.retire-XXXXXX");
            require(trash.isValid() && QDir().rename(product,trash.filePath("plugin")), "cannot retire plugin");
        }
    }
}

// Only immutable plugin bytes with their digest and the replaceable success
// witness cross the ticket boundary. Never expose the ticket log or its peers.
void evidence(const QString& source, const QString& dest, bool publish) {
    directory(source);
    directory(dest);
    if (!publish) {
        for (const auto& name : QDir(source).entryList({"build-inputs-*.json"},QDir::AllEntries | QDir::System))
            transfer(source + '/' + name,dest + '/' + name,64 * MiB);
    }
    for (const auto& name : QDir(source).entryList({"isolation-*"},QDir::AllEntries | QDir::System)) {
        require(stateName.match(name).hasMatch(), "invalid ticket cache");
        const auto state = source + '/' + name, target = dest + '/' + name;
        directory(state);
        create(target);
        if (QFileInfo::exists(state + "/plugins")) {
            directory(state + "/plugins");
            create(target + "/plugins");
            for (const auto& artifact : QDir(state + "/plugins").entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::System)) {
                const auto match = pluginName.match(artifact);
                require(match.hasMatch(), "unexpected ticket artifact");
                const auto input = state + "/plugins/" + artifact;
                const auto output = target + "/plugins/" + artifact;
                directory(input);
                const auto digest = match.captured(1).toLatin1();
                require(File(input + "/sha256",64).file.readAll() == digest, "invalid plugin digest");
                File(input + "/plugin.so").verify(digest);
                if (QFileInfo::exists(output)) {
                    directory(output);
                    File(output + "/plugin.so").verify(digest);
                    require(File(output + "/sha256",64).file.readAll() == digest, "stored plugin mismatch");
                    // Only a verified, freshly built plugin returns from the guest.
                    if (publish) require(!::utimensat(AT_FDCWD,QFile::encodeName(output).constData(),
                                                     nullptr,AT_SYMLINK_NOFOLLOW), "cannot date fresh plugin");
                    continue;
                }
                QTemporaryDir pending(target + "/plugins/.publish-XXXXXX");
                require(pending.isValid(), "cannot stage plugin");
                transfer(input + "/plugin.so", pending.filePath("plugin.so"));
                File(pending.filePath("plugin.so")).verify(digest);
                save(pending.filePath("sha256"),digest);
                require(QDir().rename(pending.path(), output), "cannot publish plugin");
                pending.setAutoRemove(false);
                if (!publish) {
                    struct stat info{};
                    require(!::lstat(QFile::encodeName(input).constData(),&info), "cannot date plugin");
                    const timespec times[]{info.st_atimespec,info.st_mtimespec};
                    require(!::utimensat(AT_FDCWD,QFile::encodeName(output).constData(),times,AT_SYMLINK_NOFOLLOW),
                            "cannot copy plugin date");
                }
            }
        }
        const auto witness = state + "/last-success.json";
        if (QFileInfo::exists(witness)) transfer(witness,target + "/last-success.json",MiB);
    }
}
// Keep a pinned descriptor for both the caller's private scratch directory
// and the ticket. A later grant cannot be applied to a replacement directory.
struct Pin {
    QString path;
    int fd = -1;
    Pin() = default;
    Pin(const Pin&) = delete;
    ~Pin() { if (fd >= 0) ::close(fd); }
    void check() const {
        require(fd >= 0 && ProjectFileAccess::handlePath(fd) == path, "staging directory changed");
    }
    void acquire(const QString& value) {
        directory(value);
        path = value;
        fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW_ANY);
        check();
        require(!::flock(fd,LOCK_EX | LOCK_NB), "another isolation job holds the directory");
    }
};

struct Job {
    bool probe = false, needsGrant = false;
    QStringList args;
    QString receipt, guestTicket, generation;
    QJsonObject binding;
    Pin scratch, ticket;
    std::unique_ptr<File> identity, lease;
    explicit Job(const QStringList& tokens) {
        probe = tokens == QStringList{"--probe"};
        if (probe) {
            args = tokens;
            return;
        }
        require(tokens.value(0) == "--scratch" && tokens.value(2) == "--workspace", "invalid invocation");
        const auto root = tokens.at(1);
        const QFileInfo info(root);
        const auto name = info.fileName();
        static const QRegularExpression scratchName("\\A[0-9a-f]{32}\\z");
        require(info.dir().dirName() == ProjectFileAccess::ScratchName && scratchName.match(name).hasMatch(),
                "invalid scratch name");
        scratch.acquire(root);
        struct stat st{};
        require(!::fstat(scratch.fd,&st) && st.st_uid == ::geteuid() && !(st.st_mode & 0077),
                "scratch is not private");
        lease = std::make_unique<File>(root + ".lease",512);
        const auto stamp = "AgentApp.CommandScratch/1:" + name.toLatin1() + ':' +
                QByteArray::number(qulonglong(st.st_dev)) + ':' + QByteArray::number(qulonglong(st.st_ino));
        require(lease->file.readAll() == stamp && ::flock(lease->file.handle(),LOCK_EX | LOCK_NB) < 0 &&
                errno == EWOULDBLOCK, "missing scratch owner");
        require(tokens.value(3) == root + "/workspace", "workspace is not the private scratch copy");
        int i = 4;
        if (tokens.value(i) == "--ticket-dir") {
            ticket.acquire(tokens.value(i+1));
            i += 2;
            identity = std::make_unique<File>(ticket.path + "/identity.json",MiB);
            QString error;
            require(WorkspaceBinding::load(ticket.path,binding,error) && identity->current(),
                    "invalid live ticket identity");
            const auto project = binding["projectId"].toString();
            const auto number = binding["number"].toInteger();
            const auto data = QFileInfo(ticket.path + "/../../../..").canonicalFilePath();
            require(!data.isEmpty() && ticket.path == WorkspaceBinding::ticket(data,project,number),
                    "invalid ticket directory");
            guestTicket = WorkspaceBinding::ticket("/agent/data",project,number);
        }
        require(tokens.value(i) == "--", "missing supervisor arguments");
        args = tokens.mid(i+1);
        require(args.value(0) == "--workspace" && args.value(1) == "/agent/run/workspace", "invalid guest workspace");
        const auto separator = args.indexOf("--");
        const auto options = separator < 0 ? args : args.first(separator);
        const bool live = bool(identity);
        const bool exporting = options.contains("--export");
        needsGrant = !exporting;
        require(options.count("--workspace") == 1 && options.count("--live-view") == int(live) &&
                (!live || (options.value(2) == "--live-view" && options.value(3) == guestTicket)) &&
                options.contains("--watch-stdin") && options.contains("--await-owner") == needsGrant &&
                (!exporting || !identity), "invalid supervisor options");
        receipt = exporting ? "export-result.json" : options.contains("--build-system") ?
                "build-result.json" : "command-result.json";
    }
    void current() const {
        if (probe) return;
        scratch.check();
        require(lease->current(), "scratch lease changed");
        if (identity) {
            ticket.check();
            require(identity->current(), "ticket identity changed");
        }
    }
    void stage(const QString& exchange) const {
        create(exchange);
        create(exchange + "/run");
        if (identity) {
            const auto dest = exchange + guestTicket.mid(6);
            require(QDir().mkpath(dest), "cannot prepare ticket copy");
            transfer(identity->name,dest + "/identity.json",MiB);
            current();
            retire(ticket.path,binding);
            evidence(ticket.path,dest,false);
        }
        if (!probe) workspace(scratch.path + "/workspace",exchange + "/run/workspace",receipt=="build-result.json");
        current();
        const auto image = QString::fromLatin1(hash(QByteArrayLiteral(VM_KERNEL_SHA VM_INITRD_SHA)));
        const QJsonObject request{{"args",QJsonArray::fromStringList(args)},{"ticket",guestTicket},{"image",image}};
        save(exchange + "/request.json",QJsonDocument(request).toJson(QJsonDocument::Compact));
    }
    void grant(const QString& exchange) {
        current();
        if (identity) {
            generation = QString::fromLatin1(File(exchange + "/generation",74).file.readAll());
            require(stateName.match(generation).hasMatch(), "invalid cache generation");
            const auto state = ticket.path + '/' + generation;
            if (QFileInfo::exists(state)) {
                directory(state);
                const auto witness = state + "/last-success.json";
                if (QFileInfo::exists(witness)) {
                    File previous(witness,MiB);
                    require(previous.current() && QFile::remove(witness), "cannot revoke previous build success");
                }
            }
        }
        save(exchange + "/grant","G");
    }
    void publish(const QString& response, int code) const {
        if (probe) return;
        current();
        require(!readable(0), "execution owner disconnected");
        directory(response);
        if (identity && receipt == "build-result.json" && code == 0) {
            require(QDir(response).entryList({"isolation-*"},QDir::AllEntries | QDir::System) == QStringList{generation},
                    "unexpected build generation");
            evidence(response,ticket.path,true);
        }
        const auto result = response + '/' + receipt;
        if (!QFileInfo::exists(result) && code != 0) return;
        const auto target = scratch.path + '/' + receipt;
        require(!QFileInfo::exists(target), "receipt already exists");
        transfer(result,target,64 * MiB);
    }
};

struct Stream {
    int fd;
    int flags = -1;
    qint64 offset = 0;
    QByteArray prefix;
    explicit Stream(int output) : fd(output) {
        struct stat info{};
        if (::fstat(fd,&info) == 0 && (S_ISFIFO(info.st_mode) || S_ISSOCK(info.st_mode))) {
            flags = ::fcntl(fd,F_GETFL);
            require(flags >= 0 && ::fcntl(fd,F_SETFL,flags | O_NONBLOCK) == 0, "cannot monitor output pipe");
        }
    }
    ~Stream() { if (flags >= 0) ::fcntl(fd,F_SETFL,flags); }
    void relay(const QString& path, bool managed, const QDeadlineTimer& limit) {
        if (!QFileInfo::exists(path)) return;
        File input(path,64 * MiB);
        require(input.initial.st_size >= offset && input.file.seek(offset), "invalid guest output");
        while (offset < input.initial.st_size) {
            const auto bytes = input.file.read(qMin<qint64>(MiB,input.initial.st_size-offset));
            require(!bytes.isEmpty(), "cannot read guest output");
            for (qsizetype sent = 0; sent < bytes.size();) {
                require(!stopping && !limit.hasExpired(), "guest output cancelled or timed out");
                const auto n = ::write(fd,bytes.constData()+sent,bytes.size()-sent);
                if (n > 0) { sent += n; continue; }
                require(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK), "cannot deliver guest output");
                // The owner can stop collecting output before closing stdin.
                // Keep watching the lease while either output pipe is full.
                // Darwin ignores a descriptor with an empty interest mask.
                pollfd wait[]{{fd,POLLOUT,0},{STDIN_FILENO,POLLIN,0}};
                require(::poll(wait,managed ? 2 : 1,20) >= 0 && !wait[1].revents, "owner disconnected");
            }
            if (prefix.size() < 32) prefix += bytes.left(32-prefix.size());
            offset += bytes.size();
        }
    }
};

int run(Job& job) {
    const bool managed = (!job.probe || !::isatty(STDIN_FILENO)) && frame(VM_SUPERVISOR_SHA,job.probe);
    if (managed) frame(VM_LIMITS_SHA);
    const auto bin = QCoreApplication::applicationDirPath();
    bool bundle = bin.endsWith("/Contents/MacOS");
#ifdef AGENTAPP_MAC_BUNDLE
    require(bundle, "packaged host must run inside the application bundle");
#endif
    const auto root = bundle ?
            QDir::cleanPath(bin + "/../Resources/isolation") : bin + "/isolation";
    directory(root);
    File vfkit(root + "/vfkit"), kernel(root + "/Image"), initrd(root + "/initramfs.gz");
    vfkit.verify(VM_VFKIT_SHA,managed);
    kernel.verify(VM_KERNEL_SHA,managed);
    initrd.verify(VM_INITRD_SHA,managed);

    const auto target=CommandScratch::exchangeTarget();
    require(!target.directory.isEmpty(),"unsafe VM exchange root");
    CommandScratch::recover(target);
    CommandScratch stage(target,job.probe ? QString{} : QFileInfo(job.scratch.path).fileName());
    require(stage.pinForExecution(), "cannot create private exchange");
    const auto exchange = stage.filePath("exchange");
    job.stage(exchange);
    require(!stopping && (!managed || !readable(0)) && vfkit.current() && kernel.current() && initrd.current(),
            "guest or owner changed");
    QProcess vm;
    QProcessEnvironment env;
    env.insert("LANG","C");
    vm.setProcessEnvironment(env);
    vm.setStandardInputFile(QProcess::nullDevice());
    vm.setWorkingDirectory(root);
    // The validated vfkit launcher keeps the kernel lease if the host is
    // killed first. It is outside the shared directory and not a VM device.
    vm.setChildProcessModifier([fd=stage.leaseDescriptor(),&vm] {
        if (::fcntl(fd,F_SETFD,0)<0) vm.failChildProcessModifier("cannot retain exchange lease",errno);
    });
    // vfkit inherits the managed process group. The only device carrying user
    // data is this disposable exchange. No network, disk, Rosetta or UI.
    vm.start(vfkit.name,{"--cpus","2","--memory","3072","--log-level","error",
        "--bootloader","linux,kernel=Image,initrd=initramfs.gz,cmdline=\"console=hvc0 panic=-1 rdinit=/init\"",
        "--device","virtio-rng","--device","virtio-fs,sharedDir=" + exchange + ",mountTag=agent",
        "--device","virtio-serial,logFilePath=" + stage.filePath("boot.log")});
    const auto stop = qScopeGuard([&] {
        if (vm.state() != QProcess::NotRunning) {
            vm.kill();
            if (!vm.waitForFinished(3000) && vm.state() != QProcess::NotRunning)
                std::fputs("Unconfirmed guest termination\n",stderr);
        }
    });
    require(vm.waitForStarted(5000), "cannot start signed guest launcher");
    const QDeadlineTimer limit(job.probe ? 25000 : 205000);
    Stream output(STDOUT_FILENO), errors(STDERR_FILENO);
    bool granted = !job.needsGrant;
    do {
        vm.waitForFinished(20);
        require(!stopping && !limit.hasExpired(), "guest cancelled or timed out");
        output.relay(exchange + "/out",managed,limit);
        errors.relay(exchange + "/err",managed,limit);
        if (managed && readable(0)) {
            require(!granted && output.prefix == "AGENTAPP_READY\n" && receive(1) == "G" && !readable(0),
                    "execution grant denied or withdrawn");
            job.grant(exchange);
            granted = true;
        }
    } while (vm.state() != QProcess::NotRunning);
    require(vm.exitStatus() == QProcess::NormalExit && vm.exitCode() == 0 &&
            vfkit.current() && kernel.current() && initrd.current(), "guest launcher failed");
    require(QFileInfo::exists(exchange + "/status"), "guest failed before shutdown");
    const auto status = File(exchange + "/status",3).file.readAll();
    bool ok = false;
    const auto code = status.toInt(&ok);
    require(ok && code >= 0 && code <= 255 && QByteArray::number(code) == status &&
            (code != 0 || granted), "invalid guest exit status");
    if (granted) job.publish(exchange + "/response",code);
    require(stage.cleanup(), "cannot remove private exchange");
    return code;
}
} // namespace

int main(int argc, char** argv) {
    std::signal(SIGPIPE,SIG_IGN);
    std::signal(SIGINT,interrupt);
    std::signal(SIGTERM,interrupt);
    qputenv("LC_ALL","en_US.UTF-8");
    QStringList args;
    for (int i=1; i<argc; ++i) args.append(QString::fromUtf8(argv[i]));
    // Qt application switches must not consume any part of the command.
    int count = 1;
    QCoreApplication app(count,argv);
    try {
        Job job(args);
        return run(job);
    } catch (const std::exception& error) {
        pollfd channel{STDERR_FILENO,POLLOUT,0};
        if (::poll(&channel,1,0) > 0 && channel.revents & POLLOUT)
            std::fprintf(stderr,"AgentIsolationHost: %s\n",error.what());
        return 125;
    }
}
