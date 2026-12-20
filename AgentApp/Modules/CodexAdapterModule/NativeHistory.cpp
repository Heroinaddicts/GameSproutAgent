#include "NativeHistory.h"
#include "NativeSpecBinding.h"
#include "NativeTurnOutcome.h"
#include <QCryptographicHash>
#include <QHash>
#include <QSet>
#include <memory>
#include <utility>

namespace NativeHistory {
QString CollaborationEnvelope(const QJsonObject& item) {
    if (item.value("type") != "functionCallOutput" || item.value("name") != "gamesprout_collaboration_event" ||
        !item.value("namespace").isNull() || item.contains("callId") || item.contains("call_id")) return {};
    return item.value("output").toString();
}

bool ProjectCall(const QJsonObject& item) {
    const auto ns = item.value("namespace");
    return item.value("type") == "dynamicToolCall" && (ns.isNull() || ns.isUndefined()) &&
           !item.value("id").toString().trimmed().isEmpty() && !item.value("tool").toString().isEmpty() &&
           item.value("arguments").isObject();
}

bool ProjectResult(const QJsonObject& item, QString& text) {
    text.clear();
    if (!ProjectCall(item)) return false;
    const auto content = item.value("contentItems").toArray();
    if (content.size() != 1) return false;
    const auto part = content.first().toObject();
    if (part.value("type") != "inputText" || !part.value("text").isString()) return false;
    text = part.value("text").toString();
    return item.value("status") == "completed" && item.value("success") == true;
}

namespace {
bool cursorOf(const QJsonObject& page, QString& cursor) {
    const auto next = page.value("nextCursor");
    cursor = next.toString();
    return page.value("data").isArray() && (next.isNull() || (next.isString() && !cursor.isEmpty()));
}

void copyTiming(QJsonObject& item, const QJsonObject& entry) {
    for (const auto key : {"startedAtMs","completedAtMs"})
        if (entry.value(key).isDouble()) item[key] = entry.value(key);
}

// All operations are serial on the adapter's existing RPC channel. The next
// request owns the reader; cancelling the channel drops the continuation.
struct Reader : std::enable_shared_from_this<Reader> {
    Request send;
    Complete done;
    QString thread, receipt, queuedSubmissionId;
    Page page;
    QJsonArray previousHeaders;
    qsizetype index = 0;
    enum class Load { Visible, Headers, Submission, Evidence } load = Load::Visible;
    QHash<QString, QJsonArray> items;
    QHash<QString, QSet<QString>> itemIds;
    QSet<QString> cursors, reconcile, visitedHeaders, visible, seenTurns, submissions;
    bool ambiguous = false, wholeThread = false;

    void fail(const QString& error = {}) {
        done({},error.isEmpty() ? QStringLiteral("原生历史分页不完整或身份冲突，请重新打开会话核对。") : error);
    }

    void finish() {
        // These are status queries only. They cannot advance the visible
        // cursor, authorize a tool or become part of the idle snapshot.
        if (!page.receiptTurn.isEmpty()) reconcile.insert(page.receiptTurn);
        for (const auto turn : page.turns) reconcile.remove(turn.toObject().value("id").toString());
        if ((reconcile.isEmpty() && submissions.isEmpty()) || page.earlier.isEmpty()) return done(std::move(page),{});
        list(page.earlier,true);
    }

