#include "ProjectRequirementsDialog.h"
#include "IProjectRequirements.h"
#include "ISessionModule.h"
#include "../../Modules/Shared/PlatformCapabilities.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QLabel>
#include <QListWidget>
#include <QPlainTextEdit>
#include <QPointer>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QResizeEvent>
#include <QScreen>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSplitter>
#include <QTabWidget>
#include <QTextBrowser>
#include <QTimer>
#include <QVBoxLayout>
#include <utility>

namespace {
constexpr int pageSize = 20;

QLabel* makeLabel(const char* name, const QString& text = {}) {
    auto* value = new QLabel;
    value->setObjectName(name);
    value->setTextFormat(Qt::PlainText);
    value->setWordWrap(true);
    value->setText(text);
    return value;
}

QPushButton* button(const char* name, const QString& text) {
    auto* value = new QPushButton(text);
    value->setObjectName(name);
    value->setAutoDefault(false);
    return value;
}

void message(QLabel* target, const QString& text, bool error = false) {
    target->setStyleSheet(error ? "color:#9a372b" : "color:#35604a");
    target->setText(text);
    target->setVisible(!text.isEmpty());
}

QString statusText(const QJsonObject& item) {
    const auto status = item["status"].toString();
    if (status == "active") return QStringLiteral("进行中");
    if (status == "blocked") return QStringLiteral("受阻");
    if (status == "verifying") return item["needsConfirmation"].toBool() ? QStringLiteral("目标待验 · 待确认") : QStringLiteral("目标待验");
    if (status == "completed") return QStringLiteral("目标验收通过");
    return QStringLiteral("状态未确认");
}

QString rowText(const QJsonObject& item) {
    return statusText(item) + QStringLiteral("  ·  ") + item["title"].toString().simplified();
}

QStringList lines(const QJsonValue& value) {
    QStringList result;
    for (const auto& row : value.toArray())
        if (!row.toString().isEmpty()) result << row.toString();
    return result;
}

QString plain(const QString& text) {
    return text.toHtmlEscaped().replace('\n', "<br>");
}

QString section(const QString& title, const QStringList& rows) {
    QString html = "<p style='margin-top:15px;margin-bottom:5px'><b>" + title + "</b></p>";
    if (rows.isEmpty()) return html + QStringLiteral("<span style='color:#61766a'>暂无记录</span>");
    for (const auto& row : rows)
        html += "<p style='margin:3px 0'>" + (rows.size() > 1 ? QStringLiteral("•  ") : QString{}) + plain(row) + "</p>";
    return html;
}

QString describe(const QJsonObject& item, const QString& sessionName) {
    const int revision = item["specRevision"].toInt();
    QString html = "<h3>" + plain(item["title"].toString()) + "</h3><p style='color:#35604a'>" +
        QStringLiteral("历史验收　·　") + statusText(item) + QStringLiteral("　·　") +
        (revision ? QStringLiteral("项目规格第 %1 版").arg(revision) : QStringLiteral("未关联规格版本")) + "</p>";
    const auto reason = item["reason"].toString();
    if (!reason.isEmpty()) html += section(item["status"] == "completed" ? QStringLiteral("结果说明")
                                                                         : QStringLiteral("待办原因"), {reason});
    html += section(QStringLiteral("验收条件"), lines(item["criteria"]));
    html += section(QStringLiteral("执行计划"), lines(item["plan"]));
    QStringList tickets;
    for (const auto& ticket : item["tickets"].toArray())
        if (ticket.toInteger() > 0) tickets << "#" + QString::number(ticket.toInteger());
    html += section(QStringLiteral("工单依赖"), tickets.isEmpty() ? QStringList{} : QStringList{tickets.join("　")});
    const auto evidence = lines(item["evidence"]);
    html += section(QStringLiteral("执行证据"), evidence.isEmpty() ? QStringList{QStringLiteral("暂无执行证据。")} : evidence);
    html += QStringLiteral("<p style='color:#607467;margin-top:18px'>所属会话　") + plain(sessionName) +
            QStringLiteral("<br>需求编号　") + plain(item["id"].toString());
    const auto thread = item["threadId"].toString();
    const auto turn = item["turnId"].toString();
    if (!thread.isEmpty()) html += QStringLiteral("<br>原线程　") + plain(thread);
    if (!turn.isEmpty()) html += QStringLiteral("<br>原回合　") + plain(turn);
    return html + "</p>";
}
} // namespace

