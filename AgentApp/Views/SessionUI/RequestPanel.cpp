#include "RequestPanel.h"
#include "ISessionModule.h"
#include "Widgets.h"
#include "InputComposition.h"

#include <QDialog>
#include <QDialogButtonBox>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLineEdit>
#include <QMap>
#include <QMenu>
#include <QMessageBox>
#include <QScrollArea>
#include <QTextBrowser>
#include <QVBoxLayout>
#include <cmath>

using namespace UiParts;

namespace {
constexpr auto command = "item/commandExecution/requestApproval";
constexpr auto files = "item/fileChange/requestApproval";
constexpr auto permissions = "item/permissions/requestApproval";
constexpr auto input = "item/tool/requestUserInput";
constexpr auto elicitation = "mcpServer/elicitation/request";

QJsonArray choicesFor(const QString& method,const QJsonObject& params) {
    const auto offered = params.value("availableDecisions");
    if (!offered.isNull() && !offered.isUndefined()) return offered.toArray();
    // File changes support session approval directly. Never infer a reusable
    // command grant or policy rule when the server did not offer one.
    return method == files ? QJsonArray{"accept","acceptForSession","decline","cancel"}
                           : QJsonArray{"accept","decline","cancel"};
}

bool serviceForm(const QJsonObject& params) {
    const auto mode = params.value("mode").toString();
    const auto schema = params.value("requestedSchema").toObject();
    if ((mode != "form" && mode != "openai/form" && mode != "openaiForm") ||
        params.value("serverName").toString().isEmpty() || schema.value("type") != "object" ||
        !schema.value("properties").isObject()) return false;
    const auto fields = schema.value("properties").toObject();
    for (const auto& key : schema.value("required").toArray())
        if (!fields.contains(key.toString())) return false;
    for (const auto& field : fields) {
        const auto type = field.toObject().value("type").toString();
        if (type != "string" && type != "number" && type != "integer" && type != "boolean") return false;
    }
    return true;
}

// The session binds changes to this exact request. Never infer a diff from
// transcript text or borrow a neighboring tool result.
QString fileDetails(const QJsonArray& changes) {
    QStringList parts;
    for (const auto& value : changes) {
        const auto change = value.toObject();
        const auto path = change.value("path").toString();
        const auto kind = change.value("kind").toObject();
        const auto type = kind.value("type").toString();
        const auto destination = kind.value("move_path").toString();
        const auto diff = change.value("diff").toString();
        if (path.trimmed().isEmpty() || diff.isEmpty() ||
            (type != "add" && type != "update" && type != "delete")) return {};
        const auto operation = type == "add" ? QStringLiteral("新增") : type == "delete" ? QStringLiteral("删除") :
            destination.isEmpty() ? QStringLiteral("修改") : QStringLiteral("移动");
        auto header = QStringLiteral("【%1】%2").arg(operation,path);
        if (!destination.isEmpty()) header += QStringLiteral(" → ") + destination;
        parts << header + '\n' + diff;
    }
    return parts.join("\n\n");
}

QJsonArray pending(const QJsonObject& state) {
    QJsonArray list;
    for (const auto& value : state.value("requests").toArray()) {
        const auto request = value.toObject();
        const auto id = request.value("id");
        const auto owner = request.value("params").toObject().value("threadId").toString();
        if ((id.isDouble() || id.isString()) && !state.value("threadId").toString().isEmpty() &&
            (owner.isEmpty() || owner == state.value("threadId").toString())) list.append(request);
    }
    return list;
}
}

RequestPanel::RequestPanel(ISessionModule& sessions) : sessions_(sessions) {
    setObjectName("requestPanel");
    setAttribute(Qt::WA_StyledBackground);
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 7, 12, 7);
    layout->setSpacing(4);
    auto* row = new QHBoxLayout;
    title_ = label("requestTitle");
    title_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    row->addWidget(title_, 1);
    decline_ = button("declineButton", QStringLiteral("拒绝"));
    approve_ = button("approveButton", QStringLiteral("允许本次"), true);
    options_ = button("approvalOptions", QStringLiteral("更多决定"));
    row->addWidget(options_);
    row->addWidget(decline_);
    row->addWidget(approve_);
    layout->addLayout(row);
    details_ = new QTextBrowser;
    details_->setOpenLinks(false);
    details_->setObjectName("requestDetails");
    details_->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    details_->setMinimumSize(60, 38);
    details_->setMaximumHeight(96);
    layout->addWidget(details_);
    const auto target = [this]() -> QJsonObject {
        const auto now = sessions_.Snapshot();
        const auto list = pending(now);
        if (shown_.isEmpty() || list.isEmpty() || list.first().toObject() != shown_ ||
            now.value("projectId") != project_ || now.value("threadId") != thread_ ||
            !now.value("ready").toBool()) return {};
        return {{"project",project_},{"thread",thread_},{"request",shown_}};
    };
    press_.bind(decline_,target,[this](const QJsonObject&) { decide(false); });
    press_.bind(approve_,target,[this](const QJsonObject&) { decide(true); });
    hide();
}

