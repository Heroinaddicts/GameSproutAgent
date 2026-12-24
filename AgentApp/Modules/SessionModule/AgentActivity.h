#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QMap>
#include <QRegularExpression>
#include <QSet>
#include <QStringList>

// One native thread. The owner filters history by the turn's inProgress
// status; a completed item from the same page is never pending work.
class AgentActivity {
public:
    void event(const QString& method, const QJsonObject& params) {
        if (method == "thread/closed" || method == "client/disconnected") return clear();
        if (method == "turn/started" || method == "turn/completed") {
            const auto turn = params.value("turn").toObject();
            const auto id = turn.value("id").toString();
            if (id.isEmpty() || ended_.contains(id)) return;
            if (method == "turn/completed") {
                ended_.insert(id);
                if (turn_ == id) reset({});
                return;
            }
            if (turn.value("status") != "inProgress") return;
            if (turn_ != id) {
                if (!turn_.isEmpty()) ended_.insert(turn_);
                reset(id);
            }
            for (const auto& value : turn.value("items").toArray()) history(id,value.toObject());
            return;
        }

        const auto turn = params.value("turnId").toString();
        if (!accept(turn)) return;
        if (method == "item/started" || method == "item/completed") {
            project(params.value("item").toObject(),method == "item/completed",false);
        } else if (method == "turn/plan/updated") {
            // The protocol sends a complete plan, without individual step IDs.
            plan_ = {};
            int index = 0;
            for (const auto& value : params.value("plan").toArray()) {
                const auto step = value.toObject();
                const auto key = QStringLiteral("plan:%1").arg(++index);
                const auto text = preview(step.value("step").toString());
                if (step.value("status") == "inProgress")
                    plan_.append(row(key,"plan",QStringLiteral("执行计划步骤"),text));
            }
            publish(params.value("explanation").toString());
        } else {
            const auto id = params.value("itemId").toString();
            if (id.isEmpty() || finished_.contains(id)) return;
            if (method == "item/agentMessage/delta" || method == "item/plan/delta") {
                if (finalAnswers_.contains(id)) return;
                if (streamId_ != id) {
                    streamId_ = id;
                    stream_.clear();
                }
                if (stream_.size() >= Preview) return;
                stream_.append(params.value("delta").toString().left(Preview - stream_.size()));
                if (method == "item/agentMessage/delta") publish(stream_);
                else actions_.insert(id,row(id,"plan",QStringLiteral("拟定计划"),stream_));
            } else if (method == "item/fileChange/patchUpdated" && actions_.value(id).value("kind") == "fileChange") {
                actions_[id]["detail"] = paths(params.value("changes").toArray());
            } else if (method == "item/mcpToolCall/progress" && actions_.value(id).value("kind") == "mcpToolCall") {
                // Concurrent calls can report the same phase. Keep the
                // server/tool identity and update only this native item.
                const auto message = preview(params.value("message").toString());
                if (message.isEmpty()) return;
                actions_[id]["title"] = QStringLiteral("调用 MCP 工具 · ") + message;
                publish(message);
                progressItem_ = id;
            }
        }
    }

    void history(const QString& turnId, const QJsonObject& item) {
        if (accept(turnId)) project(item,false,true);
    }

    QJsonArray rows() const {
        auto result = plan_;
        for (const auto& value : actions_) result.append(value);
        return result;
    }

    QString progress() const {
        return progressItem_.isEmpty() || actions_.contains(progressItem_) ? progress_ : QString{};
    }
    bool hasRows() const { return !plan_.isEmpty() || !actions_.isEmpty(); }
    bool ended(const QString& turn) const { return ended_.contains(turn); }
    void clear() { *this = AgentActivity{}; }

private:
    static constexpr int Preview = 240;
    QString turn_, progress_, progressItem_, streamId_, stream_;
    bool liveProgress_ = false;
    QSet<QString> ended_, finished_, finalAnswers_;
    QMap<QString,QJsonObject> actions_;
    QJsonArray plan_;

    void reset(const QString& turn) {
        turn_ = turn;
        actions_.clear();
        plan_ = {};
        finished_.clear();
        finalAnswers_.clear();
        streamId_.clear();
        stream_.clear();
        if (!turn.isEmpty()) {
            progress_.clear();
            progressItem_.clear();
            liveProgress_ = false;
        }
    }

    bool accept(const QString& turn) {
        if (turn.isEmpty() || ended_.contains(turn)) return false;
        if (turn_.isEmpty()) reset(turn);
        return turn_ == turn;
    }