ProjectRequirementsDialog::ProjectRequirementsDialog(IProjectRequirements& requirements, ISessionModule* sessions,
                                                     const QString& projectId, const QString& projectName, QWidget* parent)
    : QDialog(parent), requirements_(requirements), recovery_(dynamic_cast<IRequirementResume*>(sessions)), projectId_(projectId) {
    if (sessions) {
        for (const auto& session : sessions->Sessions(projectId_))
            sessionNames_.insert(session.id, session.name);
    }
    setObjectName("projectRequirementsDialog");
    setWindowTitle(QStringLiteral("项目需求 · ") + projectName);
    setStyleSheet("QDialog#projectRequirementsDialog QTabWidget::pane{border:1px solid #d8e1d8;}"
                  "QDialog#projectRequirementsDialog QTabBar::tab{padding:8px 16px;}"
                  "QDialog#projectRequirementsDialog QTabBar::tab:selected{color:#164d37;background:#e0efdf;}"
                  "QListWidget#requirementList::item{padding:8px 6px;}"
                  "QListWidget#requirementList::item:selected{color:#164d37;background:#dcecdc;}"
                  "QPushButton#saveProjectSpec:enabled,QPushButton#resumeRequirement:enabled,"
                  "QPushButton#confirmRequirementCriteria:enabled{color:white;background:#196449;}");
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(18, 14, 18, 14);
    auto* tabs = new QTabWidget;
    tabs->setObjectName("requirementTabs");
    tabs->addTab(TrackingPage(), QStringLiteral("需求跟踪"));
    tabs->addTab(SpecPage(), QStringLiteral("项目规格"));
    auto* capabilities = CapabilityPage();
    tabs->addTab(capabilities, QStringLiteral("平台能力"));
    connect(tabs, &QTabWidget::currentChanged, this, [this, tabs, capabilities] {
        StopProbe();
        ++workspaceGeneration_;
        recheck_->setEnabled(true);
        if (tabs->currentWidget() == capabilities) ShowCapabilities();
        else if (tabs->currentIndex() == 0) LoadPage(offset_);
    });
    connect(this, &QDialog::finished, this, [this] {
        ++workspaceGeneration_;
        pendingConfirmations_.clear();
        refresh_->stop();
        StopProbe();
    });
    layout->addWidget(tabs, 1);
    auto* close = button("closeRequirements", QStringLiteral("关闭"));
    layout->addWidget(close, 0, Qt::AlignRight);
    connect(close, &QPushButton::clicked, this, &QDialog::reject);
    refresh_ = new QTimer(this);
    refresh_->setSingleShot(true);
    connect(refresh_, &QTimer::timeout, this, [this] {
        if (list_->isVisible()) LoadPage(offset_, true);
    });
    const auto available = screen()->availableGeometry().size();
    resize(qMin(960, available.width() - 48), qMin(680, available.height() - 80));
    LoadPage(0);
    LoadSpec();
}

ProjectRequirementsDialog::~ProjectRequirementsDialog() {
    StopProbe();
}

QWidget* ProjectRequirementsDialog::TrackingPage() {
    auto* page = new QWidget;
    auto* layout = new QVBoxLayout(page);
    auto* top = new QHBoxLayout;
    pageLabel_ = makeLabel("requirementPage");
    previous_ = button("previousRequirements", QStringLiteral("上一页"));
    next_ = button("nextRequirements", QStringLiteral("下一页"));
    auto* refresh = button("refreshRequirements", QStringLiteral("刷新"));
    top->addWidget(pageLabel_, 1);
    top->addWidget(previous_);
    top->addWidget(next_);
    top->addWidget(refresh);
    layout->addLayout(top);
    panes_ = new QSplitter;
    list_ = new QListWidget;
    list_->setObjectName("requirementList");
    list_->setAccessibleName(QStringLiteral("本项目的需求"));
    list_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    list_->setTextElideMode(Qt::ElideRight);
    details_ = new QTextBrowser;
    details_->setObjectName("requirementDetails");
    details_->setAccessibleName(QStringLiteral("需求详情"));
    details_->setOpenLinks(false);
    details_->setOpenExternalLinks(false);
    details_->document()->setDocumentMargin(12);
    panes_->addWidget(list_);
    panes_->addWidget(details_);
    panes_->setChildrenCollapsible(false);
    panes_->setSizes({285, 615});
    layout->addWidget(panes_, 1);
    auto* workspaceRow = new QHBoxLayout;
    workspace_ = makeLabel("requirementWorkspaceStatus");
    workspace_->setAccessibleName(QStringLiteral("本次工作区核对"));
    recheck_ = button("recheckRequirementWorkspace", QStringLiteral("重新核对"));
    recheck_->setToolTip(QStringLiteral("重新读取所选需求，核对当前工作区与验收时的构建输入是否一致。"));
    workspaceRow->addWidget(workspace_, 1);
    workspaceRow->addWidget(recheck_);
    layout->addLayout(workspaceRow);
    checks_ = new QListWidget;
    checks_->setObjectName("requirementCriteriaChecks");
    checks_->setAccessibleName(QStringLiteral("逐条核对验收条件"));
    checks_->setWordWrap(true);
    checks_->setTextElideMode(Qt::ElideNone);
    checks_->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    checks_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    checks_->setMaximumHeight(140);
    layout->addWidget(checks_);
    auto* footer = new QHBoxLayout;
    notice_ = makeLabel("requirementNotice");
    resume_ = button("resumeRequirement", QStringLiteral("继续执行"));
    resume_->setEnabled(false);
    confirm_ = button("confirmRequirementCriteria", QStringLiteral("确认验收条件"));
    footer->addWidget(notice_, 1);
    footer->addWidget(resume_);
    footer->addWidget(confirm_);
    layout->addLayout(footer);
    connect(list_, &QListWidget::currentRowChanged, this, [this] { ShowRequirement(); });
    connect(previous_, &QPushButton::clicked, this, [this] { LoadPage(offset_ - pageSize); });
    connect(next_, &QPushButton::clicked, this, [this] { LoadPage(offset_ + pageSize); });
    connect(refresh, &QPushButton::clicked, this, [this] { LoadPage(offset_); });
    connect(recheck_, &QPushButton::clicked, this, [this] { LoadPage(offset_); });
    connect(resume_, &QPushButton::clicked, this, &ProjectRequirementsDialog::Resume);
    connect(checks_, &QListWidget::itemChanged, this, &ProjectRequirementsDialog::UpdateConfirmation);
    connect(confirm_, &QPushButton::clicked, this, &ProjectRequirementsDialog::Confirm);
    return page;
}

