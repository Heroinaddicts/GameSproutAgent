#include "SessionModule.h"
#include "../Shared/NativePermissions.h"

#include <QDir>
#include <utility>

namespace {
using Reply = ICodexAdapterModule::Reply;
using Request = std::function<void(const QString&, QJsonObject, Reply)>;

struct Pages {
    QSet<QString> ids, cursors;
    QJsonArray rows;
};

// These two RPCs use opaque continuation cursors. Do not expose partial
// results, or select a process from an ambiguous or incomplete listing.
void listPages(const Request& request, const QString& method, QJsonObject params,
               Reply done, Pages pages = {}) {
    const bool profiles = method == "permissionProfile/list";
    request(method, params, [request,method,params,profiles,done=std::move(done),pages=std::move(pages)]
            (QJsonObject result, QString error) mutable {
        if (!error.isEmpty()) return done({}, error);
        const auto invalid = QStringLiteral("内核返回的列表不完整或标识重复，请重新查询。");
        if (!result.value("data").isArray()) return done({}, invalid);
        for (const auto& entry : result.value("data").toArray()) {
            const auto row = entry.toObject();
            const auto id = row[profiles ? "id" : "processId"].toString();
            if (id.isEmpty() || pages.ids.contains(id)) return done({}, invalid);
            pages.ids.insert(id);
            if (profiles) {
                if (!row["allowed"].isBool()) return done({}, invalid);
                pages.rows.append(QJsonObject{{"id", id}, {"description", row["description"].toString()},
                    {"allowed", row["allowed"]}, {"permission", NativePermissions::profilePermission(id)}});
            } else {
                if (row["itemId"].toString().isEmpty() || !row["command"].isString() || !row["cwd"].isString())
                    return done({}, invalid);
                pages.rows.append(QJsonObject{{"processId", id}, {"itemId", row["itemId"]},
                                               {"command", row["command"]}, {"cwd", row["cwd"]}});
            }
        }
        const auto next = result.value("nextCursor");
        if (next.isNull() || next.isUndefined()) return done({{"data", pages.rows}}, {});
        const auto cursor = next.toString();
        if (cursor.isEmpty() || pages.cursors.contains(cursor)) return done({}, invalid);
        pages.cursors.insert(cursor);
        params["cursor"] = cursor;
        listPages(request, method, params, std::move(done), std::move(pages));
    });
}
}

