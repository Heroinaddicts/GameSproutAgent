#include "CollaborationModule.h"
#include "AgentStateFile.h"
#include "IProjectModule.h"
#include "IProjectRemoval.h"
#include "../Shared/ProjectFileAccess.h"
#include "../Shared/WorkflowRules.h"
#include "../Shared/WorkspaceBinding.h"

#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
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

// Only committed roots belong in numbers. A crash before writing a new
// ticket leaves an intent; a lost committed root must never shrink the set.
bool CollaborationModule::PublishOrigin(const QStringList& origin, qint64 addition, QString& error) const {
    const QDir dir(QDir(projects_->DataDirectory()).filePath("collaboration-origins"));
    const auto name = originFile(origin);
    if (damagedOrigins_.contains(name)) {
        if (!addition) return true;
        error = QStringLiteral("原回合的工单清单中有隔离记录，请先修复后重启。");
        return false;
    }
    const auto path = dir.filePath(name);
    if (!dir.mkpath(".") || ProjectFileAccess::isLink(QFileInfo(dir.path())) || ProjectFileAccess::isLink(QFileInfo(path))) {
        error = QStringLiteral("无法安全写入同源工单清单。");
        return false;
    }
    QJsonArray numbers;
    for (const auto n : groups_.value(originRoots_.value(origin))) {
        const auto& ticket = records_.constFind(n).value();
        if (!ticket.parentNumber) numbers.append(n);
    }
    if (numbers.isEmpty() && !addition) {
        if (!QFileInfo::exists(path) || QFile::remove(path)) return true;
        error = QStringLiteral("无法撤销未落盘工单的同源清单。");
        return false;
    }
    QJsonObject manifest{{"version",1},{"project",origin.at(0)},{"requester",origin.at(1)},
                               {"thread",origin.at(2)},{"turn",origin.at(3)},{"numbers",numbers}};
    if (addition) manifest["preparing"] = addition;
    else {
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
    // Keep the original locator as recovery evidence across repeated restarts.
    QSet<QString> active = damagedOrigins_;
    for (auto it = originRoots_.cbegin(); it != originRoots_.cend(); ++it) {
        if (!PublishOrigin(it.key(),0,error)) return false;
        active.insert(originFile(it.key()));
    }
    // Unrelated stale locators should disappear. Preserve quarantined groups above.
    for (const auto& name : dir.entryList({"*.json"},QDir::Files | QDir::NoSymLinks)) {
        if (active.contains(name) || !WorkflowRules::detail::validCandidate(name.chopped(5))) continue;
        if (!QFile::remove(dir.filePath(name))) {
            error = QStringLiteral("无法清理失效的同源工单清单。");
            return false;
        }
    }
    return true;
}

bool CollaborationModule::HasUnreadableTickets(const QString& project, const QString& requester,
                                               const QString& thread, const QString& turn, qint64 root) const {
    for (const auto& damage : damagedTickets_) {
        if (!damage.project.isEmpty() && !project.isEmpty() && damage.project != project) continue;
        if (!root && turn.isEmpty()) return true; // Project-level recovery query.
        if (damage.root) {
            if (damage.root == root) return true;
            continue;
        }
        if (damage.turn.isEmpty() ||
            (damage.requester == requester && damage.thread == thread && damage.turn == turn)) return true;
    }
    return false;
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
    const auto entries = dir.entryList({"*.json"},QDir::Files | QDir::Hidden);
    for (const auto& file : entries) {
        const auto number = file.chopped(5).toLongLong();
        if (number <= 0 || file != fileName(number)) {
            failures.insert(file,QStringLiteral("文件名不是有效工单号"));
            if (number > 0) noncanonicalNumbers.insert(number);
            continue;
        }
        QFile input(dir.filePath(file));
        const QFileInfo info(input);
        if (ProjectFileAccess::isLink(info) || !info.isFile() || !input.open(QIODevice::ReadOnly) ||
            !ProjectFileAccess::openedWithin(directory_,input)) {
            isolate(number,QStringLiteral("无法安全读取工单文件"));
            continue;
        }
        // Check the version after parsing. Even a missing version can leave a
        // project claim that contradicts the independent workspace or origin.
        const auto document = QJsonDocument::fromJson(input.readAll());
        if (input.error() != QFile::NoError || !document.isObject()) {
            isolate(number,QStringLiteral("无法读取文件或 JSON 损坏"));
            continue;
        }
        const auto object = document.object();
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
    // Quarantine a broken handoff with the same source group. It must not
    // prevent projecting every other requirement belonging to the project.
    LoadSessionWorkFacts();
    for (const auto& ticket : std::as_const(records_))
        if (!ValidHandoff(ticket)) isolate(ticket.number,QStringLiteral("直接任务交接记录无法核对"));
    // A stray 002.json must neither hide a valid 2.json nor permit reusing
    // the only surviving number of a malformed record.
    for (const auto number : std::as_const(noncanonicalNumbers))
        if (!records_.contains(number)) isolate(number,QStringLiteral("工单缺少规范文件名，请核对同号记录"));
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
    // Capture the previous membership before rebuilding any locator, even
    // when all files that still exist decoded successfully.
    QHash<qint64,QStringList> locators;
    const QDir origins(profile.filePath("collaboration-origins"));
    if (!ProjectFileAccess::isLink(QFileInfo(origins.path()))) {
        QHash<QString,QStringList> known;
        for (auto it=roots.cbegin(); it!=roots.cend(); ++it) known.insert(originFile(it.key()),it.key());
        for (const auto& name : origins.entryList({"*.json"},QDir::Files | QDir::NoSymLinks)) {
            if (!WorkflowRules::detail::validCandidate(name.chopped(5))) continue;
            QFile file(origins.filePath(name));
            const bool opened = file.open(QIODevice::ReadOnly) && ProjectFileAccess::openedWithin(origins.path(),file);
            const auto manifest = opened ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject{};
            const QStringList key{manifest["project"].toString(),manifest["requester"].toString(),
                                  manifest["thread"].toString(),manifest["turn"].toString()};
            const bool identified = !key.contains(QString{}) && name == originFile(key);
            bool valid = identified && opened && file.error()==QFile::NoError &&
                         manifest["version"]==1 && manifest["numbers"].isArray();
            auto members = manifest["numbers"].toArray();
            if (manifest.contains("preparing")) {
                const auto candidate = manifest["preparing"].toInteger();
                valid &= candidate > 0 && (members.isEmpty() || candidate > members.last().toInteger());
                // A published ticket resolves an interrupted final manifest
                // write. An intent alone cannot prove a ticket ever existed.
                if (records_.contains(candidate) || quarantined_.contains(candidate)) members.append(candidate);
            }
            qint64 previous = 0;
            for (const auto value : members) {
                const auto number = value.toInteger();
                valid &= number > previous;
                previous = number;
                const auto peer = records_.constFind(number);
                if (peer == records_.cend() || quarantined_.contains(number)) continue;
                valid &= !peer->parentNumber && peer->projectId == key[0] && peer->requesterId == key[1] &&
                         peer->origin.threadId == key[2] && peer->origin.turnId == key[3];
            }
            if (!valid) {
                damagedOrigins_.insert(name);
                const auto source = identified ? key : known.value(name);
                damagedTickets_.append(Damage{source.value(0),source.value(1),source.value(2),source.value(3)});
                recoveryWarnings_.append(QStringLiteral("同源工单清单无法核对，请检查 %1。").arg(name));
            }
            for (const auto value : members) {
                const auto number = value.toInteger();
                if (valid && !records_.contains(number) && !quarantined_.contains(number))
                    isolate(number,QStringLiteral("同源清单中已落盘的工单文件缺失"));
                if (!quarantined_.contains(number)) continue;
                damagedOrigins_.insert(name);
                if (!valid || locators.contains(number)) locators.insert(number,QStringList{});
                else locators.insert(number,key);
            }
        }
    }
    auto isolated = quarantined_.values();
    std::sort(isolated.begin(),isolated.end());
    const auto projects = projects_->Projects();
    const auto* removal = dynamic_cast<const IProjectRemoval*>(projects_);
    // Distinguish damage to a known source from an unidentifiable dependency.
    // These hints can only block work. No damaged record grants permission.
    for (const auto number : std::as_const(isolated)) {
        if (!failures.contains(fileName(number))) continue;
        Damage damage;
        auto source = records_.constFind(number);
        if (source != records_.cend()) {
            damage.project = source->projectId;
            while (source->parentNumber > 0 && source->parentNumber < source->number) {
                const auto parent = records_.constFind(source->parentNumber);
                if (parent == records_.cend() || parent->projectId != damage.project) break;
                source = parent;
            }
            if (source->parentNumber == 0 && !damage.project.isEmpty()) {
                const auto& origin = source->origin;
                if (!source->requesterId.isEmpty() && !origin.threadId.isEmpty() && !origin.turnId.isEmpty()) {
                    damage.requester = source->requesterId;
                    damage.thread = origin.threadId;
                    damage.turn = origin.turnId;
                } else if (origin == CollaborationOrigin{} && !source->history.isEmpty()) {
                    damage.root = source->number;
                }
            }
        }
        bool conflict = false;
        const auto identify = [&](const QString& project) {
            if (damage.project.isEmpty()) damage.project = project;
            else if (damage.project != project) conflict = true;
        };
        // A nonempty field in a damaged file is insufficient to override
        // either a prior dispatch locator or an independent workspace identity.
        // A surviving descendant may point to a missing root. Its own
        // number never appears in the root manifest. Trace the last
        // verifiable parent link without trusting it to grant any work.
        auto anchor = number;
        if (source != records_.cend() && source->parentNumber > 0 &&
            source->parentNumber < source->number && !records_.contains(source->parentNumber))
            anchor = source->parentNumber;
        const auto locator = locators.constFind(anchor);
        if (locator != locators.cend()) {
            const auto& key = locator.value();
            if (key.isEmpty()) conflict = true;
            else {
                identify(key[0]);
                const auto record = records_.constFind(anchor);
                if (record != records_.cend() && (record->parentNumber ||
                    (!record->requesterId.isEmpty() && record->requesterId != key[1]) ||
                    (!record->origin.threadId.isEmpty() && record->origin.threadId != key[2]) ||
                    (!record->origin.turnId.isEmpty() && record->origin.turnId != key[3]))) conflict = true;
                damage.requester = key[1];
                damage.thread = key[2];
                damage.turn = key[3];
                damage.root = 0;
            }
        }
        for (const auto& project : projects) {
            QJsonObject binding;
            QString reason;
            const auto directory = TicketDirectory(project.id,number);
            if (!QFileInfo::exists(directory)) continue;
            if (!WorkspaceBinding::load(directory,binding,reason) || binding["number"].toInteger() != number ||
                binding["projectId"] != project.id || binding["projectRoot"] != project.path) {
                conflict = true;
                continue;
            }
            identify(project.id);
        }
        if (conflict || (!damage.project.isEmpty() && !(removal && removal->IsRemoved(damage.project)) &&
            std::none_of(projects.cbegin(),projects.cend(),[&](const auto& item){return item.id == damage.project;}))) {
            failures[fileName(number)] += QStringLiteral("，项目或来源无法核对（%1），请对照同源清单及 identity.json").arg(damage.project);
            damage = {};
        }
        if (damage.project.isEmpty())
            failures[fileName(number)] += QStringLiteral("，无法判定项目，请核对该工单及工作区身份后重启");
        else if (!damage.turn.isEmpty())
            failures[fileName(number)] += QStringLiteral("，项目 %1，来源回合 %2").arg(damage.project,damage.turn);
        else failures[fileName(number)] += QStringLiteral("，项目 %1").arg(damage.project);
        damagedTickets_.append(std::move(damage));
    }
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
    // An alias or a missing manifest member reserves a number, but its
    // canonical filename may never have existed in the directory.
    QSet<QString> present;
    if (!failures.isEmpty()) {
        for (const auto& name : entries)
            if (failures.contains(name)) present.insert(name);
    }
    QJsonArray files;
    for (auto it = failures.cbegin(); it != failures.cend(); ++it) {
        const bool exists = present.contains(it.key());
        if (exists) files.append(it.key());
        const auto message = exists
            ? QStringLiteral("已隔离 collaborations/%1，%2。").arg(it.key(),it.value())
            : QStringLiteral("已冻结缺失工单 #%1，%2。").arg(it.key().chopped(5),it.value());
        recoveryWarnings_.append(message);
        qWarning().noquote() << message;
    }
    // A model relay also reads the raw files. Rebuild its exclusion list on
    // every restart, including the first clean start after an operator repair.
    const auto path = profile.filePath("collaboration-quarantine.json");
    if (!failures.isEmpty() || QFileInfo::exists(path)) {
        QString error;
        const QJsonObject index{{"files",files},{"numbers",numbers}};
        if (!AgentApp::StateFile::Save(path,index,error)) {
            qCritical().noquote() << error;
            return false;
        }
    }
    return true;
}
