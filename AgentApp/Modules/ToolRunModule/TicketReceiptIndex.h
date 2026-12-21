#pragma once

#include "AgentStateFile.h"
#include "IToolRunModule.h"
#include "../Shared/WorkspaceBinding.h"
#include <QDebug>
#include <QHash>
#include <QMap>
#include <QMutex>
#include <QRegularExpression>
#include <QSet>
#include <tuple>

// References only. The native execution identity and all evidence remain in
// the original record. Never adopt items from an on-disk index.
class TicketReceiptIndex {
    using Key = std::tuple<QString,qint64,int,QString>; // ticket directory, number, revision, workspace UUID
    struct Items {
        QMap<QString,QString> hashes;
        QSet<QString> running;
        QString previous;
        bool checked = false;
        bool missing = false;
    };
public:
    using Groups = QMap<Key,Items>;

    static Key key(const ProjectToolRecord& record) {
        const auto& c = record.call;
        return {c.ticketDirectory,c.ticketNumber,c.ticketRevision,record.workspaceId};
    }

    static void collect(Groups& groups, const ProjectToolRecord& record, const QString& file, const QByteArray& bytes) {
        const auto& c = record.call;
        if (c.ticketNumber < 1 || c.ticketRevision < 1 || c.ticketDirectory.isEmpty() || record.workspaceId.isEmpty()) return;
        auto& items = groups[key(record)];
        const auto id = file.chopped(5);
        // An interrupted process can still acquire a verified cancellation
        // after its native session and both leases retire. Do not seal it.
        if (record.status == "running" || (record.status=="unknown" && !record.processAction.isEmpty()))
            items.running.insert(id);
        else items.running.remove(id);
        items.hashes.insert(id,
            QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex()));
    }

    // One recovery pass per session. Interrupted rows have already been
    // replaced. Publish once per revision, never once per recovered record.
    void rebuild(const QString& data, const QString& session, Groups groups, bool complete) {
        if (!complete) {
            // A damaged row might be a failure that superseded a success.
            // Never certify the readable subset as the complete history.
            QMutexLocker lock(&mutex_);
            sessions_.remove(session);
            return;
        }
        for (auto it = groups.begin(); it != groups.end(); ++it) {
            QString error;
            if (!publish(data,session,it.key(),it.value(),error)) qWarning().noquote() << error;
        }
        QMutexLocker lock(&mutex_);
        sessions_.insert(session,std::move(groups));
    }

    bool prepare(const QString& data, const QString& project, const QString& session, qint64 number,
                 int revision, QString& error) {
        const auto directory = WorkspaceBinding::ticket(data,project,number);
        QMutexLocker lock(&mutex_);
        if (!ready(session,error)) return false;
        QJsonObject identity;
        if (!WorkspaceBinding::load(directory,identity,error)) return false;
        const Key id{directory,number,revision,identity["workspaceId"].toString()};
        return publish(data,session,id,sessions_[session][id],error);
    }

    bool update(const QString& data, const ProjectToolRecord& record, const QString& file,
                const QByteArray& bytes, QString& error) {
        const auto& c = record.call;
        if (record.workspaceId.isEmpty()) return true; // No valid binding, no ticket evidence.
        QMutexLocker lock(&mutex_);
        if (!ready(c.sessionId,error)) return false;
        auto& groups = sessions_[c.sessionId];
        collect(groups,record,file,bytes);
        const auto id = key(record);
        return publish(data,c.sessionId,id,groups[id],error);
    }

    void clear() {
        QMutexLocker lock(&mutex_);
        sessions_.clear();
    }

    // Compare the exact bytes seen during recovery or reservation. Never
    // settle a different original or a member of an immutable page.
    bool matchesIntent(const ProjectToolRecord& record,const QString& file,const QByteArray& bytes) {
        QMutexLocker lock(&mutex_);
        const auto session=sessions_.constFind(record.call.sessionId);
        if (session==sessions_.cend()) return false;
        const auto items=session->constFind(key(record));
        if (items==session->cend() || items->missing || !items->checked) return false;
        const auto id=file.chopped(5);
        return items->running.contains(id) && items->hashes.value(id)==
            QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());
    }

