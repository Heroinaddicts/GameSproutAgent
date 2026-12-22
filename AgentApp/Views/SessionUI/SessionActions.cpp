#include "Workspace.h"
#include "ISessionModule.h"
#include "InputComposition.h"
#include "Widgets.h"

#include <QDialog>
#include <QCheckBox>
#include <QPlainTextEdit>
#include <QTextDocument>
#include <QTimer>
#include <QVBoxLayout>

using namespace UiParts;

QDialog* Workspace::sessionDialog(const char* name, const QString& title) {
    auto* dialog = new QDialog(this);
    dialog->setObjectName(name);
    dialog->setProperty("projectId",projectId_);
    dialog->setProperty("threadId",threadId_);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(title);
    sessionDialog_ = dialog;
    return dialog;
}

bool Workspace::dialogCurrent(const QDialog* dialog,const QJsonObject& state) const {
    return dialog && sessionDialog_ == dialog && dialog->isVisible() && sessionSubscription_ &&
        !projectPending_ && current(state) && state.value("ready").toBool() && !state.value("rootUnavailable").toBool() &&
        dialog->property("projectId").toString() == projectId_ && dialog->property("threadId").toString() == threadId_;
}

void Workspace::reviewRecoveryIssue() {
    const auto state = sessions_.Snapshot();
    const auto issue = state.value("recoveryIssue").toObject();
    const auto token = issue.value("token").toString();
    if (!current(state) || issue.isEmpty() || threadId_.isEmpty() || sessionDialog_ || projectPending_) return;
    auto* dialog = sessionDialog("recoveryIssueDialog",QStringLiteral("人工核对输入记录"));
    dialog->setProperty("issueToken",token);
    auto* layout = new QVBoxLayout(dialog);
    layout->setSpacing(12);
    auto* info = label("recoveryIssueInfo", (issue.value("kind") == "scope" ?
        QStringLiteral("恢复记录与当前会话归属不符，不能查看或取回其内容。") :
        QStringLiteral("恢复记录损坏，无法判断消息是否已送达。")) +
        QStringLiteral("请先检查本会话的历史和待发队列，避免重复发送。隔离将保留异常记录，不会发送消息。"));
    info->setWordWrap(true);
    layout->addWidget(info);
    auto* history = new QCheckBox(QStringLiteral("我已核对会话历史"));
    auto* queue = new QCheckBox(QStringLiteral("我已核对待发队列"));
    history->setObjectName("recoveryHistoryChecked");
    queue->setObjectName("recoveryQueueChecked");
    layout->addWidget(history);
    layout->addWidget(queue);
    auto* note = label("recoveryIssueStatus");
    note->setWordWrap(true);
    layout->addWidget(note);
    auto* actions = new QHBoxLayout;
    auto* close = button("cancelRecoveryIsolation",QStringLiteral("返回核对"));
    auto* isolate = button("isolateRecovery",QStringLiteral("隔离异常记录"));
    actions->addStretch();
    actions->addWidget(close);
    actions->addWidget(isolate);
    layout->addLayout(actions);
    const auto update = [this,dialog,issue,token,history,queue,note,isolate] {
        if (!dialog->isVisible() || dialog->property("submitted").toBool()) return;
        const auto now = sessions_.Snapshot();
        const bool allowed = dialogCurrent(dialog,now) && !token.isEmpty() && now.value("recoveryIssue") == issue &&
                             issue.value("canIsolate").toBool();
        isolate->setEnabled(allowed && history->isChecked() && queue->isChecked());
        note->setText(allowed ? QString{} : QStringLiteral("当前暂不能隔离，请核对连接、会话及队列状态后再打开。"));
    };
    connect(history,&QCheckBox::toggled,dialog,update);
    connect(queue,&QCheckBox::toggled,dialog,update);
    connect(refresh_,&QTimer::timeout,dialog,update);
    connect(close,&QPushButton::clicked,dialog,&QDialog::reject);
    connect(isolate,&QPushButton::clicked,dialog,[this,dialog,update,isolate,history,queue,token,note] {
        update();
        if (!isolate->isEnabled()) return;
        dialog->setProperty("submitted",true);
        for (auto* item : {history,queue}) item->setEnabled(false);
        isolate->setEnabled(false);
        note->setText(QStringLiteral("正在核对并隔离…"));
        sessions_.NativeAction("isolateRecovery",{{"threadId",threadId_},{"token",token},
            {"historyChecked",true},{"queueChecked",true}},
            [self=QPointer<Workspace>(this),guard=QPointer<QDialog>(dialog),note](QJsonObject,QString error) {
                if (!self || !guard || !self->dialogCurrent(guard,self->sessions_.Snapshot())) return;
                if (error.isEmpty()) guard->accept();
                else note->setText(error);
            });
    });
    dialog->resize(430,245);
    dialog->open();
    update();
}