void SessionModule::RuntimeNativeAction(const QString& action, QJsonObject params, Reply done) {
    if (!done) return;
    const auto invalid = QStringLiteral("请核对当前项目、会话及操作参数。");
    const bool profiles = action == "permissionProfile/list";
    const bool skills = action == "skills/list";
    const bool write = action == "skills/config/write";
    const bool terminals = action == "thread/backgroundTerminals/list";
    const bool terminate = action == "thread/backgroundTerminals/terminate";
    const bool clean = action == "thread/backgroundTerminals/clean";
    const auto id = params.value("threadId").toString();
    if (!((profiles || skills) && params.isEmpty()) &&
        !(write && params.size() == 2 && params.value("enabled").isBool() &&
          QDir::isAbsolutePath(params.value("path").toString())) &&
        !(terminals && params.size() == 1) &&
        !(terminate && params.size() == 3 && !params.value("processId").toString().isEmpty() &&
          !params.value("itemId").toString().isEmpty()) &&
        !(clean && params.size() == 2 && params.value("confirmed") == QJsonValue(true)))
        return done({}, invalid);

    const auto current = [this,project=project_.id,connection=connection_,view=view_,id,terminal=terminals||terminate||clean] {
        QString error;
        if (!adapter_ || !adapter_->Ready() || connection_ != connection || project_.id != project ||
            rootUnavailable_ || !VerifyProject(error)) return false;
        if (!terminal) return true;
        const auto thread = threads_.constFind(id);
        return !id.isEmpty() && id == current_ && view == view_ && thread != threads_.cend() &&
            thread->projectRoot && !thread->child && !deleting_.contains(id) && !removed_.contains(id) &&
            !archived_.contains(id);
    };
    const auto request = [this,current,invalid](const QString& method, QJsonObject args, Reply reply) {
        if (!current()) return reply({}, invalid);
        Request(method, std::move(args), [current,invalid,reply=std::move(reply)](QJsonObject result, QString error) {
            if (!error.isEmpty()) return reply({}, error);
            if (!current()) return reply({}, invalid);
            reply(std::move(result), {});
        });
    };
    if (profiles) return listPages(request, action, {{"cwd", project_.path}}, std::move(done));
    if (skills || write) {
        // Resolve against the actual project catalog, including disabled
        // skills. The path selector is global to this private Codex home.
        return request("skills/list", {{"cwds", QJsonArray{project_.path}}, {"forceReload", true}},
            [this,request,write,params,done=std::move(done)](QJsonObject result, QString error) {
                if (!error.isEmpty()) return done({}, error);
                const auto groups = result.value("data").toArray();
                const auto group = groups.size() == 1 ? groups.first().toObject() : QJsonObject{};
                const auto invalidSkill = QStringLiteral("未能核实当前项目的技能路径或状态，请刷新技能列表。");
                if (!sameRoot(group["cwd"].toString(), project_.path) || !group["skills"].isArray())
                    return done({}, invalidSkill);
                QJsonArray rows;
                QSet<QString> paths;
                for (const auto& item : group["skills"].toArray()) {
                    const auto row = item.toObject();
                    const auto path = row["path"].toString();
                    if (!QDir::isAbsolutePath(path) || path.startsWith(':') || paths.contains(path) ||
                        row["name"].toString().isEmpty() || !row["enabled"].isBool()) return done({}, invalidSkill);
                    paths.insert(path);
                    rows.append(QJsonObject{{"name", row["name"]}, {"path", path}, {"enabled", row["enabled"]},
                        {"scope", row["scope"].toString()}, {"description", row["description"].toString()}});
                }
                if (!write) return done({{"data", rows}}, {});
                if (!paths.contains(params.value("path").toString())) return done({}, invalidSkill);
                request("skills/config/write", params, [this,done,enabled=params.value("enabled")]
                        (QJsonObject receipt, QString failure) {
                    if (!failure.isEmpty()) return done({}, failure);
                    ListSkills(true);
                    if (receipt.value("effectiveEnabled") != enabled)
                        return done({}, QStringLiteral("内核未确认技能开关，请核对刷新后的列表。"));
                    done({{"effectiveEnabled", enabled}}, {});
                });
            });
    }
    // Read the current owner without resuming the thread or starting its
    // queue. Revoking a running terminal does not require a model grant.
    const QJsonObject thread{{"threadId", id}};
    request("thread/read", {{"threadId", id}, {"includeTurns", false}},
        [this,request,thread,id,action,params,terminals,clean,invalid,done=std::move(done)]
        (QJsonObject result, QString error) {
            if (!error.isEmpty()) return done({}, error);
            const auto root = result.value("thread").toObject();
            if (root["id"] != id || !ProjectRootThread(root)) return done({}, invalid);
            if (terminals) return listPages(request, action, thread, done);
            if (clean) return request(action, thread, done);
            listPages(request, "thread/backgroundTerminals/list", thread,
                [request,id,action,params,done](QJsonObject listing, QString failure) {
                    if (!failure.isEmpty()) return done({}, failure);
                    for (const auto& entry : listing.value("data").toArray()) {
                        const auto row = entry.toObject();
                        if (row["processId"] == params.value("processId") && row["itemId"] == params.value("itemId"))
                            return request(action, {{"threadId", id}, {"processId", row["processId"]}},
                                [done](QJsonObject receipt, QString reason) {
                                    if (!reason.isEmpty()) return done({}, reason);
                                    if (!receipt.value("terminated").isBool())
                                        return done({}, QStringLiteral("未收到终端停止结果，请刷新列表。"));
                                    done({{"terminated", receipt.value("terminated")}}, {});
                                });
                    }
                    done({}, QStringLiteral("后台终端已结束或标识已变化，请刷新列表。"));
                });
        });
}
