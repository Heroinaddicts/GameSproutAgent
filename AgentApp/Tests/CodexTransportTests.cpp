#include "../Modules/CodexAdapterModule/CodexTransport.h"
#include "../Modules/CodexAdapterModule/NativeRpcData.h"
#include "../Modules/Shared/NativeErrors.h"
#include "../Modules/Shared/NativePermissions.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QTimer>
#include <QTemporaryDir>
#include <QFileInfo>
#include <QVariant>
#include <cstdio>

namespace {
bool catalogEvidence() {
    const QString selected = QStringLiteral("audit");
    const auto cwd = QDir::currentPath();
    const QJsonObject denied{{"id",selected},{"allowed",false}};
    const QJsonObject other{{"id",":read-only"},{"allowed",true}};
    const QJsonObject revoked{{"reason","permissionProfileUnavailable"},{"permissionId",selected}};
    const QJsonObject first{{"data",QJsonArray{other}},{"nextCursor","more"}};
    const auto check = [&](QJsonObject last, bool success, QJsonObject expected, bool disconnected = false) {
        int calls = 0, replies = 0;
        bool valid = true;
        NativeRpcData::checkProfile([&](const QString& rpc,QJsonObject args,ICodexAdapterModule::Reply reply) {
            ++calls;
            valid &= rpc == "permissionProfile/list" && args["cwd"] == cwd &&
                (calls == 1 ? !args.contains("cursor") : args["cursor"] == "more");
            if (calls == 1) reply(first,{});
            else if (disconnected || calls > 2) reply(revoked,QStringLiteral("offline"));
            else reply(last,{});
        },cwd,selected,[&](QJsonObject result,QString error) {
            ++replies;
            valid &= calls == 2 && result == expected && error.isEmpty() == success;
        });
        return valid && replies == 1;
    };
    auto page = [](const QJsonArray& data) { return QJsonObject{{"data",data},{"nextCursor",QJsonValue::Null}}; };
    const QJsonObject allowed{{"id",selected},{"allowed",true}};
    return check(page({allowed}),true,{}) && check(page({denied}),false,revoked) &&
        check(page({}),false,revoked) && check(page({other}),false,{}) &&
        check(page({QJsonObject{{"id",selected}}}),false,{}) &&
        check({{"data",QJsonArray{denied}}},false,{}) && check({},false,{},true);
}

bool nativePermissions() {
    using namespace NativePermissions;
    const auto cwd = QDir::currentPath();
    const auto mode = QStringLiteral("read-only");
    if (profilePermission(":read-only") != mode || profilePermission(":workspace") != "workspace-write" ||
        profilePermission(":danger-full-access") != "danger-full-access" ||
        !profilePermission(":unknown").isEmpty() || profilePermission("workspace-write") != "profile:workspace-write" ||
        validPermission("profile:") || validPermission("profile::read-only")) return false;
    QJsonObject observed{{"cwd",cwd},{"sandbox",sandbox(mode)},{"sandboxPolicy",sandbox(mode)},
                         {"approvalPolicy",approval(mode)},{"thread",QJsonObject{{"status",QJsonObject{{"type","idle"}}}}}};
    if (!effectivePermission(observed,cwd).isEmpty() || !nativePermission(observed,cwd).isEmpty()) return false;
    for (const auto* reviewer : {"unknown",""}) {
        observed["approvalsReviewer"] = reviewer;
        if (!effectivePermission(observed,cwd).isEmpty() || !nativePermission(observed,cwd).isEmpty() ||
            canRestrict(mode,observed)) return false;
    }
    for (const auto* reviewer : {"user","auto_review"}) {
        observed["approvalsReviewer"] = reviewer;
        if (effectivePermission(observed,cwd) != mode || nativePermission(observed,cwd) != mode) return false;
        auto full = observed;
        full["sandbox"] = sandbox("danger-full-access");
        full["approvalPolicy"] = "never";
        if (effectivePermission(full,cwd) != "danger-full-access") return false;
    }
    const auto custom = profilePermission("audit");
    QJsonObject request{{"sandbox",mode}};
    if (!isCustom(custom) || !apply(request,custom) || request["permissions"] != "audit" ||
        request["approvalPolicy"] != "on-request" || request.size() != 2) return false;
    if (!apply(request, mode, true) || request.contains("permissions") ||
        request["sandboxPolicy"] != sandbox(mode) || !apply(request,custom,true) ||
        request.contains("sandboxPolicy") || request["permissions"] != "audit") return false;
    observed["activePermissionProfile"] = QJsonObject{{"id","audit"},{"extends",":read-only"}};
    if (effectivePermission(observed,cwd) != custom || nativePermission(observed,cwd) != custom) return false;
    observed["activePermissionProfile"] = QJsonObject{{"id","other"}};
    if (effectivePermission(observed,cwd) == custom || nativePermission(observed,cwd) == custom) return false;
    observed["activePermissionProfile"] = QJsonObject{{"id","audit"}};
    QJsonObject scope{{"type","workspaceWrite"},{"networkAccess",true},{"writableRoots",QJsonArray{cwd}},
                      {"excludeTmpdirEnvVar",true},{"excludeSlashTmp",true}};
    observed["sandbox"] = scope;
    if (effectivePermission(observed,cwd) != custom || !effective(scope,"on-request",cwd).isEmpty()) return false;
    if (canRestrict("workspace-write",observed)) return false;
    scope["writableRoots"] = QJsonArray{cwd + "/../other"};
    observed["sandbox"] = scope;
    if (!effectivePermission(observed,cwd).isEmpty() || canRestrict(custom,observed)) return false;
    observed["sandbox"] = sandbox("danger-full-access");
    observed["approvalPolicy"] = "never";
    if (!effectivePermission(observed,cwd).isEmpty() || !nativePermission(observed,cwd).isEmpty()) return false;
    observed["activePermissionProfile"] = QJsonObject{{"id",":danger-full-access"}};
    return canRestrict("workspace-write",observed) && !canRestrict(custom,observed);
}

constexpr int Count = 4096;

bool nativeErrors() {
    const QString read = QStringLiteral("thread/readState/update");
    const QJsonObject position{{"type","turn"},{"turnId","entry"}};
    const QJsonObject state{{"revision","new-revision"},{"firstUnread",position}};
    const QJsonObject safe{{"reason","readStateConflict"},{"readState",state}};
    auto untrusted = safe;
    auto extra = state;
    extra["prompt"] = "PRIVATE-FIXTURE";
    extra["firstUnread"] = QJsonObject{{"type","turn"},{"turnId","entry"},{"message","PRIVATE-FIXTURE"}};
    untrusted["readState"] = extra;
    untrusted["auth"] = "PRIVATE-FIXTURE";
    QJsonObject error{{"code",-32600},{"message","PRIVATE-FIXTURE"},{"data",untrusted}};
    if (NativeRpcData::failure(read,error) != safe || !NativeRpcData::failure("thread/read",error).isEmpty() ||
        NativeErrors::rpcFailure(read,error).contains("PRIVATE-FIXTURE")) return false;
    error["code"] = -32603;
    if (!NativeRpcData::failure(read,error).isEmpty()) return false;
    error["code"] = -32600;
    extra.remove("revision");
    untrusted["readState"] = extra;
    error["data"] = untrusted;
    if (!NativeRpcData::failure(read,error).isEmpty()) return false;
    // Exercise the App Server's discriminators independently of free-form text.
    const auto sentinel = QStringLiteral("PRIVATE-FIXTURE");
    const auto failure = [&](const QString& field, QJsonValue value) {
        const QJsonObject data{{field, value}, {"modelProvider", sentinel}, {"additionalDetails", sentinel}};
        return NativeErrors::rpcFailure("thread/resume", {{"code",-32602},{"message",sentinel},{"data",data}});
    };
    const auto fallback = failure("type", sentinel);
    if (fallback.contains(sentinel) || !fallback.contains("-32602") || !fallback.contains("thread/resume") ||
        !fallback.contains(QStringLiteral("请求参数无效")) ||
        failure("config_write_error_code", sentinel) != fallback ||
        failure("type", "configVersionConflict") != fallback ||
        failure("config_write_error_code", "modelProviderMismatch") != fallback) return false;
    const struct { const char* field; const char* tag; const char* reason; } cases[] = {
        {"type", "modelProviderMismatch", "服务不匹配"},
        {"type", "modelProviderNotConfigured", "尚未配置"},
        {"type", "modelProviderPolicyConflict", "策略冲突"},
        {"config_write_error_code", "configLayerReadonly", "配置层只读"},
        {"config_write_error_code", "configRequirementReadonly", "策略锁定"},
        {"config_write_error_code", "configVersionConflict", "配置已变更"},
        {"config_write_error_code", "configValidationError", "未通过校验"},
        {"config_write_error_code", "configPathNotFound", "配置项路径"},
        {"config_write_error_code", "configSchemaUnknownKey", "不支持该配置项"},
        {"config_write_error_code", "userLayerNotFound", "用户配置层"},
    };
    for (const auto& entry : cases) {
        const auto report = failure(entry.field, entry.tag);
        const QJsonObject category{{entry.field,entry.tag}};
        auto details = category;
        details["additionalDetails"] = sentinel;
        if (NativeRpcData::failure("thread/resume",{{"code",-32602},{"data",details}}) != category) return false;
        if (report.contains(sentinel) || !report.contains(QString::fromUtf8(entry.reason)) ||
            !report.contains("-32602")) return false;
    }
    const auto previous = failure("codexErrorInfo",QJsonObject{
        {"responseStreamDisconnected",QJsonObject{{"httpStatusCode",502},{"message",sentinel}}}});
    return previous.contains("HTTP 502") && !previous.contains(sentinel);
}

int peer() {
    std::fputs("{\"index\":", stdout);
    std::fflush(stdout);
    QThread::msleep(25);
    std::fputs("0}\n", stdout);
    std::fputs("diagnostic text\n", stderr);
    for (int i = 1; i < Count; ++i) std::fprintf(stdout, "{\"index\":%d}\n", i);
    for (const char actor : {'a','b','a'})
        for (int i = 0; i < 100; ++i)
            std::fprintf(stdout, "{\"method\":\"item/agentMessage/delta\",\"params\":{\"threadId\":\"%c\",\"turnId\":\"t\",\"itemId\":\"i\",\"delta\":\"%c\"}}\n", actor,actor);
    std::fflush(stdout);
    char input[128];
    if (!std::fgets(input,sizeof input,stdin) ||
        QJsonDocument::fromJson(input).object()["method"] != "turn/interrupt") return 2;
    std::fputs("{\"result\":\"interrupted\"}\n",stdout);
    std::fflush(stdout);
    return 0;
}
}