void RequestPanel::recheck() {
    press_.check();
    if ((questions_ && questions_->isVisible()) || (options_->menu() && options_->menu()->isVisible()))
        display(sessions_.Snapshot());
}

void RequestPanel::display(const QJsonObject& state) {
    const auto list = pending(state);
    const auto request = list.isEmpty() ? QJsonObject{} : list.first().toObject();
    if (shown_ == request && project_ == state.value("projectId").toString()
        && thread_ == state.value("threadId").toString()) return;
    press_.cancel();
    if (questions_ && questions_->isVisible()) questions_->reject();
    if (auto* menu = options_->menu()) {
        options_->setMenu(nullptr);
        menu->close();
        menu->deleteLater();
    }
    options_->hide();
    shown_ = request;
    project_ = state.value("projectId").toString();
    thread_ = state.value("threadId").toString();
    setVisible(!request.isEmpty());
    if (request.isEmpty()) return;

    const auto method = request.value("method").toString();
    const auto params = request.value("params").toObject();
    const auto kind = params.value("kind").toString();
    const bool bound = !thread_.isEmpty() && params.value("threadId") == thread_;
    const auto changes = method == files && bound && !params.value("turnId").toString().isEmpty() &&
        !params.value("itemId").toString().isEmpty() ? fileDetails(request.value("changes").toArray()) : QString{};
    const bool supported = bound && (method == command || (method == files && !changes.isEmpty()) || method == permissions ||
        (method == input && !params.value("questions").toArray().isEmpty()) ||
        (method == elicitation && serviceForm(params)));
    auto title = method == command && kind == "writeStdin" ? QStringLiteral("向运行中的终端写入输入") :
                 method == command && kind == "humanCommand" ? QStringLiteral("需要本人确认命令") :
                 method == command ? QStringLiteral("执行命令") :
                 method == files ? QStringLiteral("修改文件") :
                 method == permissions ? QStringLiteral("本轮权限") :
                 method == input ? QStringLiteral("需要你的回答") :
                 method == elicitation ? QStringLiteral("外部服务请求") : QStringLiteral("不支持的请求");
    if (list.size() > 1) title += QStringLiteral(" · 共 %1 项").arg(list.size());
    if (request.value("isBlocking") == false) title = QStringLiteral("可选回答 · 不阻塞执行");
    title_->setText(title);
    title_->setToolTip(title);
    const auto decisions = choicesFor(method,params);
    const bool approval = method == command || method == files;
    const bool canAccept = !approval || decisions.contains("accept");
    const bool canDecline = !approval || decisions.contains("decline");
    if (supported && (approval || method == permissions)) configureOptions(decisions);
    else if (method == files && decisions.contains("decline") && decisions.contains("cancel"))
        configureOptions({"decline","cancel"});
    approve_->setVisible(supported && canAccept);
    approve_->setText(method == input || method == elicitation ? QStringLiteral("回答…") : method == permissions ? QStringLiteral("允许本轮")
                      : QStringLiteral("允许本次"));
    decline_->setText(canDecline ? QStringLiteral("拒绝") : decisions.contains("cancel") ?
                      QStringLiteral("拒绝并停止") : QStringLiteral("报告不支持"));
    decline_->setToolTip(approval && canDecline ? QStringLiteral("拒绝此次操作，让 Codex 继续本轮") : QString{});
    QStringList lines;
    if (method == elicitation) lines << QStringLiteral("服务：%1").arg(params.value("serverName").toString());
    if (method == files && bound && !supported)
        lines << QStringLiteral("尚未收到与本次申请匹配的完整文件路径和差异，暂不能授权。可等待更新或拒绝。");
    for (const auto* key : {"command", "cwd", "grantRoot", "reason", "message"}) {
        const auto text = params.value(key).toString();
        if (!text.isEmpty()) lines << text;
    }
    for (const auto* key : {"permissions", "additionalPermissions", "networkApprovalContext"}) {
        const auto data = params.value(key).toObject();
        if (!data.isEmpty()) lines << QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Indented)).trimmed();
    }
    if (method == input)
        for (const auto& q : params.value("questions").toArray()) lines << q.toObject().value("question").toString();
    if (!bound) lines << QStringLiteral("请求未绑定当前会话，无法授权。");
    else if (!supported && method != files) lines << QStringLiteral("此请求无法在当前客户端中安全处理，可拒绝并告知 Codex。");
    if (!changes.isEmpty()) lines << changes;
    if (lines.isEmpty()) lines << QStringLiteral("请核对会话中的操作，再决定是否允许。");
    details_->setMaximumHeight(method == files && supported ? 152 : 96);
    details_->setPlainText(lines.join('\n'));
}