    void list(const QString& cursor, bool headersOnly = false) {
        if (visitedHeaders.contains(cursor)) return fail();
        visitedHeaders.insert(cursor);
        QJsonObject params{{"threadId",thread},{"limit",50},{"sortDirection","desc"},{"itemsView","notLoaded"}};
        if (!cursor.isEmpty()) params["cursor"] = cursor;
        send("thread/turns/list",params,[self=shared_from_this(),cursor,headersOnly](const auto& result,const QString& error) {
            if (!error.isEmpty()) return self->fail(error);
            auto& page = self->page;
            const auto rows = result.value("data").toArray();
            QString next;
            if (!cursorOf(result,next) || rows.size() > 50 ||
                (!next.isEmpty() && (rows.isEmpty() || self->visitedHeaders.contains(next)))) return self->fail();
            // Inclusive cursors can repeat a suffix of the preceding page.
            // Only identical adjacent headers describe the same claim. A
            // different turn with the same submission must still be counted.
            qsizetype overlap = 0;
            while (overlap < rows.size() &&
                   self->seenTurns.contains(rows.at(overlap).toObject().value("id").toString())) ++overlap;
            const auto prior = self->previousHeaders.size() - overlap;
            if (prior < 0 || (overlap == rows.size() && !next.isEmpty())) return self->fail();
            for (qsizetype i = 0; i < overlap; ++i)
                if (rows.at(i) != self->previousHeaders.at(prior+i)) return self->fail();
            self->previousHeaders = rows;
            for (qsizetype i = rows.size(); i > overlap; --i) {
                auto turn = rows.at(i-1).toObject();
                const auto id = turn.value("id").toString();
                const auto status = turn.value("status").toString();
                if (id.trimmed().isEmpty() || self->seenTurns.contains(id) ||
                    (turn.contains("threadId") && turn.value("threadId") != self->thread) ||
                    (status == "inProgress" ? (!cursor.isEmpty() || i != 1) :
                     status != "completed" && status != "failed" && status != "interrupted")) return self->fail();
                self->seenTurns.insert(id);
                for (const auto key : {"startedAt","completedAt"}) {
                    const auto seconds = turn.value(key).toInteger(-1);
                    if (seconds >= 0 && seconds <= 253402300799LL)
                        turn[QString::fromLatin1(key) + "Ms"] = seconds * 1000;
                }
                turn["items"] = QJsonArray{};
                if (headersOnly) {
                    if (self->submissions.contains(turn.value("clientTurnId").toString()))
                        page.olderClaims.append(turn);
                    if (self->reconcile.remove(id)) page.reconciled.append(turn);
                    continue;
                }
                if (self->load == Load::Submission && turn.value("clientTurnId") != self->queuedSubmissionId)
                    continue;
                if (self->load == Load::Visible && status == "inProgress" &&
                    !turn.value("clientTurnId").toString().isEmpty())
                    self->submissions.insert(turn.value("clientTurnId").toString());
                self->visible.insert(id);
                page.turns.append(turn);
            }
            if (headersOnly) {
                if ((!self->reconcile.isEmpty() || !self->submissions.isEmpty()) && !next.isEmpty())
                    return self->list(next,true);
                if (!page.olderClaims.isEmpty()) {
                    auto claims = page.turns;
                    for (const auto header : std::as_const(page.olderClaims)) claims.append(header);
                    page.confirmedTurns = NativeSpecBinding::confirmedTurns(self->thread,claims);
                }
                if (self->load == Load::Visible) {
                    self->index = 0;
                    self->wholeThread = false;
                    self->load = Load::Evidence;
                    return self->evidence();
                }
                return self->done(std::move(page),{});
            }
            // Never start reading a candidate's items before proving uniqueness.
            if (self->load == Load::Submission && !next.isEmpty()) return self->list(next);
            page.earlier = next;
            page.confirmedTurns = NativeSpecBinding::confirmedTurns(self->thread,page.turns);
            if (page.turns.isEmpty() || self->load == Load::Headers) return self->finish();
            if (self->load == Load::Submission) {
                const auto target = page.confirmedTurns.value(self->queuedSubmissionId);
                if (target.isEmpty()) return self->finish();
                while (self->index < page.turns.size() && page.turns.at(self->index).toObject().value("id") != target)
                    ++self->index;
                if (self->index == page.turns.size()) return self->fail();
            }
            // A single-page thread needs only one item cursor. A pending
            // envelope also requires this stream to prove uniqueness.
            self->wholeThread = self->load == Load::Visible && cursor.isEmpty() &&
                ((!self->receipt.isEmpty() && !next.isEmpty()) || (next.isEmpty() && rows.size() > 1));
            self->itemsPage({});
        });
    }

    // An older pending dispatch normally needs only its terminal header.
    // A potential continuation additionally needs the exact turn's receipts.
    // Keep those items out of the display page and the submission lookup.
    void evidence() {
        while (index < page.reconciled.size()) {
            const auto turn = page.reconciled.at(index).toObject();
            if (turn.value("status") == "failed" &&
                NativeTurnOutcome::recoveryKind(turn.value("error").toObject()) != CodexRecovery::None)
                return itemsPage({});
            ++index;
        }
        done(std::move(page),{});
    }

