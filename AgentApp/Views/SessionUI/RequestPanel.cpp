#include "RequestPanel.h"
#include "ISessionModule.h"
#include "Widgets.h"
#include "InputComposition.h"

#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLineEdit>
#include <QScrollArea>
#include <QTextBrowser>
#include <QVBoxLayout>

using namespace UiParts;

namespace {
constexpr auto command = "item/commandExecution/requestApproval";
constexpr auto files = "item/fileChange/requestApproval";
constexpr auto permissions = "item/permissions/requestApproval";
constexpr auto input = "item/tool/requestUserInput";
constexpr auto elicitation = "mcpServer/elicitation/request";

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
    connect(decline_, &QPushButton::clicked, this, [this] { decide(false); });
    connect(approve_, &QPushButton::clicked, this, [this] { decide(true); });
    hide();
}

void RequestPanel::display(const QJsonObject& state) {
    const auto list = pending(state);
    const auto request = list.isEmpty() ? QJsonObject{} : list.first().toObject();
    if (shown_ == request && project_ == state.value("projectId").toString()
        && thread_ == state.value("threadId").toString()) return;
    if (questions_ && questions_->isVisible()) questions_->reject();
    shown_ = request;
    project_ = state.value("projectId").toString();
    thread_ = state.value("threadId").toString();
    setVisible(!request.isEmpty());
    if (request.isEmpty()) return;

    const auto method = request.value("method").toString();
    const auto params = request.value("params").toObject();
    const bool bound = !thread_.isEmpty() && params.value("threadId") == thread_;
    const bool supported = bound && (method == command || method == files || method == permissions || method == input);
    auto title = method == command ? QStringLiteral("执行命令") :
                 method == files ? QStringLiteral("修改文件") :
                 method == permissions ? QStringLiteral("本轮权限") :
                 method == input ? QStringLiteral("需要你的回答") :
                 method == elicitation ? QStringLiteral("外部服务请求") : QStringLiteral("不支持的请求");
    if (list.size() > 1) title += QStringLiteral(" · 共 %1 项").arg(list.size());
    title_->setText(title);
    title_->setToolTip(title);
    const auto decisions = params.value("availableDecisions");
    const bool canAccept = method != command || !decisions.isArray() || decisions.toArray().contains("accept");
    const bool canDecline = method != command || !decisions.isArray() || decisions.toArray().contains("decline");
    approve_->setVisible(supported && canAccept);
    approve_->setText(method == input ? QStringLiteral("回答…") : method == permissions ? QStringLiteral("允许本轮")
                      : QStringLiteral("允许本次"));
    decline_->setText(canDecline ? QStringLiteral("拒绝") : QStringLiteral("取消"));
    QStringList lines;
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
    else if (!supported) lines << QStringLiteral("此请求无法在当前客户端中安全处理，可拒绝并告知 Codex。");
    if (lines.isEmpty()) lines << QStringLiteral("请核对会话中的操作，再决定是否允许。");
    details_->setPlainText(lines.join('\n'));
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
        const auto choices = params.value("availableDecisions");
        const auto decision = accept ? "accept" :
            choices.isArray() && !choices.toArray().contains("decline") ? "cancel" : "decline";
        if (choices.isArray() && !choices.toArray().contains(decision)) {
            reply({}, QStringLiteral("请求不支持本次决策。"));
            return;
        }
        reply({{"decision", decision}});
    } else if (method == permissions) {
        // Return only the requested profile and never grant a session-wide exception.
        reply({{"permissions", accept ? params.value("permissions").toObject() : QJsonObject{}}, {"scope", "turn"}});
    } else if (method == input) {
        if (accept) ask();
        else reply({{"answers", QJsonObject{}}});
    } else if (method == elicitation) {
        reply({{"action","decline"}, {"content",QJsonValue::Null}, {"_meta",QJsonValue::Null}});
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
        if (request != shown_) { dialog->reject(); return; }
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
