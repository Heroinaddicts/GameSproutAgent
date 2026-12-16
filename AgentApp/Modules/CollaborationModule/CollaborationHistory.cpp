#include "CollaborationModule.h"
#include "AgentStateFile.h"
#include "IProjectModule.h"
#include "../Shared/ProjectFileAccess.h"
#include "../Shared/WorkflowRules.h"

#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <algorithm>
#include <limits>
#include <utility>

namespace {
QString fileName(qint64 number) {
    return QString::number(number) + ".json";
}

QString originFile(const QStringList& origin) {
    const auto bytes = QJsonDocument(QJsonArray::fromStringList(origin)).toJson(QJsonDocument::Compact);
    return QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex()) + ".json";
}

bool restoreRepairs(CollaborationRequest& source, const QJsonArray& turns,
                    const QMap<qint64,CollaborationRequest>& records, QMultiHash<qint64,qint64>& dependents) {
    for (const auto& entry : turns) {
        const auto row = entry.toObject();
        const int revision = row["revision"].toInt();
        if (source.origin.turnId.isEmpty() || row["thread"].toString().isEmpty() || row["turn"].toString().isEmpty() ||
            row["userRequest"].toString().trimmed().isEmpty() || !row["owners"].isObject() ||
            revision < 1 || revision > source.revision || source.history.at(revision-1).action != "reopen") return false;
        auto& event = source.history[revision-1];
        if (!event.sourceTurn.isEmpty()) return false;
        event.sourceThread = row["thread"].toString();
        event.sourceTurn = row["turn"].toString();
        const auto owners = row["owners"].toObject();
        if (owners.value(source.responderId).toInteger() != source.number) return false;
        for (auto peer = owners.begin(); peer != owners.end(); ++peer) {
            const auto ticket = records.constFind(peer.value().toInteger());
            if (ticket == records.cend() || ticket->origin != source.origin || ticket->parentNumber ||
                ticket->requesterId != source.requesterId || ticket->projectId != source.projectId ||
                ticket->responderId != peer.key()) return false;
            if (ticket->number != source.number) dependents.insert(ticket->number,source.number);
        }
    }
    return true;
}
}

// This is a locator, not a second ledger. Membership changes only on creation
// or recovery. The relay rechecks each ticket, including its current status.
bool CollaborationModule::PublishOrigin(const QStringList& origin, qint64 addition, QString& error) const {
    const QDir dir(QDir(projects_->DataDirectory()).filePath("collaboration-origins"));
    const auto path = dir.filePath(originFile(origin));
    if (!dir.mkpath(".") || ProjectFileAccess::isLink(QFileInfo(dir.path())) || ProjectFileAccess::isLink(QFileInfo(path))) {
        error = QStringLiteral("无法安全写入同源工单清单。");
        return false;
    }
    QJsonArray numbers;
    for (const auto n : groups_.value(originRoots_.value(origin))) {
        const auto& ticket = records_.constFind(n).value();
        if (!ticket.parentNumber) numbers.append(n);
    }
    if (addition) numbers.append(addition);
    if (numbers.isEmpty()) {
        if (!QFileInfo::exists(path) || QFile::remove(path)) return true;
        error = QStringLiteral("无法撤销未落盘工单的同源清单。");
        return false;
    }
    const QJsonObject manifest{{"version",1},{"project",origin.at(0)},{"requester",origin.at(1)},
                               {"thread",origin.at(2)},{"turn",origin.at(3)},{"numbers",numbers}};
    if (!addition) {
        QJsonObject prior;
        QString ignored;
        if (AgentApp::StateFile::Load(path,prior,ignored) && prior == manifest) return true;
    }
    return AgentApp::StateFile::Save(path,manifest,error);
}

bool CollaborationModule::RebuildOrigins(QString& error) const {
    const QDir dir(QDir(projects_->DataDirectory()).filePath("collaboration-origins"));
    if (ProjectFileAccess::isLink(QFileInfo(dir.path()))) {
        error = QStringLiteral("同源工单清单目录不能是链接。");
        return false;
    }
    QSet<QString> active;
    for (auto it = originRoots_.cbegin(); it != originRoots_.cend(); ++it) {
        if (!PublishOrigin(it.key(),0,error)) return false;
        active.insert(originFile(it.key()));
    }
    // A missing or quarantined group must not leave a previous locator behind.
    for (const auto& name : dir.entryList({"*.json"},QDir::Files | QDir::NoSymLinks)) {
        if (active.contains(name) || !WorkflowRules::detail::validCandidate(name.chopped(5))) continue;
        if (!QFile::remove(dir.filePath(name))) {
            error = QStringLiteral("无法清理失效的同源工单清单。");
            return false;
        }
    }
    return true;
}

