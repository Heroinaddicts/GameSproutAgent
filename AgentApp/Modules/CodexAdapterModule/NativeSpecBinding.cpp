#include "NativeSpecBinding.h"
#include "AgentStateFile.h"
#include "../Shared/ProjectFileAccess.h"
#include <QCryptographicHash>
#include <QDir>
#include <QSet>
#include <QUuid>

namespace {
QString digest(const QString& value) {
    return QString::fromLatin1(QCryptographicHash::hash(value.toUtf8(),QCryptographicHash::Sha256).toHex());
}

bool reject(QString& error) {
    error = QStringLiteral("无法核对原生回合与提交时的项目规格，未采用当前规格。");
    return false;
}

QString path(const QString& root, const NativeSpecBinding& key, const QString& turn, bool create = false) {
    if (!QDir::isAbsolutePath(root) || key.project.isEmpty() || key.actor.isEmpty() || key.thread.isEmpty()) return {};
    const QDir dir(QDir(root).filePath("native-spec-bindings"));
    if (ProjectFileAccess::isLink(QFileInfo(dir.path())) || (create && !dir.mkpath("."))) return {};
    const auto identity = QJsonDocument(QJsonArray{key.project,key.actor,key.thread,turn}).toJson(QJsonDocument::Compact);
    const auto file = dir.filePath(QString::fromLatin1(QCryptographicHash::hash(identity,QCryptographicHash::Sha256).toHex()) + ".json");
    const QFileInfo info(file);
    if (ProjectFileAccess::isLink(info) || (info.exists() && (!info.isFile() || info.size() > 16384))) return {};
    return file;
}

QJsonObject record(const NativeSpecBinding& b) {
    return {{"version",1},{"project",b.project},{"actor",b.actor},{"thread",b.thread},
            {"revision",b.revision},{"submission",b.submission},{"turn",b.turn},
            {"previous",b.previous},{"inputHash",b.inputHash},{"requestHash",b.requestHash}};
}
} // namespace

bool NativeSpecBinding::stage(const QString& root, const QString& predecessor, const QString& text,
                              const QString& request, QString& error) {
    const auto file = path(root,*this,{},true);
    if (file.isEmpty() || revision < 0 || request.isEmpty() || text.isEmpty()) return reject(error);
    submission = QUuid::createUuid().toString(QUuid::WithoutBraces);
    turn.clear();
    previous = predecessor;
    inputHash = digest(text);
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
        binding.previous = data.value("previous").toString();
        binding.inputHash = data.value("inputHash").toString();
        binding.requestHash = data.value("requestHash").toString();
        if (binding.revision < 0 || QUuid(binding.submission).isNull() || binding.inputHash.size() != 64 ||
            binding.requestHash.size() != 64 || data != record(binding)) return reject(error);
    }
    *this = binding;
    return true;
}

bool NativeSpecBinding::matches(const QString& request) const {
    return revision >= 0 && !request.isEmpty() && digest(request) == requestHash;
}

bool NativeSpecBinding::matchesInput(const QJsonObject& nativeTurn) const {
    QString text;
    for (const auto& value : nativeTurn.value("items").toArray()) {
        const auto item = value.toObject();
        if (item.value("type") != "userMessage") continue;
        const auto content = item.value("content").toArray();
        if (!text.isEmpty() || item.value("id").toString().isEmpty() || content.size() != 1 ||
            content.first().toObject().value("type") != "text") return false;
        text = content.first().toObject().value("text").toString();
        if (text.isEmpty()) return false;
    }
    return !text.isEmpty() && digest(text) == inputHash;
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
    if (nativeTurn.trimmed().isEmpty() || nativeTurn == previous ||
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

// Only invoked for a matching host execution slot that lost both replies.
// A prompt match alone is not a receipt: require exactly one new native turn
// after the recorded predecessor, with one unambiguous original user input.
bool NativeSpecBinding::reconcile(const QString& root, const QJsonArray& turns, QString& error) {
    if (turns.isEmpty()) return true;
    if (!read(root,{},error)) return false;
    if (submission.isEmpty()) return true;
    const auto candidate = turns.last().toObject();
    const auto id = candidate.value("id").toString();
    if (id.trimmed().isEmpty() || (previous.isEmpty() ? turns.size() != 1 :
        turns.size() < 2 || turns.at(turns.size()-2).toObject().value("id") != previous)) return true;
    QSet<QString> seen{id};
    for (qsizetype i = 0; i + 1 < turns.size(); ++i) {
        const auto prior = turns.at(i).toObject();
        const auto key = prior.value("id").toString();
        const auto status = prior.value("status").toString();
        if (key.trimmed().isEmpty() || seen.contains(key) ||
            (status != "completed" && status != "failed" && status != "interrupted")) return true;
        seen.insert(key);
    }
    const auto status = candidate.value("status").toString();
    if (status != "inProgress" && status != "completed" && status != "failed" && status != "interrupted") return true;
    return !matchesInput(candidate) || confirm(root,id,error);
}
