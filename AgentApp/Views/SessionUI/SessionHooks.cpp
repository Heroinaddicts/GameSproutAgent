#include "SessionTools.h"
#include "Widgets.h"
#include <QHash>
#include <QListWidget>
#include <QMessageBox>
#include <QScrollBar>
#include <QVBoxLayout>

using namespace UiParts;

namespace {
QString hookLabel(const QJsonObject& item) {
    static const QHash<QString,QString> events{
        {"preModelRequest","请求模型前"},{"postModelRequest","请求模型后"},
        {"preToolUse","工具调用前"},{"postToolUse","工具调用后"},{"permissionRequest","申请权限"},
        {"preCompact","压缩前"},{"postCompact","压缩后"},{"sessionStart","会话开始"},
        {"sessionEnd","会话结束"},{"userPromptSubmit","用户提交"},{"subagentStart","Agent 开始"},
        {"subagentStop","Agent 停止"},{"stop","停止"},{"interrupt","中断"}
    };
    static const QHash<QString,QString> kinds{
        {"command","命令"},{"mcpTool","MCP 工具"},{"agent","Agent"},{"prompt","提示"}
    };
    static const QHash<QString,QString> sources{
        {"system","系统"},{"user","用户"},{"project","项目"},{"plugin","插件"},{"mdm","设备管理"},
        {"sessionFlags","会话设置"},{"cloudRequirements","云端要求"},{"cloudManagedConfig","云端托管配置"}
    };
    const auto event = item.value("eventName").toString();
    const auto type = item.value("handlerType").toString();
    const auto source = item.value("source").toString();
    return events.value(event,event) + "  ·  " + kinds.value(type,type) + "  ·  " +
        sources.value(source,QStringLiteral("其他来源"));
}

QString shortDigest(const QString& digest) {
    // A plugin may bind both its declaration and package contents.
    auto parts = digest.split('/');
    for (auto& part : parts) part = part.section(':',-1).left(12);
    return parts.join('/');
}

QString trustLabel(const QJsonObject& item) {
    const auto status = item.value("trustStatus").toString();
    if (status == "managed") return QStringLiteral("由策略管理");
    if (status == "trusted") return QStringLiteral("已信任");
    if (status == "modified") return QStringLiteral("内容已变更");
    if (status == "untrusted") return QStringLiteral("未信任");
    return QStringLiteral("信任状态未知");
}

QString runLabel(const QJsonObject& item) {
    const auto status = item.value("status").toString();
    if (status == "running") return QStringLiteral("运行中");
    if (status == "completed") return QStringLiteral("执行结束");
    if (status == "failed") return QStringLiteral("执行失败");
    if (status == "blocked") return QStringLiteral("已退回");
    if (status == "stopped") return QStringLiteral("已停止");
    return QStringLiteral("状态未知");
}
}

void SessionTools::buildHooks() {
    auto* page = new QWidget;
    auto* layout = new QVBoxLayout(page);
    auto* header = new QHBoxLayout;
    hooksStatus_ = label("hooksStatus",QStringLiteral("Codex 配置的自动操作"));
    hooksStatus_->setWordWrap(true);
    header->addWidget(hooksStatus_,1);
    refreshHooks_ = button("refreshHooks",QStringLiteral("刷新"));
    header->addWidget(refreshHooks_);
    layout->addLayout(header);
    hooks_ = new QListWidget;
    hooks_->setObjectName("hookList");
    hooks_->setAccessibleName(QStringLiteral("Hooks 清单及信任状态"));
    hooks_->setUniformItemSizes(true);
    layout->addWidget(hooks_,1);
    auto* action = new QHBoxLayout;
    auto* hint = label("muted",QStringLiteral("信任后，符合触发条件的操作可能自动执行。请先核对配置。"));
    hint->setWordWrap(true);
    action->addWidget(hint,1);
    trust_ = button("trustHook",QStringLiteral("信任此版本…"));
    trust_->setEnabled(false);
    action->addWidget(trust_);
    layout->addLayout(action);
    runState_ = label("hookRunState",QStringLiteral("本会话暂无运行记录"));
    runState_->setWordWrap(true);
    layout->addWidget(runState_);
    runs_ = new QListWidget;
    runs_->setUniformItemSizes(true);
    runs_->setObjectName("hookRuns");
    runs_->setAccessibleName(QStringLiteral("当前会话的 Hook 运行记录"));
    layout->addWidget(runs_,1);
    if (thread_.isEmpty()) {
        runState_->hide();
        runs_->hide();
    }
    addTab(page,QStringLiteral("Hooks · 自动操作"));
    const auto selected = [this] {
        const auto* item = hooks_->currentItem();
        return item ? item->data(Qt::UserRole).toJsonObject() : QJsonObject{};
    };
    connect(hooks_,&QListWidget::currentRowChanged,this,[this,selected] {
        trust_->setEnabled(hooks_->isEnabled() && selected().value("canTrust").toBool());
    });
    connect(refreshHooks_,&QPushButton::clicked,this,[this] { listHooks(); });
    connect(trust_,&QPushButton::clicked,this,[this,selected] {
        const auto item = selected();
        if (!valid_() || !item.value("canTrust").toBool()) return;
        auto* box = new QMessageBox(QMessageBox::Warning,QStringLiteral("确认信任 Hook"),{},
                                    QMessageBox::Yes|QMessageBox::Cancel,this);
        box->setObjectName("confirmTrustHook");
        box->setAttribute(Qt::WA_DeleteOnClose);
        box->setTextFormat(Qt::PlainText);
        box->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
        box->setDefaultButton(QMessageBox::Cancel);
        box->button(QMessageBox::Yes)->setText(QStringLiteral("信任此版本"));
        box->button(QMessageBox::Cancel)->setText(QStringLiteral("取消"));
        const auto warning = item.value("handlerType") == "command"
            ? QStringLiteral("命令 Hook 可能在模型沙箱之外执行。\n") : QString{};
        box->setText(QStringLiteral("%1\n%2\n版本摘要 · %3\n\n%4信任会写入 Codex 用户配置，并可能影响其他会话。"
                                    "\n请先在源配置中核对操作与版本。无法确认时请选择取消。")
                     .arg(hookLabel(item),trustLabel(item),item.value("currentHash").toString(),warning));
        connect(box,&QDialog::finished,this,[this,selected,item](int decision) {
            if (decision != QMessageBox::Yes || !valid_() || !trust_->isEnabled() || selected() != item) return;
            listHooks({{"key",item.value("key")},{"currentHash",item.value("currentHash")},{"confirmed",true}});
        });
        box->open();
    });
}

