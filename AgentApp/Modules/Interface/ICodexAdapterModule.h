#pragma once

#include "AgentLauncherApi.h"
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QSet>
#include <QString>
#include <functional>
#include <utility>

// The module and all callbacks run on the Qt application thread. Requests
// require a ready connection and are never replayed across a disconnect.
class ICodexAdapterModule : public AgentApp::IAgentModule {
public:
    // A nonempty error always indicates failure. For thread/readState/update,
    // an authenticated conflict can also return {reason,readState}. Never
    // treat that state as confirmation of the requested operation. A named
    // resume may report {reason:"permissionProfileUnavailable",permissionId}
    // only after confirming removal or denial in the full project catalog.
    using Reply = std::function<void(QJsonObject result, QString error)>;
    // Notifications carry Undefined. Server requests retain the native
    // string or numeric id and must be answered once via Respond.
    using Listener = std::function<void(QString method, QJsonObject params, QJsonValue requestId)>;

    // _projectId and _profileId are client selections. Only thread/start
    // assigns projectId. Resume and fork must confirm the native project and
    // provider. Fork uses the source threadId, never a client rollout path.
    // On resume a named permissions value is an expectation only. It cannot
    // override the persisted profile. Explicit changes use thread/settings/update.
    // A hot resume marked _needsPermissionUpdate cannot accept input. Apply
    // the narrower thread settings and confirm them with another resume.
    // A settings recheck or reattachment after confirmed unsubscribe
    // uses only {threadId, excludeTurns:true}. Only the
    // owner of a loaded, persisted idle thread with a verified empty queue
    // may request it. Before persistence wait for thread/settings/updated.
    // The adapter must not add credentials, provider or permission overrides.
    virtual void Request(const QString& method, QJsonObject params, Reply reply) = 0;
    virtual void Respond(QJsonValue requestId, QJsonObject result, QString error = {}) = 0;
    virtual quint64 Subscribe(Listener listener) = 0;
    virtual void Unsubscribe(quint64 subscription) = 0;
    virtual void Reconnect() = 0;
    virtual bool Ready() const = 0;
    virtual QString LastError() const = 0;
    // Unverified threads report unknown. client/mcpStatus publishes this same
    // snapshot. servers contains {name,status,tools} for each managed native
    // registration. Top-level status, tools and message describe REA. Never
    // expose launch parameters, credentials, server output or peer diagnostics.
    virtual QJsonObject McpStatus(const QString& threadId) const = 0;

    // Project permission catalogs and terminal lists have opaque cursors and
    // require unique identities across all pages before any selection.
    using PageRequest = std::function<void(const QString&, QJsonObject, Reply)>;
    struct Pages {
        QSet<QString> ids, cursors;
        QJsonArray rows;
    };
    static void ListPages(const PageRequest& request, const QString& method, QJsonObject params,
                          const QString& key, Reply done, Pages pages = {}) {
        request(method, params, [request,method,params,key,done=std::move(done),pages=std::move(pages)]
                (QJsonObject result, QString error) mutable {
            if (!error.isEmpty()) return done({}, error);
            const auto invalid = QStringLiteral("内核返回的列表不完整或标识重复，请重新查询。");
            if (!result.value("data").isArray()) return done({}, invalid);
            for (const auto& entry : result.value("data").toArray()) {
                const auto id = entry.toObject().value(key).toString();
                if (id.isEmpty() || id.trimmed() != id || pages.ids.contains(id) ||
                    (method == "permissionProfile/list" && !entry.toObject().value("allowed").isBool()))
                    return done({}, invalid);
                pages.ids.insert(id);
                pages.rows.append(entry);
            }
            const auto next = result.value("nextCursor");
            if (next.isNull()) return done({{"data", pages.rows}}, {});
            const auto cursor = next.toString();
            if (cursor.isEmpty() || pages.cursors.contains(cursor)) return done({}, invalid);
            pages.cursors.insert(cursor);
            params["cursor"] = cursor;
            ListPages(request, method, params, key, std::move(done), std::move(pages));
        });
    }
};