void ProjectRequirementsDialog::QueueRefresh() {
    if (list_->isVisible() && !refresh_->isActive()) refresh_->start(250);
}

void ProjectRequirementsDialog::resizeEvent(QResizeEvent* event) {
    QDialog::resizeEvent(event);
    if (!panes_) return;
    const auto orientation = width() < 700 ? Qt::Vertical : Qt::Horizontal;
    if (panes_->orientation() != orientation) {
        panes_->setOrientation(orientation);
        panes_->setSizes(orientation == Qt::Vertical ? QList<int>{130, 340} : QList<int>{285, 615});
    }
}

void ProjectRequirementsDialog::LoadPage(int offset, bool automatic) {
    refresh_->stop();
    const auto previousId = offset == offset_ && list_->currentItem()
        ? list_->currentItem()->data(Qt::UserRole).toString() : QString{};
    const bool keepUnselected = automatic && previousId.isEmpty() && !items_.isEmpty();
    const int scroll = details_->verticalScrollBar()->value();
    const auto prior = previousId.isEmpty() ? QJsonObject{} : items_.at(list_->currentRow()).toObject();
    QJsonObject page;
    QString error;
    offset = qMax(0, offset);
    bool ok = requirements_.RequirementPage(projectId_, offset, pageSize, page, error);
    if (ok && offset > 0 && offset >= page["total"].toInt()) {
        offset = qMax(0, page["total"].toInt() - 1) / pageSize * pageSize;
        ok = requirements_.RequirementPage(projectId_, offset, pageSize, page, error);
    }
    const int total = ok ? page["total"].toInt() : 0;
    offset_ = offset;
    items_ = ok ? page["items"].toArray() : QJsonArray{};
    previous_->setEnabled(offset > 0);
    next_->setEnabled(total - offset > pageSize);
    pageLabel_->setText(!ok ? QStringLiteral("读取失败") : total == 0 ? QStringLiteral("暂无需求")
        : QStringLiteral("第 %1–%2 条，共 %3 条").arg(offset + 1).arg(offset + items_.size()).arg(total));
    QSignalBlocker guard(list_);
    list_->clear();
    int selected = previousId.isEmpty() && !keepUnselected ? 0 : -1;
    for (const auto& entry : std::as_const(items_)) {
        const auto item = entry.toObject();
        const auto id = item["id"].toString();
        const auto title = item["title"].toString();
        if (!previousId.isEmpty() && previousId == id) selected = list_->count();
        auto* row = new QListWidgetItem(rowText(item), list_);
        row->setData(Qt::UserRole, id);
        row->setToolTip("<qt>" + plain(title) + "</qt>");
    }
    if (!items_.isEmpty()) list_->setCurrentRow(selected);
    // Keep the reviewed criteria on unrelated updates. An explicit refresh of
    // the same candidate can reuse the form, but never duplicate a pending check.
    if (selected >= 0 && !prior.isEmpty() && selected < items_.size() &&
        prior == items_.at(selected).toObject()) {
        if (automatic) return;
        if (prior["workspaceRequired"].toBool() && !prior["candidateId"].toString().isEmpty()) {
            if (recheck_->isEnabled()) CheckWorkspace(prior);
            return;
        }
    }
    ShowRequirement();
    if (!ok) {
        details_->setPlainText(QStringLiteral("暂时无法读取项目需求，请刷新重试。"));
        message(notice_, error, true);
    } else if (selected < 0 && !items_.isEmpty()) {
        details_->setPlainText(QStringLiteral("原需求已不在本页，请重新选择。"));
    } else if (!previousId.isEmpty()) details_->verticalScrollBar()->setValue(scroll);
}

