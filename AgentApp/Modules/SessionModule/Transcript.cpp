#include "Transcript.h"
#include "../Shared/NativeErrors.h"

#include <QJsonDocument>
#include <QStringList>
#include <QStringView>
#include <algorithm>
#include <utility>

namespace {
QString errorText(QString label, const QJsonObject& error) {
    const auto category = NativeErrors::category(error);
    if (!category.isEmpty()) label += QStringLiteral(" · ") + category;
    return label;
}

QString lines(const QJsonArray& content) {
    QStringList parts;
    for (const auto& value : content) {
        const auto part = value.toObject();
        auto text = value.isString() ? value.toString() : part["text"].toString();
        if (part["type"] == "skill") text = "$" + part["name"].toString();
        if (!text.isEmpty()) parts << text;
    }
    return parts.join('\n');
}

QString toolText(const QJsonObject& item) {
    const auto kind = item["type"].toString();
    const auto name = item["tool"].toString(item["name"].toString(kind));
    QStringList parts{name};
    if (kind == "mcpToolCall" && !item["server"].toString().isEmpty())
        parts[0].prepend(item["server"].toString() + QStringLiteral(" · "));
    const auto status = item["status"].toString();
    if (!status.isEmpty()) parts[0] += " · " + status;
    auto add = [&](const QString& text) {
        if (!text.isEmpty()) parts << text;
    };
    add(item["command"].toString());
    add(item["query"].toString());
    add(item["path"].toString());
    if (item["arguments"].isObject())
        add(QString::fromUtf8(QJsonDocument(item["arguments"].toObject()).toJson(QJsonDocument::Compact)));
    for (const auto& change : item["changes"].toArray()) {
        add(change.toObject()["path"].toString());
        add(change.toObject()["diff"].toString());
    }
    for (const auto& child : item["receiverThreadIds"].toArray()) add(child.toString());
    add(item["agentThreadId"].toString());
    if (kind == "subAgentActivity") {
        add(item["agentPath"].toString());
        add(item["kind"].toString());
    }
    add(item["aggregatedOutput"].toString());
    if (item["exitCode"].isDouble()) add(QStringLiteral("退出码 %1").arg(item["exitCode"].toInt()));
    const auto error = item["error"];
    if ((!error.isUndefined() && !error.isNull()) ||
        ((kind == "mcpToolCall" || kind == "dynamicToolCall") &&
         (status == "failed" || !item["success"].toBool(true)))) {
        add(errorText(QStringLiteral("工具调用失败"), error.toObject()));
    } else {
        add(lines(item["contentItems"].toArray()));
        add(item["output"].toString());
        add(lines(item["output"].toArray()));
        add(lines(item["result"].toObject()["content"].toArray()));
    }
    return parts.join('\n');
}
} // namespace

const QJsonArray& Transcript::rows() const {
    // Internal readers may need the latest text before the next UI batch.
    // Keep the complete suffix for that batch, but never apply it twice.
    for (auto it = tails_.begin(); it != tails_.end(); ++it) {
        if (it->applied == it->text.size()) continue;
        auto row = rows_.at(it.key()).toObject();
        auto text = row.value("text").toString();
        text.append(QStringView{it->text}.mid(it->applied));
        row["text"] = text;
        row["role"] = it->role;
        rows_.replace(it.key(), row);
        it->applied = it->text.size();
    }
    return rows_;
}

void Transcript::project(QJsonObject& snapshot) const {
    snapshot["messages"] = rows();
    if (reset_ || !dirty_.isEmpty()) {
        base_ = reset_ ? -1 : revision_;
        ++revision_;
        changes_ = {};
        appends_ = {};
        if (!reset_) {
            auto positions = dirty_.values();
            std::sort(positions.begin(), positions.end());
            for (auto pos : positions) changes_.append(qint64(pos));
            for (auto it = tails_.cbegin(); it != tails_.cend(); ++it)
                if (it->pure) appends_.insert(QString::number(it.key()), it->text);
        }
        reset_ = false;
        dirty_.clear();
        tails_.clear();
    }
    snapshot["messagesRevision"] = revision_;
    snapshot["messagesBaseRevision"] = base_;
    snapshot["messageChanges"] = changes_;
    snapshot["messageAppends"] = appends_;
}

void Transcript::clear() {
    const auto revision = revision_;
    *this = Transcript{};
    revision_ = revision;
}

