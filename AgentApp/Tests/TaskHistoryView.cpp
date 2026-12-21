#include "ISessionModule.h"
#include "ICodexAdapterModule.h"
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QDateTime>
#include <QJsonObject>
#include <QJsonDocument>
#include <QSet>
#include <QTimer>
#include <QThread>
#include <algorithm>
#include <cstdio>
namespace {
class TaskHistoryView final: public AgentApp::IAgentView {
    ISessionModule *s=nullptr;
    ICodexAdapterModule *a=nullptr;
    ICodexHistoryPages *pages=nullptr;
    QStringList turns;
    QString last, actor, thread;
    int total=0, sent=0;
    bool awaiting=false, paging=false, finished=false, sampled=false, manual=false;
    QElapsedTimer timer, uptime;
    QTimer heartbeat;
    qint64 lastTick=0;
    QList<qint64> gaps;
    void end(const QString& error={}) {
        finished=true;
        fprintf(stderr,"HISTORY-RESULT %s\n",error.isEmpty()?"PASS":error.toUtf8().constData());
        QCoreApplication::exit(error.isEmpty()?0:3);
    }
    bool Initialize(AgentApp::AgentViewApi* api) override {
        if (!AgentGetModule(api,s,SessionModule) || !AgentGetModule(api,a,CodexAdapterModule)) return false;
        pages=dynamic_cast<ICodexHistoryPages*>(a);
        return pages!=nullptr;
    }
    bool Launch(AgentApp::AgentViewApi*) override {return true;}
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        turns=qEnvironmentVariable("AGENT_HISTORY_PROMPTS").split('|');
        manual=qEnvironmentVariableIsSet("AGENT_HISTORY_PAGE");
        total=qEnvironmentVariableIntValue("AGENT_HISTORY_PREVIOUS");
        timer.start();
        uptime.start();
        heartbeat.setTimerType(Qt::PreciseTimer);
        QObject::connect(&heartbeat,&QTimer::timeout,&heartbeat,[this] {
            const auto now=uptime.nsecsElapsed()/1000;
            gaps.append(now-lastTick);
            lastTick=now;
        });
        heartbeat.start(10);
    }
    void snapshot(const QString& action,const AgentConversation& chat) {
        QSet<QString> ids;
        for(const auto& m:chat.messages) if (m.role=="user") ids.insert(m.turnId);
        auto sorted=gaps;
        sorted.append(uptime.nsecsElapsed()/1000-lastTick);
        std::sort(sorted.begin(),sorted.end());
        const auto oldTurn=qEnvironmentVariable("AGENT_HISTORY_OLD_TURN");
        const QJsonObject row{{"stage",action},{"ms",uptime.elapsed()},
            {"at_ms",QDateTime::currentMSecsSinceEpoch()},
            {"oldTask",oldTurn.isEmpty()?QString():s->TaskIdentity(actor,thread,oldTurn)},
            {"ticks",gaps.size()},{"heartbeat_p95_us",sorted.at((sorted.size()-1)*95/100)},
            {"heartbeat_max_us",sorted.last()},{"users",int(ids.size())},{"more",pages->HasEarlierTurns(actor,thread)},
            {"latest",chat.lastTurnId},{"thread",thread},{"task",s->TaskIdentity(actor,thread,chat.lastTurnId)}};
        fprintf(stderr,"HISTORY %s\n",QJsonDocument(row).toJson(QJsonDocument::Compact).constData());
        fflush(stderr);
    }
    void Update(AgentApp::AgentViewApi*) override {
        if(finished) return;
        if(QThread::currentThread()!=QCoreApplication::instance()->thread()) return end("not UI thread");
        if(timer.elapsed()>30000) return end("timeout at "+QString::number(sent));
        if(paging) return;
        const auto list=s->Sessions("a");
        if(list.size()!=1) return;
        actor=list.first().id; thread=list.first().threadId;
        const auto chat=s->Conversation(actor);
        if(chat.busy) return;
        if(!chat.error.isEmpty()) return end(chat.error);
        if(total && chat.messages.isEmpty()) return;
        if(!sampled) {
            sampled=true;
            snapshot("open",chat);
            if(manual){
                if(!pages->HasEarlierTurns(actor,thread)) return end("missing earlier cursor");
                paging=true;
                pages->LoadEarlierTurns(actor,thread,[this](const QString& error){
                    if(!error.isEmpty()) return end(error);
                    snapshot("manual",s->Conversation(actor));
                    paging=false;
                });
                return;
            }
        }
        if(awaiting) {
            if(chat.lastTurnId.isEmpty() || chat.lastTurnId==last) return;
            bool replied=false;
            for(const auto& m:chat.messages)
                if(m.turnId==chat.lastTurnId && m.role=="assistant" && m.text=="ack-"+turns.at(sent-1)) replied=true;
            if(!replied) return;
            snapshot("ack",chat); awaiting=false; ++total;
            if(sent==turns.size()) return end();
        }
        QString error;
        if(sent==0 && !s->SetModelProfile(actor,"provider-a",error)) return end(error);
        last=chat.lastTurnId;
        waitingSend(turns.at(sent++),error);
    }
    void waitingSend(const QString& text, QString& error) {
        awaiting=true;
        timer.restart();
        if(!s->Send(actor,text,error)) end(error);
    }
    void Release(AgentApp::AgentViewApi*) override { heartbeat.stop(); }
};
}
AgentViewInstance(TaskHistoryView)