int main(int argc,char** argv) {
    QCoreApplication app(argc,argv);
    if (app.arguments().contains("--peer")) return peer();
    if (app.arguments().contains("--hang")) {
        std::fputs("{\"ready\":true}\n",stdout);
        std::fflush(stdout);
        QThread::sleep(30);
        return 0;
    }
    if (!nativePermissions() || !catalogEvidence()) {
        std::fputs("Unexpected effective permissions or approval reviewer.\n",stderr);
        return 7;
    }
    if (!nativeErrors()) {
        std::fputs("Unexpected native RPC error classification or unsafe diagnostic.\n",stderr);
        return 6;
    }
    QTemporaryDir data;
    if (!data.isValid() || !QDir(data.path()).mkdir("codex")) return 5;
    const auto profile=QFileInfo(data.path()).canonicalFilePath();
    if (profile.isEmpty()) return 5;
    const auto home=profile+"/codex";
    int index = 0;
    int phase = 0;
    bool ok = true, terminal = false, interleaved = false;
    QString text;
    QElapsedTimer stop;
    CodexTransport transport([] {}, [&](const QJsonObject& object) {
        if (phase == 2) {
            ok &= object["ready"].toBool();
            stop.start();
            transport.Kill();
            return;
        }
        ok &= QThread::currentThread() == app.thread() && !terminal;
        if (object.contains("index")) {
            ok &= object["index"].toInt() == index++;
            if (index == 1) {
                QTimer::singleShot(0,&transport,[&] {
                    interleaved = index < Count;
                    transport.Write({{"method","turn/interrupt"}});
                });
            }
        } else if (object.contains("params")) {
            const auto params = object["params"].toObject();
            const auto delta = params["delta"].toString();
            ok &= delta == QString(delta.size(),params["threadId"].toString().at(0));
            text += delta;
        } else {
            terminal = true;
            ok &= object["result"] == "interrupted";
        }
    }, [&](int code, const QString& error) {
        if (QFileInfo::exists(profile+"/client.codex.writer") ||
            QFileInfo::exists(profile+"/client.codex.writer.prepare")) {
            std::fprintf(stderr,"writer still active after phase %d, code=%d: %s\n",phase,code,qPrintable(error));
            ok=false;
        }
        if (++phase == 1) {
            ok &= code != 0 && !error.isEmpty() && !transport.Active();
            transport.Start(app.applicationFilePath(),{"--peer"},home,QProcessEnvironment::systemEnvironment());
            return;
        }
        if (phase == 3) {
            ok &= code != 0 && !transport.Active() && stop.isValid() && stop.elapsed() < 5000;
            app.exit(ok ? 0 : 3);
            return;
        }
        const int peak = app.property("agentappCodexPeakBacklog").toInt();
        const auto us = app.property("agentappCodexMaxDispatchUs").toLongLong();
        std::printf("frames=%d peak=%d maxDispatchUs=%lld terminal=%d interleaved=%d\n",index,peak,us,terminal,interleaved);
        ok &= phase == 2 && code == 0 && error.isEmpty() && index == Count && terminal && interleaved &&
              text == QString(100,'a') + QString(100,'b') + QString(100,'a') &&
              app.property("agentappCodexBacklog").toInt() == 0 && peak > 0 &&
              peak <= CodexTransport::MaxBatches * CodexTransport::BatchSize && !transport.Active();
        transport.Start(app.applicationFilePath(),{"--hang"},home,QProcessEnvironment::systemEnvironment());
    });
    transport.Start(app.applicationFilePath()+".missing",{},home,QProcessEnvironment::systemEnvironment());
    QTimer::singleShot(15000,&app,[&] { app.exit(4); });
    return app.exec();
}
