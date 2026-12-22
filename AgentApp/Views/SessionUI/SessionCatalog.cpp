#include "Workspace.h"
#include "ISessionModule.h"
#include "Widgets.h"
#include "../../Modules/Shared/NativePermissions.h"

#include <QDialog>
#include <QListWidget>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QVBoxLayout>

using namespace UiParts;

namespace {
QString skillScope(const QString& scope) {
    if (scope == "user") return QStringLiteral("用户");
    if (scope == "repo") return QStringLiteral("项目");
    if (scope == "system") return QStringLiteral("系统");
    if (scope == "admin") return QStringLiteral("管理员");
    return scope;
}
}

void Workspace::showCatalog(Catalog kind) {
    const auto state = sessions_.Snapshot();
    const bool skills = kind == Catalog::Skills;
    const bool terminals = kind == Catalog::Terminals;
    if (sessionDialog_ || !current(state) || !canNavigate(state) || !state.value("ready").toBool() ||
        state.value("rootUnavailable").toBool() || (terminals && (threadId_.isEmpty() || subAgent_))) return;

    auto* dialog = sessionDialog("nativeCatalogDialog",skills ? QStringLiteral("管理技能") :
        terminals ? QStringLiteral("后台终端") : QStringLiteral("权限配置"));
    auto* layout = new QVBoxLayout(dialog);
    layout->setContentsMargins(18,16,18,16);
    layout->setSpacing(10);
    auto* header = new QHBoxLayout;
    auto* title = label("sectionTitle",terminals ? selectedTitle_ : skills ? QStringLiteral("Codex 技能") :
                        QStringLiteral("当前项目的权限配置"));
    title->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
    header->addWidget(title,1);
    auto* reload = button("reloadNativeCatalog",QStringLiteral("刷新"));
    header->addWidget(reload);
    layout->addLayout(header);
    auto* note = label("muted",skills ?
        QStringLiteral("启停设置按技能路径保存到 Codex，其他使用同一路径的项目也会受影响。当前回合不会重新加载技能。") :
        terminals ? QStringLiteral("仅显示本会话在 Codex 中的后台终端。结束后可能丢失尚未保存的进度。") :
        QStringLiteral("目录列出 Codex 的可选配置。当前权限和审核人以会话中核实的设置为准。仅可选择能对应到会话权限的配置。"));
    note->setWordWrap(true);
    layout->addWidget(note);
    auto* list = new QListWidget;
    list->setObjectName("nativeCatalogList");
    list->setAccessibleName(dialog->windowTitle());
    list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    list->setTextElideMode(Qt::ElideMiddle);
    layout->addWidget(list,2);
    auto* detail = new QPlainTextEdit;
    detail->setObjectName("nativeCatalogDetail");
    detail->setAccessibleName(QStringLiteral("选中项详情"));
    detail->setReadOnly(true);
    detail->setTabChangesFocus(true);
    detail->setMinimumHeight(74);
    layout->addWidget(detail,1);
    auto* status = label("nativeCatalogStatus");
    status->setWordWrap(true);
    layout->addWidget(status);
    auto* actions = new QHBoxLayout;
    auto* all = button("cleanTerminalsButton",QStringLiteral("全部结束…"));
    all->setVisible(terminals);
    actions->addWidget(all);
    actions->addStretch();
    auto* close = button("closeNativeCatalog",QStringLiteral("关闭"));
    auto* apply = button("applyNativeCatalog",terminals ? QStringLiteral("结束选中项…") :
                         skills ? QStringLiteral("调整技能…") : QStringLiteral("选择权限"),!terminals);
    actions->addWidget(close);
    actions->addWidget(apply);
    layout->addLayout(actions);
    connect(close,&QPushButton::clicked,dialog,&QDialog::reject);

    const auto valid = [self=QPointer<Workspace>(this),guard=QPointer<QDialog>(dialog)] {
        return self && guard && self->sessionSubscription_ && self->dialogCurrent(guard,self->sessions_.Snapshot());
    };
    const auto row = [list] {
        return list->currentItem() ? list->currentItem()->data(Qt::UserRole).toJsonObject() : QJsonObject{};
    };
    const auto choose = [this,skills,terminals,row,apply,detail] {
        const auto item = row();
        apply->setEnabled(false);
        detail->clear();
        if (item.isEmpty()) return;
        const auto description = item.value("description").toString();
        if (terminals) {
            detail->setPlainText(item.value("command").toString() + QStringLiteral("\n目录 · ") +
                item.value("cwd").toString() + QStringLiteral("\n终端 · ") + item.value("processId").toString());
            apply->setEnabled(!item.value("processId").toString().isEmpty() && !item.value("itemId").toString().isEmpty());
        } else if (skills) {
            detail->setPlainText(description + "\n" + item.value("path").toString());
            apply->setText(item.value("enabled").toBool() ? QStringLiteral("停用技能…") : QStringLiteral("启用技能…"));
            apply->setEnabled(item.value("enabled").isBool() && !item.value("path").toString().isEmpty());
        } else {
            const auto mode = item.value("permission").toString();
            const int index = mode.isEmpty() ? -1 : permission_->findData(mode);
            const bool custom = NativePermissions::isCustom(mode);
            const auto meaning = !item.value("allowed").toBool() ? QStringLiteral("当前策略不允许使用") :
                custom ? QStringLiteral("原生配置 · 可能允许联网，应用后核对实际权限") :
                index < 0 ? QStringLiteral("此配置仅供查看") : QStringLiteral("对应权限 · ") + permission_->itemText(index);
            detail->setPlainText(meaning + "\n" + description);
            apply->setEnabled(item.value("allowed").toBool() && (custom || index >= 0) && permission_->isEnabled() && mode != mode_);
        }
    };
    connect(list,&QListWidget::currentRowChanged,dialog,choose);
    const auto busy = [list,reload,apply,all,status](const QString& text) {
        list->setEnabled(false);
        reload->setEnabled(false);
        apply->setEnabled(false);
        all->setEnabled(false);
        status->setText(text);
    };
    const auto load = [this,skills,terminals,valid,list,all,reload,status,busy,row](const QString& message) {
        if (!valid()) return;
        const auto identity = skills ? "path" : terminals ? "itemId" : "id";
        const auto selected = row().value(identity).toString();
        busy(QStringLiteral("正在读取 Codex…"));
        list->clear();
        const auto method = skills ? "skills/list" : terminals ? "thread/backgroundTerminals/list" : "permissionProfile/list";
        sessions_.NativeAction(method,terminals ? QJsonObject{{"threadId",threadId_}} : QJsonObject{},
            [skills,terminals,valid,list,all,reload,status,selected,identity,message](QJsonObject result,QString error) {
                if (!valid()) return;
                reload->setEnabled(true);
                if (!error.isEmpty()) { status->setText(error); return; }
                int index = 0;
                for (const auto& entry : result.value("data").toArray()) {
                    const auto value = entry.toObject();
                    QString caption;
                    if (terminals)
                        caption = value.value("processId").toString() + "   " + value.value("command").toString().simplified();
                    else if (skills)
                        caption = (value.value("enabled").toBool() ? QStringLiteral("已启用") : QStringLiteral("已停用")) +
                            "   $" + value.value("name").toString() + "   " + skillScope(value.value("scope").toString());
                    else {
                        const auto state = !value.value("allowed").toBool() ? QStringLiteral("受限制") :
                            value.value("permission").toString().isEmpty() ? QStringLiteral("仅供查看") : QStringLiteral("可选择");
                        caption = state + "   " + value.value("id").toString() + "   " +
                            value.value("description").toString().simplified();
                    }
                    if (!selected.isEmpty() && value.value(identity) == selected) index = list->count();
                    auto* item = new QListWidgetItem(caption,list);
                    item->setData(Qt::UserRole,value);
                }
                list->setEnabled(true);
                all->setEnabled(terminals && list->count() > 0);
                if (list->count()) list->setCurrentRow(index);
                status->setText(!message.isEmpty() ? message : list->count() ? QStringLiteral("共 %1 项").arg(list->count()) :
                    terminals ? QStringLiteral("当前会话没有后台终端。") : QStringLiteral("当前项目没有可显示的条目。"));
            });
    };
    connect(reload,&QPushButton::clicked,dialog,[load] { load({}); });
    const auto submit = [this,valid,dialog,skills,terminals,row,busy,load,status,reload,apply,all](bool clean) {
        if (!valid() || !(clean ? all : apply)->isEnabled()) return;
        const auto item = row();
        if (!skills && !terminals) {
            const auto mode = item.value("permission").toString();
            if (!item.value("allowed").toBool() || mode.isEmpty() || (permission_->findData(mode) < 0 && !NativePermissions::isCustom(mode)) ||
                !permission_->isEnabled()) return;
            dialog->accept();
            selectPermission(mode,false);
            return;
        }
        const bool enable = skills && !item.value("enabled").toBool();
        const auto verb = clean ? QStringLiteral("结束全部后台终端") : terminals ? QStringLiteral("结束后台终端") :
            enable ? QStringLiteral("启用技能") : QStringLiteral("停用技能");
        auto* confirm = new QMessageBox(QMessageBox::Warning,verb,{},QMessageBox::Yes | QMessageBox::Cancel,dialog);
        confirm->setAttribute(Qt::WA_DeleteOnClose);
        confirm->setObjectName("confirmNativeAction");
        confirm->setTextFormat(Qt::PlainText);
        if (skills) {
            confirm->setText(verb + " $" + item.value("name").toString() + QStringLiteral("？\n同一路径的其他项目也会受影响。"));
            confirm->setDetailedText(item.value("path").toString());
        } else {
            confirm->setText(clean ? QStringLiteral("结束“%1”内全部后台终端，包括刚启动的终端？").arg(selectedTitle_) :
                QStringLiteral("结束终端 %1？\n%2").arg(item.value("processId").toString(),
                    item.value("command").toString().simplified().left(120)));
            if (!clean) confirm->setDetailedText(item.value("command").toString() + "\n" + item.value("cwd").toString());
        }
        confirm->setDefaultButton(QMessageBox::Cancel);
        confirm->button(QMessageBox::Yes)->setText(verb);
        confirm->button(QMessageBox::Cancel)->setText(QStringLiteral("取消"));
        connect(confirm,&QMessageBox::finished,dialog,[this,valid,item,row,skills,clean,enable,busy,load,status,reload](int answer) {
            if (answer != QMessageBox::Yes || !valid() || row() != item || !reload->isEnabled()) return;
            QJsonObject args;
            QString method;
            if (skills) {
                method = "skills/config/write";
                args = {{"path",item.value("path")},{"enabled",enable}};
            } else {
                args.insert("threadId",threadId_);
                if (clean) {
                    method = "thread/backgroundTerminals/clean";
                    args.insert("confirmed",true);
                } else {
                    method = "thread/backgroundTerminals/terminate";
                    args.insert("processId",item.value("processId"));
                    args.insert("itemId",item.value("itemId"));
                }
            }
            busy(QStringLiteral("等待 Codex 确认…"));
            sessions_.NativeAction(method,args,[valid,skills,clean,enable,load,status,reload](QJsonObject result,QString error) {
                if (!valid()) return;
                if (!error.isEmpty()) {
                    status->setText(error);
                    reload->setEnabled(true);
                    return;
                }
                QString feedback;
                if (skills && result.value("effectiveEnabled") != QJsonValue(enable))
                    feedback = QStringLiteral("实际技能设置与请求不同，请核对列表。");
                if (!skills && !clean && !result.value("terminated").toBool())
                    feedback = QStringLiteral("未确认该终端已结束，已重新查询。");
                load(feedback);
            });
        });
        confirm->open();
    };
    connect(apply,&QPushButton::clicked,dialog,[submit] { submit(false); });
    connect(all,&QPushButton::clicked,dialog,[submit] { submit(true); });
    dialog->resize(554,430);
    dialog->open();
    load({});
}