void ProjectRequirementsDialog::ShowRequirement(const QJsonObject& confirmed) {
    ++workspaceGeneration_;
    const int row = list_->currentRow();
    const QSignalBlocker guard(checks_);
    checks_->clear();
    checks_->hide();
    checks_->setEnabled(false);
    message(workspace_, {});
    recheck_->hide();
    confirm_->hide();
    confirm_->setEnabled(false);
    resume_->show();
    resume_->setEnabled(false);
    resume_->setToolTip({});
    message(notice_, {});
    if (row < 0 || row >= items_.size()) {
        details_->setPlainText(QStringLiteral("本项目暂无需求记录。\n\n可以先在“项目规格”中整理目标、验收条件和执行计划。"));
        return;
    }
    const auto item = items_.at(row).toObject();
    const auto actor = item["sessionId"].toString();
    details_->setHtml(describe(item, sessionNames_.value(actor, actor)));
    const bool required = item["workspaceRequired"].toBool(true);
    if (item["needsConfirmation"].toBool()) {
        resume_->hide();
        for (const auto& condition : lines(item["specCriteria"])) {
            auto* check = new QListWidgetItem(condition, checks_);
            check->setFlags(check->flags() | Qt::ItemIsUserCheckable);
            check->setCheckState(Qt::Unchecked);
        }
        const bool valid = HasCriteria(item);
        checks_->setEnabled(valid && !required);
        checks_->show();
        confirm_->show();
        if (!valid) message(notice_, QStringLiteral("验收信息不完整，请刷新后再试。"), true);
        else if (!required) message(notice_, QStringLiteral("请核对本次交付的证据，逐条勾选已满足的验收条件。"));
    } else if (item["canResume"].toBool()) {
        resume_->setEnabled(recovery_ != nullptr);
        message(notice_, recovery_ ? QStringLiteral("继续执行会向原会话提交请求，可能调用模型。")
                                   : QStringLiteral("当前宿主未提供任务恢复服务。"), !recovery_);
    } else if (!item["tickets"].toArray().isEmpty() && item["status"] != "completed") {
        message(notice_, QStringLiteral("请在原会话按工单号查看进度。允许继续时，可选择“继续原单”。"));
    } else if (item["number"].toInteger()>0 && item["status"]=="blocked") {
        const auto reason=item["reason"].toString();
        resume_->setToolTip(reason.toHtmlEscaped());
        message(notice_, reason, true);
    }
    if (!required) {
        message(workspace_, QStringLiteral("本次工作区核对 · 不适用，此需求无需核对源码。"));
        return;
    }
    recheck_->show();
    recheck_->setEnabled(true);
    if (!item["workspaceRequired"].isBool() || item["id"].toString().isEmpty() || item["candidateId"].toString().isEmpty()) {
        message(workspace_, QStringLiteral("本次工作区核对 · 无法核实，尚无可核对的验收候选。"), true);
    } else if (confirmed["confirmed"].toBool() && confirmed["candidateId"] == item["candidateId"]) {
        DisplayWorkspace(item, confirmed);
    } else {
        CheckWorkspace(item);
    }
}

void ProjectRequirementsDialog::CheckWorkspace(const QJsonObject& item, const QJsonArray& checkedCriteria) {
    const bool confirm = !checkedCriteria.isEmpty();
    const auto generation = ++workspaceGeneration_;
    const auto id = item["id"].toString();
    const auto candidate = item["candidateId"].toString();
    const bool pending = pendingConfirmations_.contains({id, candidate});
    recheck_->setEnabled(false);
    checks_->setEnabled(false);
    confirm_->setEnabled(false);
    message(workspace_, confirm || pending ? QStringLiteral("本次工作区核对 · 核对中，一致后将提交确认…")
                                : QStringLiteral("本次工作区核对 · 核对中…"));
    if (HasCriteria(item)) message(notice_, {});
    // Re-selecting this candidate waits for the user's existing confirmation.
    if (pending) return;
    if (confirm) pendingConfirmations_.insert({id, candidate});
    requirements_.CheckWorkspace(projectId_, id, candidate, checkedCriteria, confirm,
        [self = QPointer<ProjectRequirementsDialog>(this), generation, id, candidate, confirm](const QJsonObject& result) {
            if (!self) return;
            if (confirm) {
                if (!self->pendingConfirmations_.remove({id, candidate})) return;
                if (result["confirmed"].toBool() && result["workspaceStatus"] == "current" &&
                    result["candidateId"] == candidate) {
                    self->SyncConfirmation(id, result);
                    return;
                }
            } else if (generation != self->workspaceGeneration_) return;
            const int row = self->list_->currentRow();
            if (row < 0 || row >= self->items_.size()) return;
            const auto current = self->items_.at(row).toObject();
            if (current["id"] != id || current["candidateId"] != candidate) return;
            self->DisplayWorkspace(current, result, confirm);
        });
}

