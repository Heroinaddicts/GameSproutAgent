#pragma once
#include "IProjectRequirements.h"
#include <QCoreApplication>
#include <QEventLoop>
#include <QJsonArray>
#include <QStringList>
#include <QThread>
#include <QTimer>
#include <memory>
#include <stdexcept>

namespace RequirementChecks {
inline void require(bool ok,const QString& reason) {
    if (!ok) throw std::runtime_error(reason.toStdString());
}

inline bool includes(const QJsonArray& criteria,const QString& text) {
    for (const auto& item:criteria)
        if (item.toString().contains(text)) return true;
    return false;
}

inline QJsonObject page(const IProjectRequirements& api,const QString& project,int offset=0,int limit=20) {
    QString error;
    QJsonObject result;
    require(api.RequirementPage(project,offset,limit,result,error),error);
    const auto items=result["items"].toArray();
    const auto total=result["total"].toInt(-1);
    require(result["items"].isArray() && total>=0 && items.size()==qMin(limit,qMax(0,total-offset)),
            "Incorrect requirement page boundary");
    for (const auto& value:items) {
        const auto row=value.toObject();
        for (const auto* key:{"id","title","sessionId"})
            require(!row[key].toString().trimmed().isEmpty(),QString("Missing requirement field ")+key);
        require(row["specRevision"].toInt(-1)>=0 && row["reason"].isString() && row["canResume"].isBool() &&
                row["workspaceRequired"].isBool() &&
                QStringList{"active","blocked","verifying","completed"}.contains(row["status"].toString()),
                "Invalid lifecycle state");
        for (const auto* key:{"criteria","plan","evidence","tickets"}) {
            require(row[key].isArray(),QString("Missing requirement list ")+key);
            for (const auto& entry:row[key].toArray())
                require(QString::fromLatin1(key)=="tickets" ? entry.toInteger()>0 : entry.isString(),
                        QString("Invalid requirement entry in ")+key);
        }
    }
    return result;
}

inline void workspace(IProjectRequirements& api,const QString& project,const QJsonObject& row,
                      const QString& expected,bool confirm=false) {
    struct Reply {
        QEventLoop loop;
        QJsonObject value;
        int calls=0;
        bool mainThread=false;
    };
    const auto reply=std::make_shared<Reply>();
    const auto candidate=row["candidateId"].toString();
    require(!candidate.isEmpty() && row["workspaceRequired"].toBool()==(expected!="not_applicable"),
            "Missing candidate or wrong workspace requirement");
    const auto criteria=confirm ? row["specCriteria"].toArray() : QJsonArray{};
    api.CheckWorkspace(project,row["id"].toString(),candidate,criteria,confirm,[reply](const QJsonObject& result) {
        ++reply->calls;
        reply->mainThread=QThread::currentThread()==QCoreApplication::instance()->thread();
        reply->value=result;
        reply->loop.quit();
    });
    if (expected=="current" || expected=="changed")
        require(reply->calls==0,"Source verification completed inline on the UI thread");
    if (!reply->calls) {
        QTimer::singleShot(10000,&reply->loop,&QEventLoop::quit);
        reply->loop.exec();
    }
    const auto result=reply->value;
    require(reply->calls==1 && reply->mainThread && result["workspaceStatus"]==expected &&
            result["candidateId"]==candidate && result["confirmed"]==(confirm && expected=="current") &&
            !result["workspaceReason"].toString().trimmed().isEmpty(),
            QString("Expected workspace %1, got %2: %3").arg(expected,result["workspaceStatus"].toString(),
                                                          result["workspaceReason"].toString()));
}
}
