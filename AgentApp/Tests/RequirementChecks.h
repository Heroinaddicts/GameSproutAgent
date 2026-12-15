#pragma once
#include "IProjectRequirements.h"
#include <QJsonArray>
#include <QStringList>
#include <stdexcept>

namespace RequirementChecks {
inline void require(bool ok,const QString& reason) {
    if (!ok) throw std::runtime_error(reason.toStdString());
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
}