void ProjectRequirementsDialog::SyncConfirmation(const QString& id, const QJsonObject& result) {
    // A persisted confirmation belongs to the historical row, even if the user
    // selected something else. Never replace a different candidate or its view.
    for (int row = 0; row < items_.size(); ++row) {
        const auto item = items_.at(row).toObject();
        if (item["id"] != id || item["candidateId"] != result["candidateId"]) continue;
        QJsonObject saved;
        QString error;
        if (!requirements_.Requirement(projectId_, id, saved, error) || saved["id"] != id ||
            saved["candidateId"] != result["candidateId"] || saved["needsConfirmation"].toBool(true)) {
            if (list_->currentRow() == row) {
                recheck_->setEnabled(true);
                message(workspace_, QStringLiteral("验收记录已更新，请刷新后核对当前候选。"), true);
                message(notice_, error, true);
            }
            return;
        }
        items_.replace(row, saved);
        list_->item(row)->setText(rowText(saved));
        if (list_->currentRow() == row) {
            const int scroll = details_->verticalScrollBar()->value();
            ShowRequirement(result);
            details_->verticalScrollBar()->setValue(scroll);
        }
        return;
    }
}

void ProjectRequirementsDialog::DisplayWorkspace(const QJsonObject& item, const QJsonObject& result, bool confirmationFailed) {
    recheck_->setEnabled(true);
    const bool same = result["candidateId"] == item["candidateId"];
    const auto status = result["workspaceStatus"].toString();
    const bool current = same && status == "current";
    const auto state = current ? QStringLiteral("一致")
        : same && status == "changed" ? QStringLiteral("已变化") : QStringLiteral("无法核实");
    auto reason = result["workspaceReason"].toString().trimmed();
    if (!same && (reason.isEmpty() || status == "current"))
        reason = QStringLiteral("验收候选已失效，请刷新后重新核对。");
    message(workspace_, QStringLiteral("本次工作区核对 · ") + state +
        (reason.isEmpty() ? QString{} : QStringLiteral("　") + reason), !current);
    if (!HasCriteria(item)) return;
    const bool ready = current && !confirmationFailed;
    checks_->setEnabled(ready);
    if (!ready) {
        const QSignalBlocker guard(checks_);
        for (int i = 0; i < checks_->count(); ++i) checks_->item(i)->setCheckState(Qt::Unchecked);
    }
    UpdateConfirmation();
    message(notice_, ready ? QStringLiteral("请逐条勾选已满足的条件。确认时将再次核对工作区。")
        : confirmationFailed ? QStringLiteral("验收条件未能确认，请重新核对后再试。")
                             : QStringLiteral("工作区核对一致后才能确认验收条件。"), !ready);
}

bool ProjectRequirementsDialog::HasCriteria(const QJsonObject& item) const {
    return item["needsConfirmation"].toBool() && !item["id"].toString().isEmpty() &&
           !item["candidateId"].toString().isEmpty() && checks_->count() > 0 &&
           checks_->count() == item["specCriteria"].toArray().size();
}

void ProjectRequirementsDialog::UpdateConfirmation() {
    bool complete = checks_->isEnabled() && checks_->count() > 0;
    for (int i = 0; complete && i < checks_->count(); ++i)
        complete = checks_->item(i)->checkState() == Qt::Checked;
    confirm_->setEnabled(complete);
}

void ProjectRequirementsDialog::Confirm() {
    const int row = list_->currentRow();
    if (!confirm_->isEnabled() || row < 0 || row >= items_.size()) return;
    const auto item = items_.at(row).toObject();
    if (!checks_->isEnabled() || !HasCriteria(item)) return;
    const auto criteria = item["specCriteria"].toArray();
    QJsonArray checked;
    for (int i = 0; i < checks_->count(); ++i) {
        const auto* check = checks_->item(i);
        if (check->checkState() != Qt::Checked || check->text() != criteria.at(i).toString()) {
            message(notice_, QStringLiteral("请按当前验收条件逐项核对后再确认。"), true);
            return;
        }
        checked.append(criteria.at(i));
    }
    if (item["workspaceRequired"].toBool(true)) {
        CheckWorkspace(item, checked);
        return;
    }
    confirm_->setEnabled(false);
    checks_->setEnabled(false);
    QString error;
    // Send exactly the identity the user reviewed, never a refreshed candidate.
    const bool accepted = requirements_.ConfirmCriteria(projectId_, item["id"].toString(),
                                                        item["candidateId"].toString(), checked, error);
    LoadPage(offset_);
    if (!accepted) message(notice_, error.isEmpty() ? QStringLiteral("验收条件未能确认，请重新核对。") : error, true);
}

