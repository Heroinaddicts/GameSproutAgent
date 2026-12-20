#pragma once
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QSet>
#include <functional>

// A single turn-header page plus its native full items. No rollout paths or
// model-facing summaries are used for host decisions.
namespace NativeHistory {
using Reply = std::function<void(const QJsonObject&, const QString&)>;
using Request = std::function<void(const QString&, const QJsonObject&, Reply)>;
struct Page {
    QJsonArray turns;
    QString earlier;
    QString receiptTurn;
    QJsonArray reconciled;
    QJsonArray olderClaims; // Pending submission headers only, never part of display state.
    QHash<QString,QString> confirmedTurns;
};
using Complete = std::function<void(Page, const QString&)>;
QString CollaborationEnvelope(const QJsonObject& item);
bool ProjectCall(const QJsonObject& item);
bool ProjectResult(const QJsonObject& item, QString& text);
void Read(Request request, const QString& thread, const QString& cursor, const QString& receipt,
          Complete complete, QSet<QString> reconcile = {}, QSet<QString> submissions = {});
// A queue probe hydrates only its uniquely matched turn. Detached checks need headers only.
void Probe(Request request, const QString& thread, const QString& turn, const QString& queuedSubmissionId,
           Complete complete, QSet<QString> submissions = {});
} // namespace NativeHistory