void RequestPanel::configureOptions(const QJsonArray& decisions) {
    const auto method = shown_.value("method").toString();
    const auto params = shown_.value("params").toObject();
    auto* menu = new QMenu(options_);
    auto add = [this,menu,request=shown_](const char* id,const QString& title,const QJsonObject& result,
                                         const QString& warning) {
        auto* action = menu->addAction(title);
        action->setObjectName(id);
        connect(action,&QAction::triggered,this,[this,request,title,result,warning] {
            if (shown_ != request || (questions_ && questions_->isVisible())) return;
            if (warning.isEmpty()) { reply(result); return; }
            auto* box = new QMessageBox(QMessageBox::Warning,title,{},QMessageBox::Yes | QMessageBox::Cancel,this);
            questions_ = box;
            box->setAttribute(Qt::WA_DeleteOnClose);
            box->setObjectName("confirmSessionApproval");
            box->setTextFormat(Qt::PlainText);
            box->setText(warning);
            box->setDetailedText(details_->toPlainText());
            box->button(QMessageBox::Yes)->setText(QStringLiteral("确认"));
            box->button(QMessageBox::Cancel)->setText(QStringLiteral("取消"));
            box->setDefaultButton(QMessageBox::Cancel);
            connect(box,&QDialog::finished,this,[this,request,result,box](int code) {
                if (code == QMessageBox::Yes && questions_ == box && shown_ == request) reply(result);
            });
            box->open();
        });
    };
    if (method == permissions) {
        add("approveSessionAction",QStringLiteral("在本会话中授予请求的权限"),
            {{"permissions",params.value("permissions")},{"scope","session"}},
            QStringLiteral("将允许本会话后续回合使用以下权限，是否继续？\n%1").arg(
                QString::fromUtf8(QJsonDocument(params.value("permissions").toObject()).toJson())));
    } else {
        const bool human = method == command && params.value("kind") == "humanCommand";
        if (!human && decisions.contains("acceptForSession"))
            add("approveSessionAction",QStringLiteral("本会话内允许同类操作"),{{"decision","acceptForSession"}},
                method == files ? QStringLiteral("本会话内可继续修改相同文件，不再逐次询问。确认允许？") :
                QStringLiteral("本会话内匹配这项审批的后续命令将不再逐次询问。确认允许？"));
        if (decisions.contains("decline") && decisions.contains("cancel"))
            add("cancelTurnAction",QStringLiteral("拒绝并停止本轮"),{{"decision","cancel"}},{});
        if (method == command && !human) for (const auto& offered : decisions) {
            const auto decision = offered.toObject();
            if (decision.size() != 1) continue;
            const auto prefix = decision.value("acceptWithExecpolicyAmendment").toObject()
                .value("execpolicy_amendment").toArray();
            const auto network = decision.value("applyNetworkPolicyAmendment").toObject()
                .value("network_policy_amendment").toObject();
            const auto host = network.value("host").toString();
            const auto action = network.value("action").toString();
            if (!prefix.isEmpty()) {
                add("policyDecisionAction",QStringLiteral("保存命令前缀规则并允许"),{{"decision",offered}},
                    QStringLiteral("保存长期规则，今后匹配以下前缀的命令可免审批运行。确认允许？\n%1")
                        .arg(QString::fromUtf8(QJsonDocument(prefix).toJson(QJsonDocument::Compact))));
            } else if (!host.isEmpty() && (action == "allow" || action == "deny")) {
                const auto title = action == "allow" ? QStringLiteral("长期允许访问") : QStringLiteral("长期拒绝访问");
                add("policyDecisionAction",title + QStringLiteral(" · ") + host,{{"decision",offered}},
                    QStringLiteral("保存网络规则，%1 %2。此规则在会话结束后仍然有效。").arg(title,host));
            }
        }
    }
    if (menu->isEmpty()) { delete menu; return; }
    options_->setMenu(menu);
    options_->show();
}

void RequestPanel::reply(const QJsonObject& result, const QString& error) {
    const auto current = sessions_.Snapshot();
    const auto list = pending(current);
    if (shown_.isEmpty() || current.value("projectId") != project_ || current.value("threadId") != thread_ ||
        list.isEmpty() || list.first().toObject() != shown_) {
        display(current);
        return;
    }
    sessions_.Respond(shown_.value("id"), result, error);
    display(sessions_.Snapshot());
}