void ProjectRequirementsDialog::Resume() {
    const int row = list_->currentRow();
    if (!recovery_ || !resume_->isEnabled() || row < 0 || row >= items_.size()) return;
    const auto shown = items_.at(row).toObject();
    const auto id = shown["id"].toString();
    resume_->setEnabled(false);
    refresh_->stop();
    // The row may already have been replaced on the same thread. Never fall
    // back to its title, row index or the latest task in the session.
    QJsonObject current;
    QString error;
    if (id.isEmpty() || !requirements_.Requirement(projectId_, id, current, error)) {
        message(notice_, error.isEmpty() ? QStringLiteral("此需求已失效，请刷新后重新选择。") : error, true);
        return;
    }
    if (!current["canResume"].toBool() || current["status"] == "completed" || current["number"].toInteger() <= 0 ||
        current["sessionId"].toString().isEmpty() || current["threadId"].toString().isEmpty() ||
        current["id"] != shown["id"] || current["sessionId"] != shown["sessionId"] ||
        current["threadId"] != shown["threadId"] || current["turnId"] != shown["turnId"] ||
        current["number"] != shown["number"]) {
        message(notice_, QStringLiteral("任务已变更或无法继续，请刷新后核对原任务。") + current["reason"].toString(), true);
        return;
    }
    if (!recovery_->ResumeRequirement(projectId_, id, error)) {
        message(notice_, error.isEmpty() ? QStringLiteral("未能提交继续请求，请刷新后重试。") : error, true);
        return;
    }
    message(notice_, QStringLiteral("已提交继续请求，请在原会话中查看执行进度。"));
    QueueRefresh();
}

QWidget* ProjectRequirementsDialog::SpecPage() {
    auto* page = new QWidget;
    auto* layout = new QVBoxLayout(page);
    revisionLabel_ = makeLabel("projectSpecRevision");
    layout->addWidget(revisionLabel_);
    auto field = [this, layout](const char* name, const QString& caption, const QString& hint, int stretch) {
        auto* editor = new QPlainTextEdit;
        editor->setObjectName(name);
        editor->setAccessibleName(caption);
        editor->setPlaceholderText(hint);
        editor->setTabChangesFocus(true);
        auto* heading = makeLabel("specFieldLabel", caption);
        heading->setBuddy(editor);
        layout->addWidget(heading);
        layout->addWidget(editor, stretch);
        connect(editor, &QPlainTextEdit::textChanged, this, [this] {
            if (!conflict_) message(specNotice_, {});
            UpdateEditor();
        });
        return editor;
    };
    text_ = field("projectSpecText", QStringLiteral("项目规格"), QStringLiteral("写明项目目标、范围和约束"), 3);
    criteria_ = field("projectSpecCriteria", QStringLiteral("验收条件 · 每行一项"),
                      QStringLiteral("填写的条件将在自动验证通过后由你逐条确认"), 2);
    plan_ = field("projectSpecPlan", QStringLiteral("执行计划 · 每行一步"), QStringLiteral("按顺序列出工作步骤"), 2);
    auto* actions = new QHBoxLayout;
    specNotice_ = makeLabel("projectSpecNotice");
    reload_ = button("reloadProjectSpec", QStringLiteral("重新载入"));
    save_ = button("saveProjectSpec", QStringLiteral("保存规格"));
    actions->addWidget(specNotice_, 1);
    actions->addWidget(reload_);
    actions->addWidget(save_);
    layout->addLayout(actions);
    connect(reload_, &QPushButton::clicked, this, &ProjectRequirementsDialog::LoadSpec);
    connect(save_, &QPushButton::clicked, this, &ProjectRequirementsDialog::SaveSpec);
    return page;
}

QJsonObject ProjectRequirementsDialog::SpecValues() const {
    const auto entries = [](QPlainTextEdit* field) {
        QJsonArray values;
        for (const auto& line : field->toPlainText().split('\n'))
            if (!line.trimmed().isEmpty()) values.append(line.trimmed());
        return values;
    };
    return {{"text", text_->toPlainText()}, {"criteria", entries(criteria_)}, {"plan", entries(plan_)}};
}

void ProjectRequirementsDialog::UpdateEditor() {
    const bool changed = revision_ >= 0 && SpecValues() != baseline_;
    save_->setEnabled(changed && !conflict_);
    reload_->setText(changed ? QStringLiteral("放弃草稿并重载") : QStringLiteral("重新载入"));
}

