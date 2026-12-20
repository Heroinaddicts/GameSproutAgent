#pragma once

#include "OutputPolicy.h"
#include <optional>

struct AgentProject;

namespace DocumentOutput {
// Topic continuity is separate from the grant and the saved prefix.
struct History {
    QString lastUserRequest, lastUserTurn, lastTaskId;
    QString lastAttemptTurn; // Includes explicit continuations, never an intervening question.
    QStringList sources;
    // A private continuation for topic recovery. Paging the UI never advances it.
    QString topicCursor;
    bool missingPredecessor = false, missingSource = false;
    bool incomplete() const { return lastUserTurn.isEmpty() || missingPredecessor || missingSource; }
    bool needsTopic(const QString& request) const;
    void prepend(const History& older, const QString& actor, const QString& thread);

    std::optional<Policy> plan(const QString& actor, const QString& thread, const AgentProject& project,
                               const QString& text, bool user, QString& error) const;
    // Returns true only when a submitted turn supersedes the saved prefix.
    bool start(Policy& output, const QString& turn);
    void published(const QString& file);
};

QString publicationError(const QString& status, const QString& error, const QString& path, bool pending);

// Reconstruct the topic and publication result from native receipts.
// Neither write authority nor a document body can be recovered this way.
class Replay {
public:
    QString projectRoot, outputDirectory;
    QStringList sources;

    void begin();
    void user(History& history, const QString& actor, const QString& thread, const QString& turn, const QString& text);
    void observe(const QJsonObject& item);
    bool finish(QString& status, QString& error);
    bool hasTopic() const { return !precedingUserTurn.isEmpty(); }
    bool missingSource() const { return linkedToEarlier && sources.isEmpty(); }

private:
    QString pending, priorOutput, precedingUserTurn, turnDocument;
    bool userTurn = false, linkedToEarlier = true;
};
} // namespace DocumentOutput