void RequestPanel::decide(bool accept) {
    const auto method = shown_.value("method").toString();
    const auto params = shown_.value("params").toObject();
    if (accept && (approve_->isHidden() || thread_.isEmpty() || params.value("threadId") != thread_)) return;
    if (method == command || method == files) {
        const auto choices = choicesFor(method,params);
        const auto decision = accept ? "accept" :
            !choices.contains("decline") ? "cancel" : "decline";
        if (!choices.contains(decision)) {
            reply({}, QStringLiteral("请求不支持本次决策。"));
            return;
        }
        reply({{"decision", decision}});
    } else if (method == permissions) {
        reply({{"permissions", accept ? params.value("permissions").toObject() : QJsonObject{}}, {"scope", "turn"}});
    } else if (method == input) {
        if (accept) ask();
        else reply({{"answers", QJsonObject{}}});
    } else if (method == elicitation) {
        if (accept) askService();
        else reply({{"action","decline"}, {"content",QJsonValue::Null}, {"_meta",QJsonValue::Null}});
    } else reply({}, QStringLiteral("当前客户端不支持此请求。"));
}

void RequestPanel::ask() {
    if (questions_ && questions_->isVisible()) return;
    auto* dialog = new QDialog(this);
    questions_ = dialog;
    dialog->setObjectName("userInputDialog");
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(QStringLiteral("回答 Codex"));
    auto* layout = new QVBoxLayout(dialog);
    auto* scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    auto* fields = new QWidget;
    auto* form = new QVBoxLayout(fields);
    QHash<QString, QComboBox*> editors;
    for (const auto& value : shown_.value("params").toObject().value("questions").toArray()) {
        const auto question = value.toObject();
        const auto id = question.value("id").toString();
        if (id.isEmpty() || editors.contains(id)) {
            delete dialog;
            reply({}, QStringLiteral("请求缺少可区分的问题标识。"));
            return;
        }
        auto* caption = label("question", question.value("question").toString());
        caption->setWordWrap(true);
        form->addWidget(caption);
        auto* editor = choices("questionAnswer", question.value("header").toString());
        const auto options = question.value("options").toArray();
        const bool secret = question.value("isSecret").toBool();
        editor->setEditable(secret || options.isEmpty() || question.value("isOther").toBool());
        if (!secret) for (const auto& entry : options) {
            const auto option = entry.toObject();
            editor->addItem(option.value("label").toString());
            editor->setItemData(editor->count() - 1, option.value("description").toString().toHtmlEscaped(), Qt::ToolTipRole);
        }
        editor->setCurrentIndex(-1);
        if (editor->lineEdit()) {
            if (secret) editor->lineEdit()->setEchoMode(QLineEdit::Password);
            new InputComposition(editor->lineEdit());
        }
        form->addWidget(editor);
        editors.insert(id, editor);
    }
    form->addStretch();
    scroll->setWidget(fields);
    layout->addWidget(scroll);
    auto* error = label("errorLabel");
    layout->addWidget(error);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Ok)->setText(QStringLiteral("提交回答"));
    buttons->button(QDialogButtonBox::Ok)->setObjectName("submitAnswers");
    buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    connect(buttons, &QDialogButtonBox::accepted, dialog, [this,dialog,editors,error,request=shown_] {
        if (dialog != questions_ || !dialog->isVisible() || request != shown_) { dialog->reject(); return; }
        QJsonObject answers;
        for (auto it = editors.cbegin(); it != editors.cend(); ++it) {
            const auto text = it.value()->currentText();
            if (text.trimmed().isEmpty()) {
                error->setText(QStringLiteral("请逐项回答。"));
                it.value()->setFocus();
                return;
            }
            answers.insert(it.key(), QJsonObject{{"answers", QJsonArray{text}}});
        }
        dialog->accept();
        reply({{"answers", answers}});
    });
    dialog->resize(470, 335);
    dialog->open();
}