void ProjectRequirementsDialog::LoadSpec() {
    QJsonObject spec;
    QString error;
    if (!requirements_.ProjectSpec(projectId_, spec, error)) {
        if (revision_ < 0) {
            revisionLabel_->setText(QStringLiteral("项目规格暂不可用"));
            for (auto* field : {text_, criteria_, plan_}) field->setReadOnly(true);
        }
        message(specNotice_, error.isEmpty() ? QStringLiteral("未能读取规格，请重试。") : error, true);
        UpdateEditor();
        return;
    }
    DisplaySpec(spec);
    message(specNotice_, {});
}

void ProjectRequirementsDialog::DisplaySpec(const QJsonObject& spec) {
    revision_ = spec["revision"].toInt();
    conflict_ = false;
    revisionLabel_->setText(revision_ == 0 ? QStringLiteral("尚未保存规格。保存后供新需求使用。")
        : QStringLiteral("当前规格第 %1 版 · 新修订供后续需求使用，历史需求保留原版本。").arg(revision_));
    const QSignalBlocker textBlock(text_), criteriaBlock(criteria_), planBlock(plan_);
    for (auto* field : {text_, criteria_, plan_}) field->setReadOnly(false);
    text_->setPlainText(spec["text"].toString());
    criteria_->setPlainText(lines(spec["criteria"]).join('\n'));
    plan_->setPlainText(lines(spec["plan"]).join('\n'));
    baseline_ = SpecValues();
    UpdateEditor();
}

void ProjectRequirementsDialog::SaveSpec() {
    if (!save_->isEnabled() || revision_ < 0 || conflict_) return;
    QJsonObject saved;
    QString error;
    if (!requirements_.SaveProjectSpec(projectId_, revision_, SpecValues(), saved, error)) {
        // Preserve both the editor and its original expected revision on failure.
        QJsonObject latest;
        QString readError;
        if (requirements_.ProjectSpec(projectId_, latest, readError) && latest["revision"].toInt() != revision_) {
            conflict_ = true;
            error = QStringLiteral("规格已更新到第 %1 版，草稿仍保留。请先复制所需内容，再重新载入。")
                        .arg(latest["revision"].toInt());
        }
        message(specNotice_, error.isEmpty() ? QStringLiteral("未能保存规格，草稿仍保留。") : error, true);
        UpdateEditor();
        return;
    }
    DisplaySpec(saved);
    message(specNotice_, QStringLiteral("已保存第 %1 版。").arg(revision_));
}

QWidget* ProjectRequirementsDialog::CapabilityPage() {
    auto* page = new QWidget;
    auto* layout = new QVBoxLayout(page);
    auto* top = new QHBoxLayout;
    capabilityNote_ = makeLabel("capabilitiesNote");
    layout->addWidget(capabilityNote_);
    queryButton_ = button("refreshPlatformCapabilities", QStringLiteral("刷新本机信息"));
    probeButton_ = button("probePlatformCapabilities", QStringLiteral("检测隔离环境"));
    probeButton_->setToolTip(QStringLiteral("在空工作区内检测 Linux 隔离环境和构建工具，不读取项目或调用模型。"));
    top->addWidget(queryButton_);
    top->addWidget(probeButton_);
    top->addStretch();
    layout->addLayout(top);
    probeProgress_ = new QProgressBar;
    probeProgress_->setObjectName("platformProbeProgress");
    probeProgress_->setRange(0, 0);
    probeProgress_->setTextVisible(false);
    probeProgress_->setFixedHeight(5);
    probeProgress_->hide();
    layout->addWidget(probeProgress_);
    capabilities_ = new QTextBrowser;
    capabilities_->setObjectName("platformCapabilities");
    capabilities_->setAccessibleName(QStringLiteral("本机平台能力"));
    capabilities_->setOpenLinks(false);
    capabilities_->setOpenExternalLinks(false);
    capabilities_->document()->setDocumentMargin(12);
    layout->addWidget(capabilities_, 1);
    connect(queryButton_, &QPushButton::clicked, this, &ProjectRequirementsDialog::ShowCapabilities);
    connect(probeButton_, &QPushButton::clicked, this, &ProjectRequirementsDialog::ProbeCapabilities);
    return page;
}

void ProjectRequirementsDialog::ShowCapabilities() {
    message(capabilityNote_, QStringLiteral("仅查看本机条件。点击“检测隔离环境”后才会在空工作区检查工具，不调用模型。"));
    DisplayCapabilities(PlatformCapabilities::query());
}