void Transcript::put(const Key& key, const QString& role, const QString& text, bool append) {
    if (key.first.isEmpty() || key.second.isEmpty() || text.isEmpty()) return;
    if (append) {
        if (reconciling_.contains(key)) return;
        streamed_.insert(key);
    }
    const auto pos = index_.value(key, -1);
    if (pos < 0) {
        if (!reset_) dirty_.insert(rows_.size());
        index_.insert(key, rows_.size());
        rows_.append(QJsonObject{{"id", key.second}, {"turnId", key.first}, {"role", role}, {"text", text}});
        return;
    }
    if (append) {
        auto& tail = tails_[pos];
        if (tail.text.isEmpty()) {
            // An already-dirty row was inserted, replaced or had metadata
            // changed in this batch. It has no safe append-only base.
            tail.pure = !reset_ && !dirty_.contains(pos) && rows_.at(pos).toObject().value("role") == role;
        } else if (tail.role != role) tail.pure = false;
        tail.role = role;
        tail.text.append(text);
        if (!reset_) dirty_.insert(pos);
        return;
    }
    if (!reset_) dirty_.insert(pos);
    // A snapshot replaces the full pending value, including any fragments
    // received since the last view read. Never append it to a partial reply.
    tails_.remove(pos);
    auto row = rows_.at(pos).toObject();
    row["text"] = text;
    row["role"] = role;
    rows_.replace(pos, row);
}

void Transcript::item(const QString& turn, const QJsonObject& item, bool complete, bool deferred) {
    if (item["type"] == "commandExecution" && item["status"] == "inProgress") complete = false;
    if (!complete && index_.contains({turn, item["id"].toString()})) return;
    snapshot(turn, item, complete, deferred);
}

void Transcript::snapshot(const QString& turn, const QJsonObject& item, bool complete, bool deferred) {
    const Key key{turn, item["id"].toString()};
    const auto type = item["type"].toString();
    if (key.second.isEmpty() || type.isEmpty()) return;
    if (finished_.contains(key)) {
        const auto pos = index_.value(key, -1);
        if (!complete || deferred || pos < 0 || !rows_.at(pos).toObject()["outputDeferred"].toBool()) return;
    }
    if (complete) {
        finished_.insert(key);
        openTypes_.remove(key);
        streamed_.remove(key);
        reconciling_.remove(key);
    } else openTypes_.insert(key, type);
    if (type == "userMessage") put(key, "user", lines(item["content"].toArray()));
    else if (type == "hookPrompt")
        put(key, "system", QStringLiteral("原生 Hook 上下文共 %1 段，内容已隐藏，执行结果未核验。")
            .arg(item["fragments"].toArray().size()));
    else if (type == "agentMessage") put(key, "assistant", item["text"].toString());
    else if (type == "reasoning") put(key, "reasoning", lines(item["summary"].toArray()));
    else if (type == "plan") put(key, "plan", item["text"].toString());
    else if (type == "contextCompaction") put(key, "system", QStringLiteral("上下文压缩"));
    else if (type == "enteredReviewMode" || type == "exitedReviewMode") put(key, "system", item["review"].toString());
    else put(key, "tool", toolText(item));
    const auto pos = index_.value(key, -1);
    if (pos < 0) return;
    auto row = rows_.at(pos).toObject();
    if (deferred) {
        row["outputDeferred"] = true;
        row["outputType"] = type;
    } else if (row["outputDeferred"].toBool()) {
        row.remove("outputDeferred");
        row.remove("outputLoading");
        row.remove("outputType");
    } else return;
    rows_.replace(pos, row);
    if (auto tail = tails_.find(pos); tail != tails_.end()) tail->pure = false;
    if (!reset_) dirty_.insert(pos);
}

bool Transcript::loading(const QString& turn, const QString& id, bool pending) {
    const auto pos = index_.value({turn, id}, -1);
    if (pos < 0) return false;
    auto row = rows_.at(pos).toObject();
    if (!row["outputDeferred"].toBool() || row["outputLoading"].toBool() == pending) return false;
    row["outputLoading"] = pending;
    rows_.replace(pos, row);
    if (auto tail = tails_.find(pos); tail != tails_.end()) tail->pure = false;
    if (!reset_) dirty_.insert(pos);
    return true;
}

bool Transcript::output(const QString& turn, const QString& id, const QJsonObject& entry) {
    const auto pos = index_.value({turn, id}, -1);
    if (pos < 0 || entry["turnId"] != turn || entry["outputDeferred"].toBool()) return false;
    const auto value = entry["item"].toObject();
    const auto row = rows_.at(pos).toObject();
    if (value["id"] != id || value["type"] != row["outputType"] || !row["outputLoading"].toBool()) return false;
    // Only nonempty successful command and MCP text can be deferred.
    if (value["type"] == "commandExecution" ? value["aggregatedOutput"].toString().isEmpty()
        : lines(value["result"].toObject()["content"].toArray()).isEmpty()) return false;
    item(turn, value, true);
    return true;
}

