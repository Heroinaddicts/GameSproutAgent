#include "ConsoleUI.h"
#include "AgentPresentation.h"

#include <QCache>
#include <QDockWidget>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QStyledItemDelegate>
#include <QTextCursor>
#include <QTimer>

namespace {
// Scrolling a busy console repaints unchanged commands as well as new ones.
// Cache only their single-line display text. The model, selection, highlights
// and full output remain owned by the list and the current Qt style.
class CommandDelegate final : public QStyledItemDelegate {
    struct Label {
        QString original, display;
        QFont font;
        int width;
    };
    mutable QCache<int, Label> labels_{64};

public:
    using QStyledItemDelegate::QStyledItemDelegate;

    void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override {
        if (!option.widget || option.textElideMode != Qt::ElideRight)
            return QStyledItemDelegate::paint(painter, option, index);
        auto row = option;
        initStyleOption(&row, index);
        const auto* style = row.widget->style();
        const int margin = style->pixelMetric(QStyle::PM_FocusFrameHMargin, &row, row.widget) + 1;
        const int width = row.rect.width() - 2 * margin;
        // Very narrow rows need Qt's full layout for mixed-font line metrics.
        if (width > 8 * row.fontMetrics.height()) {
            auto* label = labels_.object(index.row());
            if (!label || label->width != width || label->font != row.font || label->original != row.text) {
                const auto display = QFontMetrics(row.font).elidedText(row.text, Qt::ElideRight, width);
                label = new Label{row.text, display, row.font, width};
                labels_.insert(index.row(), label);
            }
            row.text = label->display;
        }
        style->drawControl(QStyle::CE_ItemViewItem, &row, painter, row.widget);
    }
};

QString RiskLabel(const QString& level) {
    if (level == "low") return QStringLiteral("低");
    if (level == "medium") return QStringLiteral("中");
    if (level == "high") return QStringLiteral("高");
    if (level == "critical") return QStringLiteral("严重");
    return level;
}
}

bool ConsoleUI::Initialize(AgentApp::AgentViewApi* api) {
    if (!AgentGetModule(api, projects_, ProjectModule) || !AgentGetModule(api, sessions_, SessionModule)
        || !AgentGetModule(api, approvals_, ApprovalModule) || !AgentGetModule(api, runs_, AgentRunModule)
        || !AgentGetModule(api, tasks_, AgentTaskModule)) return false;
    panel_ = new QWidget;
    refreshTimer_ = new QTimer(panel_);
    refreshTimer_->setSingleShot(true);
    // The tree consumes the same command burst on its timer. Queue the
    // console work separately; a session switch can supersede this timeout.
    QObject::connect(refreshTimer_, &QTimer::timeout, panel_, [this] {
        if (refreshPending_ && !refreshTimer_->isActive()) Refresh(true);
    }, Qt::QueuedConnection);
    ui_.setupUi(panel_);
    ui_.commandList->setItemDelegate(new CommandDelegate(ui_.commandList));
    ui_.commandList->setUniformItemSizes(true);
    ui_.commandList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    dock_ = api->AddDock("ConsoleUI", panel_, AgentApp::AgentDockArea::Bottom);
    if (!dock_) return false;
    Hide();
    ui_.commandSplitter->setSizes({220, 520});
    QObject::connect(ui_.commandList, &QListWidget::currentRowChanged, panel_, [this] { ShowOutput(); });
    return true;
}

bool ConsoleUI::Launch(AgentApp::AgentViewApi*) {
    projectSubscription_ = projects_->Subscribe([this] { SelectSession(); });
    sessionSubscription_ = sessions_->Subscribe([this](const QString& id) {
        if (id.isEmpty()) SelectSession();
        else if (id==sessionId_ && refreshPending_ && !sessions_->Conversation(id).busy) Refresh(true);
    });
    approvalSubscription_ = approvals_->Subscribe([this](const QString& id) {
        if (id != sessionId_ || refreshPending_) return;
        refreshPending_ = true;
        refreshTimer_->start(45);
    });
    SelectSession();
    return projectSubscription_ && sessionSubscription_ && approvalSubscription_;
}

void ConsoleUI::SelectSession() {
    const auto active = sessions_->ActiveSessionId(projects_->ActiveProjectId());
    ui_.consoleSession->setText(CommandPresentation::sessionTitle(projects_, sessions_, active));
    if (active != sessionId_) {
        sessionId_ = active;
        records_.clear();
        outputId_.clear();
    }
    Refresh(false);
}

