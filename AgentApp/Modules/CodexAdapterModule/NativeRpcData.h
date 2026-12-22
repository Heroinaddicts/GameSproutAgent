#pragma once

#include "../Interface/ICodexAdapterModule.h"
#include "../Shared/NativeErrors.h"

namespace NativeRpcData {
// Only a complete, validated local catalog can establish revocation. An
// error payload from an RPC cannot supply this client-side reason.
inline void checkProfile(const ICodexAdapterModule::PageRequest& request, const QString& cwd,
                         const QString& id, ICodexAdapterModule::Reply done) {
    ICodexAdapterModule::ListPages(request,"permissionProfile/list",{{"cwd",cwd}},"id",
        [id,done=std::move(done)](QJsonObject list,QString error) {
            if (!error.isEmpty()) return done({},error);
            for (const auto& item : list.value("data").toArray()) {
                const auto row = item.toObject();
                if (row["id"] == id && row["allowed"] == QJsonValue(true)) return done({},{});
            }
            done({{"reason","permissionProfileUnavailable"},{"permissionId",id}},
                 QStringLiteral("当前项目已移除或禁用该权限配置，请重新选择权限。"));
        });
}

// A failed RPC may carry machine-readable state. Never pass through message,
// additional details, URLs, arbitrary nested objects or unrecognized tags.
inline QJsonObject failure(const QString& method, const QJsonObject& error) {
    const auto code = error["code"];
    if (!code.isDouble() || code != QJsonValue(code.toInteger())) return {};
    const auto data = error["data"].toObject();
    if (method == "thread/readState/update" && code == -32600 && data["reason"] == "readStateConflict") {
        const auto state = data["readState"].toObject();
        const auto revision = state["revision"].toString();
        if (revision.isEmpty() || revision.size() > 256) return {};
        const auto first = state["firstUnread"];
        QJsonValue position(QJsonValue::Null);
        if (!first.isNull()) {
            const auto row = first.toObject();
            if (row["type"] == "threadStart") position = QJsonObject{{"type","threadStart"}};
            else if (row["type"] == "turn") {
                const auto turn = row["turnId"].toString();
                if (turn.isEmpty() || turn.size() > 256) return {};
                position = QJsonObject{{"type","turn"},{"turnId",turn}};
            } else return {};
        }
        return {{"reason","readStateConflict"},
                {"readState",QJsonObject{{"revision",revision},{"firstUnread",position}}}};
    }
    for (const auto* tag : {"type","config_write_error_code"}) {
        const QJsonObject discriminator{{tag,data[tag]}};
        if (!NativeErrors::rpcCategory(discriminator).isEmpty()) return discriminator;
    }
    return {};
}
}