    // Never include provider errors, tool payloads, diffs, stdout, stdin,
    // reasoning, or the body of a delegated request in navigation previews.
    static QString preview(const QString& text) {
        static const QRegularExpression sensitive(QStringLiteral(
            R"((?:bearer|authorization|password|passwd|api[-_ ]?key|access[-_ ]?key|credential|secret|token|private[-_ ]?key|sk-[\w-]+|https?://\S*[?@]))"),
            QRegularExpression::CaseInsensitiveOption);
        const auto clipped = text.left(Preview);
        if (sensitive.match(clipped).hasMatch()) return QStringLiteral("已隐藏敏感内容");
        return clipped.simplified();
    }

    static QJsonObject row(const QString& id, const QString& kind, const QString& title, const QString& detail) {
        return {{"id",id},{"kind",kind},{"title",title},{"detail",preview(detail)}};
    }

    static QString paths(const QJsonArray& changes) {
        QStringList result;
        for (const auto& value : changes) {
            const auto path = value.toObject().value("path").toString();
            if (!path.isEmpty()) result.append(path.left(Preview));
            if (result.size() == 3) break;
        }
        return preview(result.join(QStringLiteral("、")));
    }

    void publish(const QString& text, bool historical = false) {
        if (historical && liveProgress_) return;
        const auto value = preview(text);
        if (value.isEmpty()) return;
        progress_ = value;
        progressItem_.clear();
        liveProgress_ = !historical;
    }

    void project(const QJsonObject& item, bool complete, bool historical) {
        const auto id = item.value("id").toString(), kind = item.value("type").toString();
        if (id.isEmpty() || kind.isEmpty() || finished_.contains(id)) return;
        const auto status = item.value("status").toString();
        const bool running = status == "inProgress" || (kind == "imageGeneration" && status == "in_progress");
        complete = complete || item.value("completedAtMs").isDouble() || (!status.isEmpty() && !running);
        if (complete) {
            finished_.insert(id);
            actions_.remove(id);
            finalAnswers_.remove(id);
        } else if (historical && (actions_.contains(id) || streamId_ == id)) return;
        if (kind == "agentMessage") {
            const auto phase = item.value("phase").toString();
            if (phase == "commentary") publish(item.value("text").toString(),historical);
            if (phase == "final_answer" && !complete && !historical) finalAnswers_.insert(id);
            return;
        }
        if (complete || (historical && !running)) return;

        QString title, detail;
        if (kind == "commandExecution") {
            title = QStringLiteral("执行命令");
            detail = item.value("command").toString();
        } else if (kind == "fileChange") {
            title = QStringLiteral("修改文件");
            detail = paths(item.value("changes").toArray());
        } else if (kind == "dynamicToolCall" || kind == "mcpToolCall") {
            title = kind == "mcpToolCall" ? QStringLiteral("调用 MCP 工具") : QStringLiteral("调用工具");
            detail = item.value("tool").toString();
            const auto scope = item.value(kind == "mcpToolCall" ? "server" : "namespace").toString();
            if (!scope.isEmpty()) detail.prepend(scope + " · ");
        } else if (kind == "collabAgentToolCall") {
            const auto tool = item.value("tool").toString();
            title = tool == "wait" ? QStringLiteral("等待 Agent") :
                    tool == "spawnAgent" ? QStringLiteral("委派任务") : QStringLiteral("协调 Agent");
            const auto count = item.value("receiverThreadIds").toArray().size();
            detail = count ? QStringLiteral("%1 · %2 个 Agent").arg(tool).arg(count) : tool;
        } else if (kind == "subAgentActivity") {
            const auto action = item.value("kind");
            title = action == "started" ? QStringLiteral("委派任务") :
                    action == "interrupted" ? QStringLiteral("中断 Agent") : QStringLiteral("协调 Agent");
            detail = item.value("agentPath").toString();
        } else if (kind == "plan") {
            title = QStringLiteral("拟定计划");
            detail = item.value("text").toString();
        } else if (kind == "webSearch") {
            title = QStringLiteral("搜索网页");
            detail = item.value("query").toString();
        } else if (kind == "imageView") {
            title = QStringLiteral("查看图片");
            detail = item.value("path").toString();
        } else if (kind == "sleep") {
            title = QStringLiteral("等待");
            detail = QStringLiteral("%1 毫秒").arg(item.value("durationMs").toInteger());
        } else if (kind == "imageGeneration") {
            title = QStringLiteral("生成图片");
        } else if (kind == "contextCompaction") {
            title = QStringLiteral("压缩上下文");
        } else return;
        actions_.insert(id,row(id,kind,title,detail));
    }
};