void Transcript::terminal(const QJsonObject& turn) {
    const auto id = turn["id"].toString(), status = turn["status"].toString();
    const auto error = turn["error"].toObject();
    if (status == "failed")
        put({id, "turn:" + id}, "error", errorText(QStringLiteral("原生回合失败"), error));
    else if (status == "interrupted")
        put({id, "turn:" + id}, "system", errorText(QStringLiteral("原生回合已中断"), error));
}

void Transcript::update(const QString& method, const QJsonObject& params) {
    const auto turn = params["turnId"].toString();
    if (turn.isEmpty()) return;
    if (method == "item/started" || method == "item/completed") {
        item(turn, params["item"].toObject(), method == "item/completed");
        return;
    }
    if (method == "error") {
        const bool retry = params["willRetry"].toBool();
        put({turn, "turn:" + turn}, retry ? "system" : "error",
            errorText(retry ? QStringLiteral("内核将重试") : QStringLiteral("原生回合出错"),
                      params["error"].toObject()));
        return;
    }
    if (method == "turn/plan/updated") {
        QStringList steps;
        const auto explanation = params["explanation"].toString();
        if (!explanation.isEmpty()) steps << explanation;
        for (const auto& entry : params["plan"].toArray()) {
            const auto step = entry.toObject();
            steps << (step["status"].toString() + " · " + step["step"].toString());
        }
        put({turn, "plan:" + turn}, "system", steps.join('\n'));
        return;
    }
    const Key key{turn, params["itemId"].toString()};
    if (finished_.contains(key)) return;
    const auto delta = params["delta"].toString();
    if (method == "item/agentMessage/delta") put(key, "assistant", delta, true);
    else if (method == "item/plan/delta") put(key, "plan", delta, true);
    else if (method == "item/reasoning/summaryTextDelta") put(key, "reasoning", delta, true);
    else if (method == "item/commandExecution/outputDelta") put(key, "tool", delta, true);
    else if (method == "item/mcpToolCall/progress") put(key, "tool", "\n" + params["message"].toString(), true);
}

QHash<QString, QStringList> Transcript::prepend(Transcript page) {
    QHash<QString, QStringList> reads;
    rows();
    page.rows();
    page.tails_.clear();
    // Arrival order of a live response may overlap the newest history page.
    // A live completion must win, and an item can occupy only one row.
    for (const auto& value : std::as_const(rows_)) {
        const auto row = value.toObject();
        const Key key{row["turnId"].toString(), row["id"].toString()};
        const auto pos = page.index_.value(key, -1);
        if (pos < 0) {
            page.index_.insert(key, page.rows_.size());
            page.rows_.append(row);
            if (openTypes_.contains(key)) page.openTypes_.insert(key, openTypes_.value(key));
            if (streamed_.contains(key)) page.streamed_.insert(key);
            if (reconciling_.contains(key)) page.reconciling_.insert(key);
            continue;
        }
        const auto earlier = page.rows_.at(pos).toObject();
        if (finished_.contains(key)) {
            if (!row["outputDeferred"].toBool() || earlier["outputDeferred"].toBool() || !page.finished_.contains(key))
                page.rows_.replace(pos, row);
            page.openTypes_.remove(key);
        } else if (page.openTypes_.contains(key) && (streamed_.contains(key) || reconciling_.contains(key))) {
            // A delta has no offset or snapshot version. Hold the page until
            // an exact item read or completion, even if the text is identical.
            page.reconciling_.insert(key);
            if (!reconciling_.contains(key)) reads[key.first].append(key.second);
        } else if (!page.finished_.contains(key) && !page.openTypes_.contains(key)) {
            page.rows_.replace(pos, row);
        }
    }
    page.finished_.unite(finished_);
    page.revision_ = revision_;
    page.reset_ = true;
    *this = std::move(page);
    return reads;
}

bool Transcript::reconcile(const QString& turn, const QStringList& ids, const QJsonArray& entries) {
    QSet<QString> pending;
    for (const auto& id : ids)
        if (reconciling_.contains({turn, id})) pending.insert(id);
    if (pending.isEmpty()) return true; // item/completed won the race.
    QHash<QString, QJsonObject> byId;
    for (const auto& value : entries) {
        const auto entry = value.toObject(), native = entry["item"].toObject();
        const auto id = native["id"].toString();
        if (entry["turnId"] != turn || entry["outputDeferred"].toBool()
            || !ids.contains(id) || byId.contains(id)
            || (pending.contains(id) && native["type"] != openTypes_.value({turn, id}))) return false;
        byId.insert(id, entry);
    }
    bool complete = true;
    for (const auto& id : std::as_const(pending)) {
        const auto entry = byId.value(id);
        if (entry.isEmpty()) {
            complete = false;
            continue;
        }
        snapshot(turn, entry["item"].toObject(), entry["completedAtMs"].isDouble(), false);
        reconciling_.remove({turn, id});
    }
    return complete;
}
