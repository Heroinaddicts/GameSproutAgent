#include "Workspace.h"
#include "ISessionModule.h"
#include "InputComposition.h"
#include "Widgets.h"

#include <QDialog>
#include <QPlainTextEdit>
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
    const auto send = [this,dialog,editor,save,up,down,status,expected=queued_,pos,id,stale](int delta) {
        const auto now = sessions_.Snapshot();
        if (!dialogCurrent(dialog,now)) return;
        if (!now.value("queueReady").toBool() || now.value("queued").toArray() != expected ||
            queue_->currentData().toString() != id ||
            (delta ? !now.value("canReorderQueued").toBool() : !expected.at(pos).toObject().value("canEdit").toBool())) {
            stale();
            return;
        }
        QJsonObject params{{"threadId",threadId_}};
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
    connect(save,&QPushButton::clicked,dialog,[send] { send(0); });
    connect(up,&QPushButton::clicked,dialog,[send] { send(-1); });
    connect(down,&QPushButton::clicked,dialog,[send] { send(1); });
    dialog->resize(488,340);
    dialog->open();
}