void SessionTools::listHooks(QJsonObject trust) {
    hooksOpened_ = true;
    const bool write = !trust.isEmpty();
    hooks_->setEnabled(false);
    hooks_->clear();
    trust_->setEnabled(false);
    refreshHooks_->setEnabled(false);
    hooksStatus_->setText(write ? QStringLiteral("正在核对并保存信任…") : QStringLiteral("正在核对 Hooks…"));
    request(write ? "hooks/trust" : "hooks/list",trust,[this](QJsonObject result,QString error) {
        refreshHooks_->setEnabled(true);
        if (!error.isEmpty() || !result.value("data").isArray()) {
            hooksStatus_->setText(error.isEmpty() ? QStringLiteral("无法核对清单，请刷新。") : error);
            return;
        }
        const auto entries = result.value("data").toArray();
        hooks_->setEnabled(true);
        for (const auto& value : entries) {
            const auto item = value.toObject();
            const auto hash = item.value("currentHash").toString();
            auto title = hookLabel(item) + QStringLiteral("  ·  ") + trustLabel(item);
            if (!item.value("enabled").toBool()) title += QStringLiteral("  ·  已停用");
            if (!hash.isEmpty()) title += "  ·  " + shortDigest(hash);
            auto* row = new QListWidgetItem(title,hooks_);
            row->setData(Qt::UserRole,item);
            row->setToolTip((title+"\n"+hash).toHtmlEscaped());
        }
        if (hooks_->count()) hooks_->setCurrentRow(0);
        const auto scope = result.value("scope") == "thread" ? QStringLiteral("当前会话") : QStringLiteral("当前项目");
        hooksStatus_->setText(QStringLiteral("%1 · %2 项   %3 条警告   %4 个错误")
            .arg(scope).arg(entries.size()).arg(result.value("warningCount").toInt()).arg(result.value("errorCount").toInt()));
    });
}

void SessionTools::showHookRuns(const QJsonArray& rows) {
    if (hookRuns_ == rows) return;
    hookRuns_ = rows;
    const int y = runs_->verticalScrollBar()->value();
    for (qsizetype i=0; i<rows.size(); ++i) {
        const auto run = rows.at(i).toObject();
        const auto duration = run.value("durationMs");
        auto title = runLabel(run) + "  ·  " + hookLabel(run);
        if (duration.isDouble()) title += QStringLiteral("  ·  %1 ms").arg(duration.toInteger());
        auto* item = runs_->item(int(i));
        if (!item) item = new QListWidgetItem(runs_);
        if (item->text() != title) {
            item->setText(title);
            item->setToolTip(title.toHtmlEscaped());
        }
    }
    while (runs_->count() > rows.size()) delete runs_->takeItem(runs_->count()-1);
    runState_->setText(rows.isEmpty() ? QStringLiteral("本会话暂无运行记录") :
        QStringLiteral("本会话运行记录 · %1 次").arg(rows.size()));
    runs_->verticalScrollBar()->setValue(y);
}
