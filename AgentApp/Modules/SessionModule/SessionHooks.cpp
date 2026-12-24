#include "SessionModule.h"

#include <QCryptographicHash>
#include <QJsonDocument>
#include <QRegularExpression>

namespace {
QString opaqueId(const QJsonArray& parts) {
    // Codex embeds a path in both the handler key and its run ID.
    return QString::fromLatin1(QCryptographicHash::hash(QJsonDocument(parts).toJson(QJsonDocument::Compact),
                                                       QCryptographicHash::Sha256).toHex());
}

QJsonObject hookInfo(const QJsonObject& native) {
    // Only typed enum fields are public. Commands, prompts, source paths,
    // native output and diagnostics can all contain private material.
    QJsonObject result;
    for (const auto name : {"eventName", "handlerType", "source"}) {
        const auto value = native[name].toString();
        static const QRegularExpression token(QStringLiteral("\\A[a-zA-Z]{1,40}\\z"));
        if (token.match(value).hasMatch()) result.insert(name, value);
    }
    return result;
}

bool hashValid(const QString& hash) {
    // Plugin fingerprints bind both the declaration and the plugin contents.
    static const QRegularExpression format(QStringLiteral("\\Asha256:[a-f0-9]{64}(/sha256:[a-f0-9]{64})?\\z"));
    return format.match(hash).hasMatch();
}
}

void SessionModule::HookEvent(Thread& thread, const QString& method, const QJsonObject& params) {
    const auto run = params["run"].toObject();
    const auto id = run["id"].toString();
    const auto status = run["status"].toString();
    const bool start = method == "hook/started";
    if (id.isEmpty() || (start ? status != "running" : (status != "completed" && status != "failed"
        && status != "blocked" && status != "stopped"))) return;
    auto row = hookInfo(run);
    row["id"] = opaqueId({id});
    row["turnId"] = params["turnId"];
    row["status"] = status;
    if (run["executionMode"] == "sync" || run["executionMode"] == "async") row["executionMode"] = run["executionMode"];
    if (run["scope"] == "turn" || run["scope"] == "thread") row["scope"] = run["scope"];
    for (const auto field : {"startedAt", "completedAt", "durationMs"})
        if (run[field].isDouble()) row.insert(field, run[field]);

    // A handler can run repeatedly with the same id in the same second.
    // Never replace a previous completion. The start timestamp on completion
    // can differ from the announcement (actual dispatch vs. preparation).
    auto& rows = thread.hookRuns;
    if (!start) {
        qsizetype candidate = -1;
        for (qsizetype i = 0; i < rows.size(); ++i) {
            const auto pending = rows.at(i).toObject();
            if (pending["status"] != "running" || pending["id"] != row.value("id")
                || pending["turnId"] != row.value("turnId")) continue;
            if (candidate < 0) candidate = i;
            if (pending["startedAt"] == row.value("startedAt")) { candidate = i; break; }
        }
        if (candidate >= 0) return rows.replace(candidate, row);
    }
    rows.append(row);
}