bool CollaborationModule::Launch(AgentApp::AgentModuleApi*) {
    const QDir profile(projects_->DataDirectory());
    const QDir dir(profile.filePath("collaborations"));
    if (!dir.mkpath(".") || !dir.isReadable()) return false;
    directory_ = dir.absolutePath();

    // Build the complete graph before publishing anything. File order must not
    // decide which of two conflicting operations can start a model turn.
    QMap<QString,QString> failures;
    QSet<qint64> noncanonicalNumbers;
    QMultiHash<qint64,qint64> dependents;
    QList<qint64> pending;
    auto isolate = [&](qint64 number, const QString& reason) {
        if (quarantined_.contains(number)) return;
        quarantined_.insert(number);
        failures.insert(fileName(number),reason);
        pending.append(number);
    };
    for (const auto& file : dir.entryList({"*.json"},QDir::Files | QDir::Hidden)) {
        const auto number = file.chopped(5).toLongLong();
        if (number <= 0 || file != fileName(number)) {
            failures.insert(file,QStringLiteral("文件名不是有效工单号"));
            if (number > 0) noncanonicalNumbers.insert(number);
            continue;
        }
        QJsonObject object;
        QString error;
        if (ProjectFileAccess::isLink(QFileInfo(dir.filePath(file))) ||
            !AgentApp::StateFile::Load(dir.filePath(file),object,error,std::numeric_limits<int>::max()) || object.isEmpty()) {
            unreadableTickets_ = true;
            isolate(number,QStringLiteral("无法读取文件、JSON 损坏或版本不兼容"));
            continue;
        }
        CollaborationRequest request;
        const bool supported = object.value("version").toInt() == 1;
        const bool valid = supported && DecodeRecord(object,request) && request.number == number;
        if (!valid) {
            isolate(number,supported ? QStringLiteral("工单编号、字段或事件顺序无效") : QStringLiteral("工单版本不兼容"));
            // Even an early workflow/version rejection may retain an identifiable
            // parent or dispatch turn. These fields can only restrict recovery.
            request = {};
            request.projectId = object["project"].toString();
            request.requesterId = object["requester"].toString();
            request.responderId = object["responder"].toString();
            const auto origin = object.value("origin").toObject();
            request.origin = {origin["thread"].toString(),origin["turn"].toString(),origin["userRequest"].toString()};
            request.parentNumber = object["parentNumber"].toInteger();
            request.parentRevision = object["parentRevision"].toInt();
            request.number = number;
        } else if (object.contains("repairTurns")) {
            if (!object["repairTurns"].isArray()) isolate(number,QStringLiteral("返修记录格式无效"));
            else repairTurns_.insert(number,object["repairTurns"].toArray());
        }
        records_.insert(number,std::move(request));
    }
    // A stray 002.json must neither hide a valid 2.json nor permit reusing
    // the only surviving number of a malformed record.
    for (const auto number : std::as_const(noncanonicalNumbers))
        if (!records_.contains(number)) quarantined_.insert(number);
    for (auto it = repairTurns_.cbegin(); it != repairTurns_.cend(); ++it) {
        auto& source = records_.find(it.key()).value();
        if (!restoreRepairs(source,it.value(),records_,dependents))
            isolate(it.key(),QStringLiteral("返修回合或关联工单无效"));
    }
    QHash<QStringList,qint64> roots;
    for (const auto& request : std::as_const(records_)) {
        if (!request.parentNumber) {
            // Group by authenticated dispatch identity, not mutable user text.
            // A single representative keeps the links linear in group size.
            const auto& origin = request.origin;
            if (request.projectId.isEmpty() || request.requesterId.isEmpty() ||
                origin.threadId.isEmpty() || origin.turnId.isEmpty()) continue;
            const QStringList key{request.projectId,request.requesterId,origin.threadId,origin.turnId};
            const auto first = roots.value(key);
            if (!first) roots.insert(key,request.number);
            else {
                dependents.insert(first,request.number);
                dependents.insert(request.number,first);
                const auto& source = records_.constFind(first).value();
                if (source.origin.userRequest != origin.userRequest ||
                    source.workflow.value("specRevision") != request.workflow.value("specRevision"))
                    isolate(request.number,QStringLiteral("同一来源工单的用户需求或规格修订冲突"));
            }
            continue;
        }
        const auto parent = records_.constFind(request.parentNumber);
        if (parent == records_.cend() || parent->projectId != request.projectId ||
            parent->responderId != request.requesterId || parent->revision < request.parentRevision ||
            (WorkflowRules::verificationOnly(parent->workflow) && !WorkflowRules::verificationOnly(request.workflow))) {
            isolate(request.number,QStringLiteral("父工单或其修订无效"));
            continue;
        }
        dependents.insert(parent->number,request.number);
        // Do not wake an active parent on the strength of incomplete evidence.
        // A previous revision's dependency cannot block a newer execution.
        if (parent->revision == request.parentRevision && (parent->status == "accepted" || parent->status == "returned"))
            dependents.insert(request.number,parent->number);
    }
    const auto propagate = [&] {
        while (!pending.isEmpty()) {
            const auto failed = pending.takeLast();
            for (const auto dependent : dependents.values(failed))
                isolate(dependent,QStringLiteral("关联工单 #%1 已隔离").arg(failed));
        }
    };
    propagate();
    // A malformed record cannot claim a healthy operation. Two otherwise
    // valid records claiming it are ambiguous and must both be isolated.
    decltype(operations_) candidates;
    for (const auto& request : std::as_const(records_)) {
        if (quarantined_.contains(request.number)) continue;
        for (const auto& event : request.history) {
            auto& prior = candidates[event.actorId][event.operationId];
            if (prior) {
                const auto reason = QStringLiteral("同一会话的操作标识重复");
                isolate(prior,reason);
                isolate(request.number,reason);
            } else prior = request.number;
        }
    }
    propagate();

    QJsonArray numbers;
    auto isolated = quarantined_.values();
    std::sort(isolated.begin(),isolated.end());
    for (const auto number : std::as_const(isolated)) {
        numbers.append(number);
        // An invalid file named after the largest representable integer cannot
        // exhaust the sequence. Its original path stays reserved by Save.
        if (number != std::numeric_limits<qint64>::max()) lastNumber_ = std::max(lastNumber_,number);
        const auto record = records_.take(number);
        for (const auto& event : record.history) {
            auto actor = candidates.find(event.actorId);
            if (actor != candidates.end()) {
                const auto owner = actor->value(event.operationId);
                if (owner && owner != number) continue;
                actor->remove(event.operationId);
                if (actor->isEmpty()) candidates.erase(actor);
            }
            isolatedOperations_.insert({event.actorId,event.operationId});
        }
        if (!record.origin.turnId.isEmpty())
            isolatedAssignments_.insert({record.projectId,record.requesterId,record.origin.threadId,
                                         record.origin.turnId,record.responderId});
        repairTurns_.remove(number);
    }
    if (!records_.isEmpty()) lastNumber_ = std::max(lastNumber_,records_.lastKey());
    // Only publish indexes after the entire dependency graph has passed recovery.
    operations_ = std::move(candidates);
    for (const auto& ticket : std::as_const(records_)) IndexTicket(ticket);
    QString manifestError;
    if (!RebuildOrigins(manifestError)) {
        qCritical().noquote() << manifestError;
        return false;
    }
    LoadSessionWorkFacts();
    for (auto it = failures.cbegin(); it != failures.cend(); ++it) {
        const auto message = QStringLiteral("已隔离 collaborations/%1，%2。").arg(it.key(),it.value());
        recoveryWarnings_.append(message);
        qWarning().noquote() << message;
    }
    // A model relay also reads the raw files. Rebuild its exclusion list on
    // every restart, including the first clean start after an operator repair.
    const auto path = profile.filePath("collaboration-quarantine.json");
    if (!failures.isEmpty() || QFileInfo::exists(path)) {
        QString error;
        const QJsonObject index{{"files",QJsonArray::fromStringList(failures.keys())},{"numbers",numbers}};
        if (!AgentApp::StateFile::Save(path,index,error)) {
            qCritical().noquote() << error;
            return false;
        }
    }
    return true;
}
