#include "../Modules/CodexAdapterModule/CodexTransport.h"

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
constexpr int Count = 4096;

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