void SessionModule::HookAction(QJsonObject params, bool trust, Reply done) {
    const auto key = params.value("key").toString();
    const auto hash = params.value("currentHash").toString();
    if (trust ? (params.size() != 4 || params["confirmed"] != QJsonValue(true) || key.isEmpty()
                 || !hashValid(hash) || hookWritePending_) : params.size() != 1)
        return done({}, QStringLiteral("请明确确认当前清单中的单个 Hook。"));
    const auto view = view_;
    const auto id = current_;
    const bool loaded = !id.isEmpty() && live_.value(id).subscribed && live_.contains(id);
    const auto scope = loaded ? QStringLiteral("thread") : QStringLiteral("project");
    const auto valid = [this, view, id, loaded] {
        QString reason;
        return view == view_ && id == current_ && VerifyProject(reason)
            && (id.isEmpty() || CollaborationRoot())
            && loaded == (live_.contains(id) && live_.value(id).subscribed);
    };
    const auto target = loaded ? QJsonObject{{"threadId", id}} : QJsonObject{{"cwds", QJsonArray{project_.path}}};
    if (trust) hookWritePending_ = true;
    const auto finish = [this, trust, done = std::move(done)](QJsonObject result, QString failure) {
        if (trust) hookWritePending_ = false;
        done(result, failure);
    };
    const auto read = [this, target, valid, scope, view, id](auto reply) {
        Request("hooks/list", target, [this, valid, scope, view, id, reply](QJsonObject result, QString error) {
            const auto data = result["data"].toArray();
            const auto group = data.size() == 1 ? data.first().toObject() : QJsonObject{};
            if (!valid() || !error.isEmpty() || !sameRoot(group["cwd"].toString(), project_.path)
                || !group["hooks"].isArray() || !group["warnings"].isArray() || !group["errors"].isArray())
                return reply(QJsonObject{}, QHash<QString, QString>{});
            QJsonArray rows;
            QHash<QString, QString> keys;
            const auto errors = group["errors"].toArray().size();
            for (const auto& value : group["hooks"].toArray()) {
                const auto hook = value.toObject();
                const auto rawKey = hook["key"].toString();
                const auto token = opaqueId({project_.id, id, QString::number(view), scope, rawKey});
                if (rawKey.isEmpty() || keys.contains(token)) return reply(QJsonObject{}, QHash<QString, QString>{});
                keys.insert(token, rawKey);
                auto row = hookInfo(hook);
                const auto digest = hook["currentHash"].toString();
                const auto state = hook["trustStatus"].toString();
                const bool review = state == "untrusted" || state == "modified";
                row["key"] = token;
                if (hashValid(digest)) row["currentHash"] = digest;
                if (review || state == "managed" || state == "trusted") row["trustStatus"] = state;
                row["enabled"] = hook["enabled"].toBool();
                row["isManaged"] = hook["isManaged"].toBool(true);
                row["canTrust"] = !errors && review && hook["isManaged"] == QJsonValue(false)
                    && hook["enabled"] == QJsonValue(true) && row.contains("currentHash")
                    && row.contains("eventName") && row.contains("handlerType")
                    && row.contains("source") && row["source"] != "unknown";
                rows.append(row);
            }
            reply(QJsonObject{{"data", rows}, {"scope", scope}, {"errorCount", errors},
                              {"warningCount", group["warnings"].toArray().size()}}, keys);
        });
    };
    read([this, read, valid, key, hash, trust, finish](QJsonObject result, QHash<QString, QString> keys) {
        if (result.isEmpty()) return finish({}, QStringLiteral("未能核对当前项目的原生 Hook 清单。"));
        if (!trust) return finish(result, {});
        bool matches = false;
        for (const auto& entry : result["data"].toArray()) {
            const auto row = entry.toObject();
            if (row["key"] == key && row["currentHash"] == hash && row["canTrust"].toBool()) matches = true;
        }
        if (!matches || !valid()) return finish({}, QStringLiteral("Hook 已变化或不允许信任，请重新核对。"));
        // Identical to the native TUI's single-declaration trust update.
        const QJsonObject value{{keys.value(key), QJsonObject{{"trusted_hash", hash}}}};
        const QJsonObject edit{{"keyPath", "hooks.state"}, {"mergeStrategy", "upsert"}, {"value", value}};
        Request("config/batchWrite", {{"edits", QJsonArray{edit}}, {"reloadUserConfig", true}},
            [read, valid, key, hash, finish](QJsonObject result, QString error) {
                if (!valid() || !error.isEmpty() || result["status"] != "ok")
                    return finish({}, QStringLiteral("未确认 Hook 信任设置，请重新核对。"));
                read([key, hash, finish](QJsonObject updated, const QHash<QString, QString>&) {
                    for (const auto& entry : updated["data"].toArray()) {
                        const auto row = entry.toObject();
                        if (row["key"] == key && row["currentHash"] == hash && row["trustStatus"] == "trusted")
                            return finish(updated, {});
                    }
                    finish({}, QStringLiteral("原生清单尚未确认该 Hook 已受信任，请刷新核对。"));
                });
            });
    });
}