private:
    bool ready(const QString& session, QString& error) const {
        if (sessions_.contains(session)) return true;
        error = QStringLiteral("工具回执恢复不完整，无法发布本轮工单清单。");
        return false;
    }

    static bool publish(const QString& data, const QString& session, const Key& id, Items& items, QString& error) {
        const auto& [directory,number,revision,workspace] = id;
        const auto base = QDir(data).filePath("workspaces") + "/";
        const auto suffix = "/tickets/" + QString::number(number);
        const auto invalid = [&] {
            error = QStringLiteral("无法核对工单回执清单的工作区身份。");
            return false;
        };
        // History is input, not permission to write to an arbitrary saved path.
        static const QRegularExpression hash(QStringLiteral("^[a-f0-9]{64}\\z"));
        if (session.isEmpty() || number < 1 || revision < 1 || workspace.isEmpty() ||
            !directory.startsWith(base) || !directory.endsWith(suffix) ||
            directory.size() != base.size()+64+suffix.size() || !hash.match(directory.mid(base.size(),64)).hasMatch())
            return invalid();
        ProjectFileAccess::Directory pin(directory);
        if (pin.resolved != directory) return invalid();
        QJsonObject identity;
        if (!WorkspaceBinding::load(directory,identity,error)) return false;
        const auto project = identity["projectId"].toString();
        if (WorkspaceBinding::ticket(data,project,number) != directory || identity["actorId"] != session ||
            identity["number"].toInteger() != number || identity["workspaceId"] != workspace) return invalid();
        const auto path = QDir(directory).filePath(QStringLiteral("receipts-%1.json").arg(revision));
        if (ProjectFileAccess::isLink(QFileInfo(path))) return invalid();
        const auto incomplete = [&] {
            items.missing = true;
            error = QStringLiteral("工单 %1 修订 %2 缺少原始工具回执，已停用该修订的证据。").arg(number).arg(revision);
            return false;
        };
        if (items.missing) return incomplete();
        const auto pagePath = [&](const QString& sha) {
            return QDir(directory).filePath(QStringLiteral("receipts-%1-%2.json").arg(revision).arg(sha));
        };
        const auto digest = [](const QByteArray& bytes) {
            return QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());
        };
        constexpr int pageSize = 256;
        // Walk the old chain once, before publication. Only terminal originals
        // can be sealed into immutable pages. Never recreate a missing record
        // or promote a readable subset over the last complete index.
        if (!items.checked) {
            QJsonObject head;
            if (!AgentApp::StateFile::Load(path,head,error)) return false;
            if (!head.isEmpty() && QUuid(head["workspaceId"].toString()).isNull()) return invalid();
            if (!head.isEmpty() && head["workspaceId"] == workspace) {
                QSet<QString> seen, sealed;
                auto page = head;
                bool first = true;
                for (;;) {
                    if (page["version"].toInt() != 1 || page["workspaceId"] != workspace
                        || page["project"] != project || page["session"] != session
                        || page["number"].toInteger() != number || page["revision"].toInt() != revision
                        || !page["items"].isArray() || (!first && page["items"].toArray().size() != pageSize))
                        return invalid();
                    for (const auto& ref : page["items"].toArray()) {
                        const auto item = ref.toObject();
                        const auto name = item["id"].toString();
                        if (seen.contains(name) || !hash.match(item["sha256"].toString()).hasMatch()) return invalid();
                        if (!items.hashes.contains(name)) return incomplete();
                        seen.insert(name);
                        if (!first) {
                            if (items.running.contains(name) || items.hashes.value(name) != item["sha256"]) return incomplete();
                            sealed.insert(name);
                        }
                    }
                    if (!page.contains("previous")) break;
                    const auto sha = page["previous"].toString();
                    if (!hash.match(sha).hasMatch()) return invalid();
                    QFile file(pagePath(sha));
                    if (ProjectFileAccess::isLink(QFileInfo(file)) || !file.open(QIODevice::ReadOnly)
                        || !ProjectFileAccess::openedWithin(directory,file) || file.size() > 1024*1024) return incomplete();
                    const auto raw = file.readAll();
                    if (file.error() != QFile::NoError || digest(raw) != sha) return incomplete();
                    page = QJsonDocument::fromJson(raw).object();
                    first = false;
                }
                for (const auto& key : sealed) items.hashes.remove(key);
                items.previous = head.value("previous").toString();
            }
            items.checked = true;
        }
        const auto document = [&](const QJsonArray& refs) {
            QJsonObject data{{"version",1},{"project",project},{"session",session},{"number",number},
                {"revision",revision},{"workspaceId",workspace},{"items",refs}};
            if (!items.previous.isEmpty()) data["previous"] = items.previous;
            return QJsonDocument(data).toJson(QJsonDocument::Compact);
        };
        // Write a sealed page before switching the head. A crash can leave an
        // unreferenced page, never a head pointing to a partial page.
        while (items.hashes.size()-items.running.size() >= pageSize) {
            QJsonArray refs;
            for (auto it = items.hashes.cbegin(); it != items.hashes.cend() && refs.size()<pageSize; ++it)
                if (!items.running.contains(it.key())) refs.append(QJsonObject{{"id",it.key()},{"sha256",it.value()}});
            const auto bytes = document(refs);
            const auto sha = digest(bytes);
            const auto name = pagePath(sha);
            if (ProjectFileAccess::isLink(QFileInfo(name))) return invalid();
            if (!AgentApp::StateFile::SaveBytes(name,bytes,error)) return false;
            items.previous = sha;
            for (const auto& ref : refs) items.hashes.remove(ref.toObject()["id"].toString());
        }
        QJsonArray refs;
        for (auto it = items.hashes.cbegin(); it != items.hashes.cend(); ++it)
            refs.append(QJsonObject{{"id",it.key()},{"sha256",it.value()}});
        return AgentApp::StateFile::SaveBytes(path,document(refs),error);
    }

    QMutex mutex_; // worker publication proof and main-thread finish can update different items
    QHash<QString,Groups> sessions_;
};
