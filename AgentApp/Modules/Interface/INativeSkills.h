#pragma once

#include <QList>
#include <QString>
#include <functional>
#include <memory>

// Only the adapter knows the working directory and the paths returned by Codex.
// A completion carries its native identity only while that draft span survives.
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
};