    void observeReceipt(const QString& turn, const QJsonObject& item) {
        if (receipt.isEmpty() || ambiguous) return;
        const auto output = CollaborationEnvelope(item).toUtf8();
        if (output.isEmpty()) return;
        if (QCryptographicHash::hash(output,QCryptographicHash::Sha256).toHex() != receipt.toLatin1()) return;
        if (!page.receiptTurn.isEmpty()) {
            page.receiptTurn.clear();
            ambiguous = true;
        } else page.receiptTurn = turn;
    }

    void itemsPage(const QString& cursor) {
        // A pending host envelope is the only exception to the display page
        // boundary. If there are older turns, prove uniqueness across the
        // thread before accepting the candidate; never import the older items.
        const auto& turns = load == Load::Evidence ? page.reconciled : page.turns;
        const auto id = wholeThread ? QString{} : turns.at(index).toObject().value("id").toString();
        QJsonObject params{{"threadId",thread},{"sortDirection","asc"},{"limit",100}};
        if (!wholeThread) params["turnId"] = id;
        if (!cursor.isEmpty()) params["cursor"] = cursor;
        send("thread/items/list",params,[self=shared_from_this(),id](const auto& result,const QString& error) {
            if (!error.isEmpty()) return self->fail(error);
            QString next;
            const auto rows = result.value("data").toArray();
            if (!cursorOf(result,next) || rows.size() > 100 ||
                (!next.isEmpty() && (self->cursors.contains(next) || rows.isEmpty()))) return self->fail();
            for (const auto value : rows) {
                const auto row = value.toObject();
                const auto turn = row.value("turnId").toString();
                auto item = row.value("item").toObject();
                const auto itemId = item.value("id").toString();
                if (turn.trimmed().isEmpty() || (!self->wholeThread && turn != id) || itemId.trimmed().isEmpty() ||
                    item.value("type").toString().isEmpty() ||
                    (row.contains("threadId") && row.value("threadId") != self->thread) ||
                    (item.contains("turnId") && item.value("turnId") != turn)) return self->fail();
                if (self->load != Load::Evidence) self->observeReceipt(turn,item);
                // During an audit the single native stream also supplies the
                // visible page. Older items never enter the display projection.
                if (self->load != Load::Evidence && !self->visible.contains(turn)) {
                    if (self->page.earlier.isEmpty()) return self->fail();
                    continue;
                }
                auto& seen = self->itemIds[turn];
                if (seen.contains(itemId)) return self->fail();
                seen.insert(itemId);
                copyTiming(item,row);
                self->items[turn].append(item);
            }
            if (!next.isEmpty()) {
                self->cursors.insert(next);
                return self->itemsPage(next);
            }
            self->cursors.clear();
            auto& page = self->page;
            if (self->load == Load::Evidence) {
                auto turn = page.reconciled.at(self->index).toObject();
                turn["items"] = self->items.take(id);
                page.reconciled[self->index++] = turn;
                return self->evidence();
            }
            if (self->load == Load::Visible && !self->wholeThread && ++self->index < page.turns.size())
                return self->itemsPage({});
            for (qsizetype i = 0; i < page.turns.size(); ++i) {
                auto turn = page.turns.at(i).toObject();
                turn["items"] = self->items.take(turn.value("id").toString());
                page.turns[i] = turn;
            }
            self->finish();
        });
    }
};
} // namespace

void Read(Request request, const QString& thread, const QString& cursor, const QString& receipt,
          Complete complete, QSet<QString> reconcile, QSet<QString> submissions) {
    auto reader = std::make_shared<Reader>();
    reader->thread = thread;
    reader->receipt = receipt;
    reader->reconcile = std::move(reconcile);
    reader->submissions = std::move(submissions);
    reader->send = std::move(request);
    reader->done = std::move(complete);
    reader->list(cursor);
}
void Probe(Request request, const QString& thread, const QString& turn, const QString& queuedSubmissionId,
           Complete complete, QSet<QString> submissions) {
    auto reader = std::make_shared<Reader>();
    reader->thread = thread;
    reader->queuedSubmissionId = queuedSubmissionId;
    reader->submissions = std::move(submissions);
    reader->load = queuedSubmissionId.isEmpty() ? Reader::Load::Headers : Reader::Load::Submission;
    if (!turn.isEmpty()) reader->reconcile.insert(turn);
    reader->send = std::move(request);
    reader->done = std::move(complete);
    reader->list({});
}
} // namespace NativeHistory
