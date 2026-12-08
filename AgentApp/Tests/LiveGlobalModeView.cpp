#include "IProjectExecutionModule.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QElapsedTimer>
#include <QMainWindow>
#include <cstdio>
#include <stdexcept>

namespace {
void check(bool ok,const QString& message) { if(!ok) throw std::runtime_error(message.toStdString()); }
class LiveGlobalModeView final : public AgentApp::IAgentView {
    IProjectModule* projects_=nullptr;
    IProjectExecutionModule* execution_=nullptr;
    ISessionModule* sessions_=nullptr;
    QMainWindow* window_=nullptr;
    QString a_, b_, first_, second_;
    QElapsedTimer timer_;
    int stage_=0, peak_=0, nativePeak_=0;
    bool queued_=false;
    const QString token_=qEnvironmentVariable("GLOBAL_LAB_TOKEN");
    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api,projects_,ProjectModule) && AgentGetModule(api,execution_,ProjectExecutionModule) &&
               AgentGetModule(api,sessions_,SessionModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        for(auto* w:QApplication::topLevelWidgets()) if((window_=qobject_cast<QMainWindow*>(w))) {
            window_->setAttribute(Qt::WA_DontShowOnScreen); break;
        }
        timer_.start();
    }
    void pair(bool parallel) {
        auto* combo=window_->findChild<QComboBox*>("globalExecutionMode");
        check(combo, "Missing global execution selector");
        combo->setCurrentIndex(parallel ? 1 : 0);
        combo->activated(combo->currentIndex());
        peak_=0; nativePeak_=0; queued_=false;
        auto suffix=parallel ? "-P" : "-S";
        first_="ALPHA-"+token_+suffix; second_="BETA-"+token_+suffix;
        QString reason;
        for(const auto& pair : {qMakePair(a_,first_),qMakePair(b_,second_)}) {
            check(sessions_->Send(pair.first,QStringLiteral("这是回显验证。只回复这一行原文，不调用工具：\n")+pair.second,reason),reason);
        }
    }
    void verify(const QString& id,const QString& wanted,const QString& other) {
        const auto chat=sessions_->Conversation(id);
        check(chat.error.isEmpty(),chat.error);
        check(!chat.messages.isEmpty() && chat.messages.last().role=="assistant" &&
              chat.messages.last().text.contains(wanted) && !chat.messages.last().text.contains(other),"Wrong Qwen response: "+id);
    }
    void Update(AgentApp::AgentViewApi*) override {
        if(stage_>=3) return;
        check(timer_.elapsed()<360000,"Two-project Qwen test timed out");
        if (!stage_) {
            QString error;
            for(const auto& name:{QString("Alpha"),QString("Beta")}) {
                check(projects_->OpenProject(QDir(qEnvironmentVariable("GLOBAL_LAB_ROOT")).filePath(name),error),error);
                (name=="Alpha" ? a_ : b_)=sessions_->ActiveSessionId(projects_->ActiveProjectId());
            }
            pair(false);
            ++stage_; return;
        }
        int count=0, running=0;
        for(const auto& e:execution_->Work({})) {
            if(e.phase=="queued") queued_=true;
            if(e.phase=="running" && !e.turnId.isEmpty()) ++running;
            if(e.phase=="running" || e.phase=="starting") ++count;
        }
        peak_=qMax(peak_,count);
        nativePeak_=qMax(nativePeak_,running);
        if(stage_==1) check(count<=1,"Serial work overlapped across projects");
        if(sessions_->Conversation(a_).busy || sessions_->Conversation(b_).busy ||
           !execution_->Work({}).isEmpty()) return;
        verify(a_,first_,second_); verify(b_,second_,first_);
        check(stage_==1 ? queued_ && peak_==1 && nativePeak_==1 : peak_==2 && nativePeak_==2,
              QStringLiteral("Wrong global concurrency: reserved %1, native turns %2").arg(peak_).arg(nativePeak_));
        std::printf("Verified local Qwen %s peak=%d native_turns=%d queued=%d markers=%s and %s\n",stage_==1?"serial":"parallel",peak_,nativePeak_,queued_,
            first_.toUtf8().constData(),second_.toUtf8().constData());
        if(stage_++==1) pair(true);
        else {
            QCoreApplication::sendPostedEvents(nullptr,QEvent::LayoutRequest);
            check(window_->grab().save(QDir(qEnvironmentVariable("GLOBAL_LAB_ROOT")).filePath("conversation.png")),"Could not capture the session UI");
            window_->close();
        }
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(LiveGlobalModeView)