void ProjectRequirementsDialog::ProbeCapabilities() {
    if (probe_ || !capabilities_->isVisible()) return;
    probeButton_->setEnabled(false);
    queryButton_->setEnabled(false);
    probeProgress_->show();
    message(capabilityNote_, QStringLiteral("正在检测隔离环境和工具链，可能需要约 30 秒…"));
    DisplayCapabilities(PlatformCapabilities::query());

    // The helper must outlive the dialog while its isolation host shuts down.
    auto* job = new QProcess(QCoreApplication::instance());
    probe_ = job;
    const auto bin = QCoreApplication::applicationDirPath();
    job->setWorkingDirectory(bin);
#ifdef Q_OS_MACOS
    const QFileInfo helper(bin + QStringLiteral("/AgentPlatformProbe"));
    if (!helper.isFile() || !helper.isExecutable() || helper.isSymLink()) {
        StopProbe();
        message(capabilityNote_, QStringLiteral("检测程序缺失或路径异常，请检查应用安装是否完整。"), true);
        return;
    }
    QProcessEnvironment env;
    env.insert(QStringLiteral("LANG"), QStringLiteral("en_US.UTF-8"));
    job->setProcessEnvironment(env);
    connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, job, [job] {
        if (job->state() == QProcess::NotRunning) return;
        job->closeWriteChannel();
        job->waitForFinished(6000);
    });
#else
    job->setStandardInputFile(QProcess::nullDevice());
#endif
    job->setStandardErrorFile(QProcess::nullDevice());
    connect(job, &QProcess::finished, job, &QObject::deleteLater);
    connect(job, &QProcess::errorOccurred, this, [this, job](QProcess::ProcessError error) {
        if (probe_ != job || error != QProcess::FailedToStart) return;
        StopProbe();
        message(capabilityNote_, QStringLiteral("无法启动检测程序，请检查应用安装是否完整。"), true);
    });
    connect(job, &QProcess::finished, this, [this, job](int code, QProcess::ExitStatus status) {
        if (probe_ != job) return;
        const auto data = QJsonDocument::fromJson(job->readAllStandardOutput()).object();
        StopProbe();
        if (status != QProcess::NormalExit || code != 0 ||
            !data["commandIsolation"].isObject() || !data["toolchain"].isObject()) {
            message(capabilityNote_, QStringLiteral("检测未能返回有效结果，请重试。"), true);
            return;
        }
        DisplayCapabilities(data);
        message(capabilityNote_, QStringLiteral("检测结束。实际运行时仍会检查隔离权限和项目依赖。"));
    });
#ifdef Q_OS_MACOS
    job->start(helper.absoluteFilePath(), {QStringLiteral("--watch-owner")});
#elif defined(Q_OS_WIN)
    job->start(bin + QStringLiteral("/AgentPlatformProbe.exe"));
#else
    job->start(bin + QStringLiteral("/AgentPlatformProbe"));
#endif
}

void ProjectRequirementsDialog::StopProbe() {
    if (!probe_) return;
    auto* job = std::exchange(probe_, nullptr);
    job->disconnect(this);
    if (job->state() == QProcess::NotRunning) job->deleteLater();
#ifdef Q_OS_MACOS
    else job->closeWriteChannel();
#else
    else job->kill();
#endif
    probeProgress_->hide();
    probeButton_->setEnabled(true);
    queryButton_->setEnabled(true);
}

void ProjectRequirementsDialog::DisplayCapabilities(const QJsonObject& data) {
    const auto describeCapability = [&data](const char* key, const QString& title) {
        const auto item = data[key].toObject();
        const auto state = item["requiresProbe"].toBool() ? QStringLiteral("待检测")
            : !item.contains("available") ? QStringLiteral("待核实")
            : item["available"].toBool() ? QStringLiteral("可用")
            : QStringLiteral("不可用");
        const auto backend = item["backend"].toString();
        const auto reason = item["reason"].toString();
        QStringList rows{reason.isEmpty() ? QStringLiteral("宿主未提供详细说明。") : reason};
        for (const auto* tool : {"go", "cmake", "ctest"}) {
            if (!item[tool].isBool()) continue;
            const auto name = QString::fromLatin1(tool) == "go" ? QStringLiteral("Go")
                : QString::fromLatin1(tool) == "cmake" ? QStringLiteral("CMake") : QStringLiteral("CTest");
            rows << name + (item[tool].toBool() ? QStringLiteral(" · 已检测到") : QStringLiteral(" · 未检测到"));
        }
        return section(title + QStringLiteral("　·　") + state +
                       (backend.isEmpty() ? QString{} : QStringLiteral("　") + plain(backend)), rows);
    };
    capabilities_->setHtml(
#ifdef Q_OS_WIN
        QStringLiteral("<p>WSL 用于在 Linux 隔离环境中执行命令。普通会话选择“完全访问权限”后，"
                       "可在 Windows 本机执行命令，无需 WSL。</p>") +
#endif
        describeCapability("files", QStringLiteral("文件操作"))
        + describeCapability("commandIsolation", QStringLiteral("Linux 命令隔离"))
        + describeCapability("process", QStringLiteral("进程管理"))
        + describeCapability("toolchain", QStringLiteral("隔离环境中的工具链"))
        + describeCapability("credentials", QStringLiteral("凭据保护"))
        + describeCapability("modelDeployment", QStringLiteral("模型部署")));
}
