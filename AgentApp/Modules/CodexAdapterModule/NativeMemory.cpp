#include "CodexAdapterModule.h"
#include "IContextBudgetModule.h"

void CodexAdapterModule::InstallNativeMemory() {
    if (!budgets_) return;
    budgets_->SetNativeMemoryHandler([this](const QString& agent, const QString& method,
                                            const QJsonObject& params, Reply reply) {
        const auto it = sessions_.constFind(agent);
        const auto partition = params.value("partition").toObject();
        const auto turn = partition.value("turnId").toString();
        const auto thread = params.value("threadId").toString();
        if (!ready_ || it == sessions_.cend() || children_.contains(agent) || it->opening || it->interrupting
            || (method != "thread/memory/read" && method != "thread/memory/observe")
            || thread.isEmpty() || thread != it->threadId || sessionByThread_.value(thread) != agent
            || it->nativeModel.model.isEmpty() || partition.value("model") != it->nativeModel.model
            || turn.isEmpty() || turn != it->turnId) {
            reply({}, QStringLiteral("原生记忆未绑定当前回合"));
            return;
        }
        Request(method, params, [this, agent, thread, turn, reply = std::move(reply)](
                const QJsonObject& result, const QString& error) {
            const auto current = sessions_.constFind(agent);
            if (!ready_ || current == sessions_.cend() || current->interrupting
                || current->threadId != thread || current->turnId != turn || sessionByThread_.value(thread) != agent) {
                reply({}, QStringLiteral("原生记忆回合已结束"));
                return;
            }
            reply(result, error);
        }, 3000);
    });
}
