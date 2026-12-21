#pragma once
#include "ISessionModule.h"
#include "IProjectRequirements.h"
#include "ICollaborationModule.h"
#include "RequirementChecks.h"
#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QKeyEvent>
#include <QListWidget>
#include <QMainWindow>
#include <QPlainTextEdit>
#include <QPushButton>

namespace SkillSlotRecovery {
inline bool drive(const QString& phase,int& step,const QString& actor,ISessionModule& sessions,
                  IAgentTaskModule& tasks,ICollaborationModule& collaboration,const QDir& run) {
    using RequirementChecks::require;
    const auto chat=sessions.Conversation(actor);
    if (chat.busy) return false;
    QString error;
    const auto first=QStringLiteral("运行已有测试，禁止修改代码");
    const auto second=QStringLiteral("只运行本项目的单元测试，详见 README.md $guide $guide ");
    if (phase=="seed" && !step) {
        ++step;
        require(sessions.Send(actor,first,error),error);
        return false;
    }
    if (phase=="refuse" && step==2) {
        if (chat.error.isEmpty()) return false;
        QFile state(run.filePath("peer-queue.json"));
        if (!state.open(QIODevice::ReadOnly) || state.readAll().trimmed()!="{}") return false;
        require(chat.error.contains(QStringLiteral("重新选择技能")) && chat.drafts.size()==1 &&
                chat.drafts.first().text==second && chat.drafts.first().skills.size()==1 &&
                chat.drafts.first().submissionId.isEmpty(),"Lost the refused assignment or retained its claim");
        return true;
    }
    const auto thread=sessions.Sessions("p").first().threadId;
    if (phase=="recheck")
        return chat.lastTurnId.startsWith("retry-") && chat.drafts.isEmpty() &&
            sessions.PendingSubmissionIds(actor,thread).isEmpty() &&
            !sessions.TaskIdentity(actor,thread,chat.lastTurnId).isEmpty();
    if (phase=="reconcile" || phase=="reconcile-index") {
        const auto pending=sessions.PendingSubmissionIds(actor,thread);
        if (!step) {
            if (chat.error.isEmpty()) return false;
            require(pending.size()==1,"A failed claim save dropped pending work");
            require(chat.drafts.size()==1 && chat.drafts.first().submissionId==pending.first(),
                    "A failed claim save discarded the draft");
            if (phase=="reconcile-index") {
                const auto path=run.filePath("profile/sessions.json");
                require(!sessions.TaskIdentity(actor,thread,chat.lastTurnId).isEmpty() &&
                        QDir().rmdir(path) && QFile::rename(run.filePath("sessions.held"),path),
                        "Session save did not fail after the immutable claim");
            } else {
                QFile held(run.filePath("blocked-claim"));
                require(held.open(QIODevice::ReadOnly) && QDir().rmdir(QString::fromUtf8(held.readAll())),
                        "Could not release the claim obstruction");
            }
            ++step;
            require(sessions.SelectSession("p",actor,error),error);
            return false;
        }
        if (!pending.isEmpty()) return false;
        require(chat.drafts.isEmpty() && chat.lastTurnId.startsWith("retry-") &&
                !sessions.TaskIdentity(actor,thread,chat.lastTurnId).isEmpty(),"Failed to reconcile the original turn");
        return true;
    }
    if (chat.lastTurnId.isEmpty() || thread.isEmpty()) return false;
    if (phase=="resume" && !step) {
        auto* requirements=dynamic_cast<IProjectRequirements*>(&tasks);
        auto* resume=dynamic_cast<IRequirementResume*>(&sessions);
        require(requirements && resume,"Missing direct requirement interfaces");
        const auto items=RequirementChecks::page(*requirements,"p")["items"].toArray();
        require(items.size()==1 && items.first().toObject()["canResume"]==true &&
                items.first().toObject()["turnId"]==chat.lastTurnId,"Refusal displaced the original requirement");
        ++step;
        require(resume->ResumeRequirement("p",items.first().toObject()["id"].toString(),error),error);
        return false;
    }
    if (phase=="seed" || phase=="resume" || (phase=="retry" && step)) {
        if (!chat.lastTurnId.startsWith(phase+"-")) return false;
        auto* workflow=dynamic_cast<ISessionWorkflow*>(&collaboration);
        require(workflow,"Missing direct workflow");
        const auto reason=workflow->AcceptanceFailure("p",actor,thread,chat.lastTurnId);
        if (reason.isEmpty()) return false;
        require(reason.contains("mode=test"),reason);
        return true;
    }
    QMainWindow* window=nullptr;
    for (auto* top:QApplication::topLevelWidgets())
        if ((window=qobject_cast<QMainWindow*>(top))) break;
    require(window && sessions.ActiveSessionId("p")==actor,"Incorrect draft owner");
    auto* input=window->findChild<QPlainTextEdit*>("messageInput");
    auto* list=window->findChild<QListWidget*>("nativeSkillSuggestions");
    auto* send=window->findChild<QPushButton*>("sendButton");
    require(input && list && send,"Missing skill composer");
    if (!input->isVisible() || !input->isEnabled()) return false;
    if (phase=="refuse") {
        if (!step) {
            input->setFocus();
            input->insertPlainText(second.left(second.lastIndexOf('$')+1));
            ++step;
            return false;
        }
        if (!list->isVisible() || !list->count()) return false;
        require(list->count()==1 && list->item(0)->data(Qt::UserRole)=="guide","Missing explicit choice");
        QKeyEvent tab(QEvent::KeyPress,Qt::Key_Tab,Qt::NoModifier);
        QApplication::sendEvent(input,&tab);
    } else {
        require(phase=="retry" && chat.drafts.size()==1,"Missing original draft after cold resume");
        auto* box=window->findChild<QComboBox*>("unsentSelector");
        auto* recover=window->findChild<QPushButton*>("recoverUnsentButton");
        require(box && box->count()==1 && box->currentData()==chat.drafts.first().id && recover &&
                recover->isVisible() && input->toPlainText().isEmpty(),"Wrong recovery choice");
        recover->click();
        require(input->toPlainText()==second,"Changed recovered assignment");
        auto cursor=input->textCursor();
        const int at=qEnvironmentVariable("AGENT_REMOVE_GUIDE")=="selected" ?
                     second.lastIndexOf('$') : second.indexOf('$');
        cursor.setPosition(at);
        cursor.setPosition(at+7,QTextCursor::KeepAnchor);
        cursor.removeSelectedText();
    }
    require(send->isEnabled() && input->toPlainText()==(phase=="refuse"?second:second.chopped(7)),
            "Composer changed the literal or selected token");
    ++step;
    send->click();
    return false;
}
}
