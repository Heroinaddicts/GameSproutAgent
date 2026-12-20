#pragma once

#include <QJsonArray>
#include <QList>
#include <QString>
#include <functional>
#include <memory>

// Only the adapter knows the working directory and the paths returned by Codex.
// A stored choice is a reference to revalidate, never permission to read a path.
// Free text goes to Codex unchanged, with an empty selection.
class INativeSkills {
public:
    struct Binding;
    using Choice = std::shared_ptr<const Binding>;
    using Selection = QList<Choice>;
    struct Skill {
        QString name;
        QString description;
        Choice choice;
    };
    using Callback = std::function<void(const QList<Skill>& skills, const QString& error)>;
    virtual ~INativeSkills() = default;
    virtual void ListSkills(const QString& sessionId, Callback done) = 0;
    virtual QString SkillName(const Choice& choice) const = 0;
    virtual QJsonArray EncodeSkills(const Selection& skills) const = 0;
    virtual bool DecodeSkills(const QJsonArray& data, Selection& skills) const = 0;
};