void ConsoleUI::Refresh(bool revealRunning) {
    refreshTimer_->stop();
    refreshPending_ = false;
    auto* list = ui_.commandList;
    const int oldRow = list->currentRow();
    const bool follow = oldRow < 0 || oldRow == records_.size() - 1;
    const auto selected = list->currentItem() ? list->currentItem()->data(Qt::UserRole).toString() : QString();
    const auto latest = approvals_->Records(sessionId_);
    bool began = false;
    int nextRow = latest.isEmpty() ? -1 : latest.size() - 1;
    {
        QSignalBlocker guard(list);
        for (int i = 0; i < latest.size(); ++i) {
            const auto& r = latest[i];
            if (i<records_.size()) {
                const auto& old=records_.at(i);
                if (old.requestId==r.requestId && old.status==r.status && old.kind==r.kind &&
                    old.riskLevel==r.riskLevel && old.command==r.command) {
                    if (!follow && r.requestId==selected) nextRow=i;
                    continue;
                }
            }
            if ((r.status == "running" || (r.kind == "autoReview" && r.status == "inProgress")) &&
                (i >= records_.size() || records_.at(i).requestId != r.requestId || records_.at(i).status != r.status)) began = true;
            auto* item = list->item(i);
            if (!item) item = new QListWidgetItem(list);
            // Keep the list to one bounded line. The selected row's complete
            // command, including newlines, lives in the adjacent output pane.
            item->setText(CommandPresentation::status(r) + QStringLiteral(" · ") + CommandPresentation::treeCommand(r).left(160));
            item->setData(Qt::UserRole, r.requestId);
            if (!follow && r.requestId == selected) nextRow = i;
        }
        while (list->count() > latest.size()) delete list->takeItem(list->count()-1);
        records_ = latest;
        if (list->currentRow()!=nextRow) list->setCurrentRow(nextRow);
    }
    ShowOutput();
    if (revealRunning && began) Show();
}

void ConsoleUI::ShowOutput() {
    const int i = ui_.commandList->currentRow();
    if (i < 0 || i >= records_.size()) { ui_.commandOutput->clear(); outputId_.clear(); outputText_.clear(); return; }
    const auto& r = records_.at(i);
    QString text = QStringLiteral("%1 · %2\n工作目录  %3\n%4  %5")
        .arg(AgentPresentation::owner(r.threadId, runs_->Records(sessionId_), tasks_->Records(sessionId_)),
             CommandPresentation::status(r), r.cwd, CommandPresentation::operation(r), CommandPresentation::commandText(r));
    if (r.kind == "autoReview") {
        if (!r.riskLevel.isEmpty()) text += QStringLiteral("\n风险等级  ") + RiskLabel(r.riskLevel);
        if (!r.reason.isEmpty()) text += QStringLiteral("\n审查理由  ") + r.reason;
        text += QStringLiteral("\n审查编号  ") + r.callId;
        if (!r.targetItemId.isEmpty()) text += QStringLiteral("\n关联操作  ") + r.targetItemId;
    }
    if (r.exitCode.has_value()) text += QStringLiteral("\n退出码  %1").arg(*r.exitCode);
    if (!r.output.isEmpty()) text += QStringLiteral("\n\n") + r.output;
    auto* output = ui_.commandOutput;
    if (outputId_==r.requestId && outputText_==text) return;
    auto* scroll = output->verticalScrollBar();
    const int position = scroll->value();
    const bool follow = outputId_ == r.requestId && position == scroll->maximum();
    const bool changed = outputId_ != r.requestId;
    if (!changed && text.startsWith(outputText_)) {
        QTextCursor cursor(output->document());
        cursor.movePosition(QTextCursor::End);
        cursor.insertText(text.mid(outputText_.size()));
    } else output->setPlainText(text);
    outputId_ = r.requestId;
    outputText_ = std::move(text);
    scroll->setValue(follow ? scroll->maximum() : changed ? 0 : position);
}

void ConsoleUI::Show() { if (dock_) { dock_->show(); dock_->raise(); } }
void ConsoleUI::ShowCommand(const QString& sessionId, const QString& requestId) {
    if (sessionId.isEmpty() || requestId.isEmpty() ||
        sessions_->ActiveSessionId(projects_->ActiveProjectId()) != sessionId) return;
    SelectSession();
    for (int row = 0; row < records_.size(); ++row) {
        if (records_.at(row).requestId != requestId) continue;
        ui_.commandList->setCurrentRow(row);
        Show();
        ui_.commandList->scrollToItem(ui_.commandList->item(row));
        return;
    }
}
void ConsoleUI::Hide() { if (dock_) dock_->hide(); }

void ConsoleUI::Release(AgentApp::AgentViewApi* api) noexcept {
    if (approvalSubscription_) approvals_->Unsubscribe(approvalSubscription_);
    if (sessionSubscription_) sessions_->Unsubscribe(sessionSubscription_);
    if (projectSubscription_) projects_->Unsubscribe(projectSubscription_);
    if (dock_) api->RemoveDock(dock_);
    else delete panel_;
    dock_ = nullptr;
    panel_ = nullptr;
}
