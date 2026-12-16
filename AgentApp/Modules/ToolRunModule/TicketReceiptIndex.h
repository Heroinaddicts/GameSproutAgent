#pragma once

#include "AgentStateFile.h"
#include "IToolRunModule.h"
#include "../Shared/WorkspaceBinding.h"
#include <QDebug>
#include <QHash>
#include <QMap>
#include <QMutex>
#include <QRegularExpression>
#include <tuple>

// References only. The native execution identity and all evidence remain in
// the original record. Never adopt items from an on-disk index.
class TicketReceiptIndex {
    using Key = std::tuple<QString,qint64,int,QString>; // ticket directory, number, revision, workspace UUID
    struct Items {
        QMap<QString,QString> hashes;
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
        groups[key(record)].hashes.insert(file.chopped(5),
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
        // A previous list is only a completeness constraint. Its digests are
        // never imported. A recovered running record may have changed bytes.
        if (!items.checked) {
            QJsonObject previous;
            if (!AgentApp::StateFile::Load(path,previous,error)) return false;
            if (!previous.isEmpty() && QUuid(previous["workspaceId"].toString()).isNull()) return invalid();
            if (!previous.isEmpty() && previous["workspaceId"] == workspace) {
                if (previous["project"] != project || previous["session"] != session ||
                    previous["number"].toInteger() != number || previous["revision"].toInt() != revision ||
                    !previous["items"].isArray()) return invalid();
                for (const auto& ref : previous["items"].toArray())
                    if (!items.hashes.contains(ref.toObject()["id"].toString())) return incomplete();
            }
            items.checked = true;
        }
        QJsonArray refs;
        for (auto it = items.hashes.cbegin(); it != items.hashes.cend(); ++it)
            refs.append(QJsonObject{{"id",it.key()},{"sha256",it.value()}});
        return AgentApp::StateFile::Save(path,{{"project",project},{"session",session},{"number",number},
            {"revision",revision},{"workspaceId",workspace},{"items",refs}},error);
    }

    QMutex mutex_; // worker publication proof and main-thread finish can update different items
    QHash<QString,Groups> sessions_;
};
