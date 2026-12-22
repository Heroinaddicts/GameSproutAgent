#include "../Modules/CodexAdapterModule/CodexTransport.h"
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
bool nativePermissions() {
    using namespace NativePermissions;
    const auto cwd = QDir::currentPath();
    const auto mode = QStringLiteral("read-only");
    if (profilePermission(":read-only") != mode || profilePermission(":workspace") != "workspace-write" ||
        profilePermission(":danger-full-access") != "danger-full-access" ||
        !profilePermission("custom").isEmpty() || !profilePermission("workspace-write").isEmpty()) return false;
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
    observed["approvalPolicy"] = "never";
    return effectivePermission(observed,cwd).isEmpty() && nativePermission(observed,cwd).isEmpty();
}

constexpr int Count = 4096;

bool nativeErrors() {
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
    if (!nativePermissions()) {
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
