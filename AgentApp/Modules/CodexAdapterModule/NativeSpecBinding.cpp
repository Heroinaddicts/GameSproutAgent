#include "NativeSpecBinding.h"
#include "AgentStateFile.h"
#include "../Shared/ProjectFileAccess.h"
#include <QCryptographicHash>
#include <QDir>
#include <QSet>

namespace {
QString digest(const QString& value) {
    return QString::fromLatin1(QCryptographicHash::hash(value.toUtf8(),QCryptographicHash::Sha256).toHex());
}

bool reject(QString& error) {
    error = QStringLiteral("无法核对原生回合与提交时的项目规格，未采用当前规格。");
    return false;
}

QString path(const QString& root, const NativeSpecBinding& key, const QString& turn, bool create = false,
             const QString& conflict = {}) {
    if (!QDir::isAbsolutePath(root) || key.project.isEmpty() || key.actor.isEmpty() || key.thread.isEmpty()) return {};
    const QDir dir(QDir(root).filePath("native-spec-bindings"));
    if (ProjectFileAccess::isLink(QFileInfo(dir.path())) || (create && !dir.mkpath("."))) return {};
    QJsonArray parts{key.project,key.actor,key.thread,turn};
    if (!conflict.isEmpty()) parts.append(conflict);
    const auto identity = QJsonDocument(parts).toJson(QJsonDocument::Compact);
    const auto file = dir.filePath(QString::fromLatin1(QCryptographicHash::hash(identity,QCryptographicHash::Sha256).toHex()) + ".json");
    const QFileInfo info(file);
    if (ProjectFileAccess::isLink(info) || (info.exists() && (!info.isFile() || info.size() > 16384))) return {};
    return file;
}

QJsonObject record(const NativeSpecBinding& b) {
    return {{"version",1},{"project",b.project},{"actor",b.actor},{"thread",b.thread},
            {"revision",b.revision},{"submission",b.submission},{"turn",b.turn},
            {"requestHash",b.requestHash}};
}

struct PageClaims {
    QHash<QString,QString> confirmed;
    QSet<QString> conflicts;

    void invalidate(const QString& submission) {
        if (submission.isEmpty()) return;
        confirmed.remove(submission);
        conflicts.insert(submission);
    }
};

// Match only audited native headers. Repeated claims stay invalid even
// when a later header looks valid or contains the same user message.
PageClaims claimsFor(const QString& thread, const QJsonArray& turns) {
    PageClaims claims;
    QHash<QString,QString> owners;
    for (const auto& value : turns) {
        const auto header = value.toObject();
        const auto submission = header.value("clientTurnId").toString();
        const auto id = header.value("id").toString();
        const auto owner = owners.constFind(id);
        if (owner != owners.cend()) {
            claims.invalidate(owner.value());
            claims.invalidate(submission);
            continue;
        }
        owners.insert(id,submission);
        if (submission.isEmpty() || claims.conflicts.contains(submission)) continue;
        const auto status = header.value("status").toString();
        if (claims.confirmed.contains(submission) || submission.size() > 512 || submission.trimmed().isEmpty() ||
            thread.trimmed().isEmpty() || id.trimmed().isEmpty() ||
            (header.contains("threadId") && header.value("threadId") != thread) ||
            (status != "inProgress" && status != "completed" && status != "failed" && status != "interrupted")) {
            claims.invalidate(submission);
            continue;
        }
        claims.confirmed.insert(submission,id);
    }
    return claims;
}
} // namespace