void Workspace::editQueued() {
    const auto state = sessions_.Snapshot();
    const int pos = queue_->currentIndex();
    if (!current(state) || pos < 0 || pos >= queued_.size() || !state.value("queueReady").toBool() ||
        state.value("queued").toArray() != queued_ || sessionDialog_ || projectPending_) return;
    const auto entry = queued_.at(pos).toObject();
    const auto id = entry.value("id").toString();
    if (id.isEmpty() || queue_->currentData().toString() != id) return;

    auto* dialog = sessionDialog("queuedMessageDialog",QStringLiteral("管理待发消息"));
    auto* layout = new QVBoxLayout(dialog);
    layout->setContentsMargins(18,16,18,16);
    layout->setSpacing(10);
    auto* position = new QHBoxLayout;
    position->addWidget(label("sectionTitle",QStringLiteral("第 %1 条 · 共 %2 条").arg(pos+1).arg(queued_.size())),1);
    auto* up = button("moveQueuedUp",QStringLiteral("上移"));
    auto* down = button("moveQueuedDown",QStringLiteral("下移"));
    position->addWidget(up);
    position->addWidget(down);
    layout->addLayout(position);
    auto* editor = new QPlainTextEdit;
    editor->setObjectName("queuedEditor");
    editor->setAccessibleName(QStringLiteral("待发正文"));
    editor->setTabChangesFocus(true);
    editor->setPlainText(entry.value("text").toString());
    editor->setReadOnly(!entry.value("canEdit").toBool());
    new InputComposition(editor);
    layout->addWidget(editor,1);
    QStringList skills;
    for (const auto& item : entry.value("skills").toArray()) skills << "$" + item.toObject().value("name").toString();
    if (!skills.isEmpty()) {
        auto* keep = label("queuedEditorSkills",QStringLiteral("保留技能 · ") + skills.join("  "));
        keep->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
        keep->setToolTip(keep->text().toHtmlEscaped());
        layout->addWidget(keep);
    }
    auto* status = label("queuedEditStatus",editor->isReadOnly() ? QStringLiteral("这条消息不能安全编辑，仅可调整顺序。") :
        QStringLiteral("编辑时不能移动。待发消息仍可能由 Codex 自动开始。"));
    status->setWordWrap(true);
    layout->addWidget(status);
    auto* buttons = new QHBoxLayout;
    auto* close = button("cancelQueuedEdit",QStringLiteral("关闭"));
    auto* save = button("saveQueuedEdit",QStringLiteral("保存正文"),true);
    buttons->addStretch();
    buttons->addWidget(close);
    buttons->addWidget(save);
    layout->addLayout(buttons);
    connect(close,&QPushButton::clicked,dialog,&QDialog::reject);
    const auto update = [editor,save,up,down,original=editor->toPlainText(),pos,
                         count=queued_.size(),reorder=state.value("canReorderQueued").toBool()] {
        const auto text = editor->toPlainText();
        save->setEnabled(!editor->isReadOnly() && text != original && !text.trimmed().isEmpty());
        up->setEnabled(reorder && text == original && pos > 0);
        down->setEnabled(reorder && text == original && pos+1 < count);
    };
    connect(editor,&QPlainTextEdit::textChanged,dialog,update);
    update();
    const auto stale = [status,editor,save,up,down] {
        status->setText(QStringLiteral("队列已变化。请复制需要保留的内容，关闭后重新选择。"));
        editor->setReadOnly(true);
        save->setEnabled(false);
        up->setEnabled(false);
        down->setEnabled(false);
    };
    // Compare the full ordered snapshot, including native entry fingerprints
    // for attachments and other information the editor cannot display.
    connect(refresh_,&QTimer::timeout,dialog,[this,dialog,expected=queued_,stale] {
        if (dialog->isVisible() && !dialog->property("submitted").toBool() && queued_ != expected &&
            sessions_.Snapshot().value("queueReady").toBool()) stale();
    });
    const auto send = [this,dialog,editor,save,up,down,status,expected=queued_,pos,id,stale,
                       target=queueTarget(false)](int delta) {
        const auto now = sessions_.Snapshot();
        if (!dialogCurrent(dialog,now)) return;
        if (target.isEmpty() || queueTarget(false) != target || now.value("queued").toArray() != expected ||
            queue_->currentData().toString() != id ||
            (delta ? !now.value("canReorderQueued").toBool() : !expected.at(pos).toObject().value("canEdit").toBool())) {
            stale();
            return;
        }
        QJsonObject params{{"threadId",threadId_},{"queueFingerprint",target["queueFingerprint"]}};
        if (!delta) {
            if (!save->isEnabled()) return;
            params.insert("queuedSubmissionId",id);
            params.insert("text",editor->toPlainText());
        } else {
            if (!(delta < 0 ? up : down)->isEnabled()) return;
            QJsonArray ids;
            for (const auto& value : expected) ids.append(value.toObject().value("id"));
            ids.insert(pos+delta,ids.takeAt(pos));
            params.insert("queuedSubmissionIds",ids);
        }
        dialog->setProperty("submitted",true);
        save->setEnabled(false);
        up->setEnabled(false);
        down->setEnabled(false);
        editor->setReadOnly(true);
        status->setText(QStringLiteral("正在更新原生队列…"));
        sessions_.NativeAction(delta ? "thread/queue/reorder" : "thread/queue/update",params,
            [self=QPointer<Workspace>(this),guard=QPointer<QDialog>(dialog),status](QJsonObject,QString error) {
                if (!self || !guard || !self->dialogCurrent(guard,self->sessions_.Snapshot())) return;
                if (error.isEmpty()) guard->accept();
                else status->setText(error);
            });
    };
    const auto selection = [this,editor] {
        auto entry = queueTarget(false);
        if (!entry.isEmpty()) entry.insert("editRevision",editor->document()->revision());
        return entry;
    };
    queuePress_.bind(save,selection,[send](const QJsonObject&) { send(0); });
    queuePress_.bind(up,selection,[send](const QJsonObject&) { send(-1); });
    queuePress_.bind(down,selection,[send](const QJsonObject&) { send(1); });
    connect(dialog,&QDialog::finished,this,[this] { queuePress_.cancel(); });
    dialog->resize(488,340);
    dialog->open();
}
