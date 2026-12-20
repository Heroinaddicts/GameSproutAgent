#pragma once

#include "INativeSkills.h"
#include "ISessionModule.h"
#include <QHash>
#include <QListWidget>

class QPlainTextEdit;
class QLabel;

// An in-panel overlay: it never takes focus or reserves space in the composer.
class SkillSuggestions final : public QListWidget {
public:
    SkillSuggestions(QWidget* panel, QPlainTextEdit* input, INativeSkills& source);
    void SetOwner(const AgentSession& owner);
    bool CanRestore(const AgentDraft& draft) const;
    void Restore(const QString& sessionId, const AgentDraft& draft);
    INativeSkills::Selection Selected(const QString& sessionId) const;

private:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void Dismiss();
    void UpdateToken();
    void Display(const QString& status = {});
    void Place();
    void Accept(QListWidgetItem* item);
    void Edit(int position, int removed, int added);

    struct Span {
        int start, end;
        INativeSkills::Choice choice;
    };
    QList<Span> SavedSpans(const AgentDraft& draft) const;
    QHash<QString, QList<Span>> selections_;
    QPlainTextEdit* input_;
    QLabel* notice_;
    INativeSkills& source_;
    AgentSession owner_;
    QList<INativeSkills::Skill> skills_;
    QString prefix_, status_;
    int start_ = -1;
    bool inserting_ = false, composing_ = false;
    quint64 request_ = 0;
};