bool NativeSpecBinding::stage(const QString& root, const QString& queuedSubmissionId, const QJsonArray& input,
                              const QString& request, QString& error) {
    const auto file = path(root,*this,{},true);
    if (file.isEmpty() || revision < 0 || request.isEmpty() || queuedSubmissionId.trimmed().isEmpty() ||
        queuedSubmissionId.size() > 512 || input.isEmpty() || input.first().toObject()["type"] != "text")
        return reject(error);
    // A detached idle check may free the execution slot while leaving an
    // ambiguous submission unresolved. Preserve it before reusing the slot.
    const auto archived = path(root,*this,{},false,queuedSubmissionId);
    NativeSpecBinding prior{project,actor,thread};
    if (archived.isEmpty() || QFileInfo::exists(archived) || !prior.read(root,{},error)) return reject(error);
    if (!prior.submission.isEmpty()) {
        const auto archive = path(root,prior,{},false,prior.submission);
        auto conflict = record(prior);
        conflict["conflict"] = true;
        QJsonObject existing;
        if (prior.submission == queuedSubmissionId || archive.isEmpty() ||
            !AgentApp::StateFile::Load(archive,existing,error) ||
            (!existing.isEmpty() && existing != conflict)) return reject(error);
        if (existing.isEmpty() && !AgentApp::StateFile::Save(archive,conflict,error)) return false;
    }
    submission = queuedSubmissionId;
    turn.clear();
    requestHash = digest(request);
    return AgentApp::StateFile::Save(file,record(*this),error);
}

bool NativeSpecBinding::read(const QString& root, const QString& nativeTurn, QString& error) {
    const auto file = path(root,*this,nativeTurn);
    QJsonObject data;
    if (file.isEmpty() || !AgentApp::StateFile::Load(file,data,error)) return reject(error);
    NativeSpecBinding binding{project,actor,thread};
    if (!data.isEmpty()) {
        binding.revision = data.value("revision").toInt(-1);
        binding.submission = data.value("submission").toString();
        binding.turn = nativeTurn;
        binding.requestHash = data.value("requestHash").toString();
        if (binding.revision < 0 || binding.submission.trimmed().isEmpty() || binding.submission.size() > 512 ||
            binding.requestHash.size() != 64 || data != record(binding)) return reject(error);
    }
    *this = binding;
    return true;
}

bool NativeSpecBinding::matches(const QString& request) const {
    return revision >= 0 && !request.isEmpty() && digest(request) == requestHash;
}

bool NativeSpecBinding::matchesTurn(const QJsonObject& nativeTurn) const {
    const auto id = nativeTurn.value("id").toString();
    return !submission.isEmpty() && nativeTurn.value("clientTurnId") == submission &&
           !id.trimmed().isEmpty() && (turn.isEmpty() || turn == id) &&
           (!nativeTurn.contains("threadId") || nativeTurn.value("threadId") == thread);
}

void NativeSpecBinding::cancel(const QString& root) const {
    NativeSpecBinding pending{project,actor,thread};
    QString ignored;
    if (!submission.isEmpty() && pending.read(root,{},ignored) && pending.submission == submission)
        QFile::remove(path(root,*this,{}));
}

bool NativeSpecBinding::confirm(const QString& root, const QString& nativeTurn, QString& error) {
    if (submission.isEmpty()) return reject(error);
    if (!turn.isEmpty()) {
        if (turn == nativeTurn) return true;
        // Contradictory RPC/notification identities must also fail on a cold resume.
        NativeSpecBinding prior{project,actor,thread};
        if (prior.read(root,turn,error) && prior == *this)
            AgentApp::StateFile::Save(path(root,*this,turn),{{"conflict",true}},error);
        return reject(error);
    }
    NativeSpecBinding pending{project,actor,thread}, saved{project,actor,thread};
    if (nativeTurn.trimmed().isEmpty() ||
        !pending.read(root,{},error) || pending != *this || !saved.read(root,nativeTurn,error)) return reject(error);
    auto confirmed = *this;
    confirmed.turn = nativeTurn;
    if (!saved.submission.isEmpty() && saved != confirmed) return reject(error);
    if (saved.submission.isEmpty() &&
        !AgentApp::StateFile::Save(path(root,*this,nativeTurn),record(confirmed),error)) return false;
    *this = confirmed;
    cancel(root);
    return true;
}

QHash<QString,QString> NativeSpecBinding::confirmedTurns(const QString& thread, const QJsonArray& turns) {
    return claimsFor(thread,turns).confirmed;
}

bool NativeSpecBinding::reconcile(const QString& root, const QJsonArray& turns, QString& error) {
    if (!read(root,{},error)) return false;
    if (submission.isEmpty()) return true;
    const auto claims = claimsFor(thread,turns);
    if (claims.conflicts.contains(submission)) return reject(error);
    const auto matched = claims.confirmed.value(submission);
    return matched.isEmpty() || confirm(root,matched,error);
}