void RequestPanel::askService() {
    if (questions_ && questions_->isVisible()) return;
    const auto params = shown_.value("params").toObject();
    const auto schema = params.value("requestedSchema").toObject();
    const auto required = schema.value("required").toArray();
    const auto properties = schema.value("properties").toObject();
    auto* dialog = new QDialog(this);
    questions_ = dialog;
    dialog->setObjectName("elicitationDialog");
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(QStringLiteral("回答外部服务"));
    auto* layout = new QVBoxLayout(dialog);
    auto* scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    auto* fields = new QWidget;
    auto* form = new QVBoxLayout(fields);
    auto* introduction = label("serviceQuestion",QStringLiteral("提交给 %1 · 请勿填写密码、密钥等敏感信息。\n%2")
        .arg(params.value("serverName").toString(),params.value("message").toString()));
    introduction->setWordWrap(true);
    form->addWidget(introduction);
    QMap<QString,QWidget*> controls;
    for (auto it=properties.begin(); it!=properties.end(); ++it) {
        const auto property = it.value().toObject();
        const auto type = property.value("type").toString();
        auto title = property.value("title").toString(it.key());
        if (required.contains(it.key())) title += QStringLiteral("（必填）");
        const auto description = property.value("description").toString();
        if (!description.isEmpty()) title += "\n" + description;
        auto* caption = label("serviceFieldTitle",title);
        caption->setWordWrap(true);
        form->addWidget(caption);
        QWidget* control;
        if (type == "boolean" || property.contains("enum") || property.contains("oneOf")) {
            auto* selector = choices("elicitationField",title);
            selector->addItem(QStringLiteral("请选择"));
            if (type == "boolean") {
                selector->addItem(QStringLiteral("是"),true);
                selector->addItem(QStringLiteral("否"),false);
            } else {
                const auto values = property.value("enum").toArray();
                const auto names = property.value("enumNames").toArray();
                for (qsizetype i=0; i<values.size(); ++i)
                    selector->addItem(names.at(i).toString(values.at(i).toString()),values.at(i).toVariant());
                for (const auto& item : property.value("oneOf").toArray()) {
                    const auto value = item.toObject().value("const");
                    selector->addItem(item.toObject().value("title").toString(value.toString()),value.toVariant());
                }
            }
            control = selector;
        } else {
            auto* edit = field("elicitationField", type == "integer" ? QStringLiteral("整数") :
                type == "number" ? QStringLiteral("数值") : QString{});
            new InputComposition(edit);
            control = edit;
        }
        control->setProperty("fieldName",it.key());
        controls.insert(it.key(),control);
        form->addWidget(control);
    }
    form->addStretch();
    scroll->setWidget(fields);
    layout->addWidget(scroll);
    auto* error = label("errorLabel");
    layout->addWidget(error);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    auto* submit = buttons->button(QDialogButtonBox::Ok);
    submit->setObjectName("submitElicitationButton");
    submit->setText(QStringLiteral("提交给外部服务"));
    submit->setAutoDefault(false);
    buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
    buttons->button(QDialogButtonBox::Cancel)->setDefault(true);
    layout->addWidget(buttons);
    connect(buttons,&QDialogButtonBox::rejected,dialog,&QDialog::reject);
    connect(buttons,&QDialogButtonBox::accepted,dialog,[this,dialog,controls,error,request=shown_,required,properties] {
        if (dialog != questions_ || !dialog->isVisible() || request != shown_) { dialog->reject(); return; }
        QJsonObject content;
        for (auto it=controls.cbegin(); it!=controls.cend(); ++it) {
            const auto property = properties.value(it.key()).toObject();
            const auto type = property.value("type").toString();
            QJsonValue value(QJsonValue::Undefined);
            if (const auto* selector = qobject_cast<QComboBox*>(it.value())) {
                if (selector->currentIndex() > 0) value = QJsonValue::fromVariant(selector->currentData());
            } else {
                const auto text = static_cast<QLineEdit*>(it.value())->text();
                if (text.isEmpty() && !required.contains(it.key())) continue;
                if (type == "string") {
                    const auto length = text.toUcs4().size();
                    if (!text.isEmpty() && length >= property.value("minLength").toInt() &&
                        length <= property.value("maxLength").toInt(32767)) value = text;
                } else {
                    bool ok = false;
                    const double number = text.toDouble(&ok);
                    if (ok && std::isfinite(number) && (type != "integer" ||
                        (std::floor(number) == number && std::abs(number) <= 9007199254740991.0)) &&
                        number >= property.value("minimum").toDouble(number) &&
                        number <= property.value("maximum").toDouble(number)) value = number;
                }
            }
            if (value.isUndefined() && !required.contains(it.key()) && qobject_cast<QComboBox*>(it.value())) continue;
            if (value.isUndefined() || value.isNull()) {
                error->setText(QStringLiteral("请填写必填项并核对格式与取值范围。"));
                it.value()->setFocus();
                return;
            }
            content.insert(it.key(),value);
        }
        dialog->accept();
        reply({{"action","accept"},{"content",content},{"_meta",QJsonValue::Null}});
    });
    dialog->resize(480,350);
    dialog->open();
}
