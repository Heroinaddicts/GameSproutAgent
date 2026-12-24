// Windows retires a FindFirstChangeNotification watch when the issuing
// thread exits. Exercise the real verifier without sleeping for pool expiry.
#include "../Modules/Shared/ReaRuntime.h"
#include <QCoreApplication>
#include <QTemporaryDir>
#include <cstdio>
#include <thread>

namespace {
int fail(const char* step) {
    std::fprintf(stderr,"REA proof check failed at %s\n",step);
    return 1;
}

int exercise(const QString& runtime,const QString& scratch) {
    QDir project(scratch);
    if (!project.mkdir("project") || !project.mkdir("sample")) return fail("temporary directories");
    const auto cwd=project.filePath("project");
    const auto sample=project.filePath("sample");
    QFile file(project.filePath("sample/test.txt"));
    if (!file.open(QIODevice::WriteOnly|QIODevice::NewOnly) || file.write("visible")!=7)
        return fail("private fixture");
    file.close();

    ReaRuntime::Verifier verifier;
    ReaRuntime::Runtime first,second;
    std::shared_ptr<ReaRuntime::Proof> watch;
    std::thread creator([&] {
        first=verifier.runtime(cwd,runtime,true);
        watch=verifier.arm(sample,true);
    });
    creator.join();
    if (!first.proof || first.node.isEmpty() || !first.current() || !watch || !watch->matches())
        return fail("caller exit invalidated a live watch");

    bool read=false;
    std::thread reader([&] {
        second=verifier.runtime(cwd,runtime,true);
        read=second.current() && second.proof==first.proof &&
             !ReaRuntime::verifiedCatalog(second).isEmpty() && watch->matches();
    });
    reader.join();
    if (!read || !first.current() || !second.current() || !watch->matches())
        return fail("cross-thread reuse and catalog read");

    // Only the temporary directory changes. A real attribute notification
    // must retire its proof permanently, even after exact restoration.
    const auto path=ProjectFileAccess::nativeFileName(file.fileName());
    const auto* name=reinterpret_cast<LPCWSTR>(path.utf16());
    const auto attrs=GetFileAttributesW(name);
    if (attrs==INVALID_FILE_ATTRIBUTES || !SetFileAttributesW(name,attrs^FILE_ATTRIBUTE_HIDDEN))
        return fail("fixture attribute change");
    const auto signal=WaitForSingleObject(watch->changes,5000);
    const bool retired=!watch->unchanged() && !watch->matches();
    if (!SetFileAttributesW(name,attrs) || GetFileAttributesW(name)!=attrs)
        return fail("restore attributes");
    if (signal!=WAIT_OBJECT_0 || !retired || watch->unchanged() || watch->matches())
        return fail("change or restoration accepted a stale proof");
    auto fresh=verifier.arm(sample,true);
    if (!fresh || !fresh->matches() || watch->unchanged() || !first.current() || !second.current())
        return fail("independent watch lifetime");
    return 0;
}
} // namespace

int main(int argc,char** argv) {
    QCoreApplication app(argc,argv);
    const auto args=app.arguments();
    if (args.size()!=3 || !QDir::isAbsolutePath(args[1]) || !QDir::isAbsolutePath(args[2]) ||
        !QDir().mkpath(args[2])) return fail("inputs");
    QTemporaryDir dir(QDir(args[2]).filePath("watch-XXXXXX"));
    if (!dir.isValid()) return fail("scratch");
    const int result=exercise(args[1],dir.path());
    if (!dir.remove()) return fail("cleanup");
    if (!result) std::puts("REA full verification, caller exit, proof reuse, change and restoration verified");
    return result;
}
