#include "SessionUI.h"

#include <QActionGroup>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QProxyStyle>
#include <QStyleOptionMenuItem>

namespace {
struct ModeOption {
    AgentApprovalMode mode;
    const char* name;
    QString title;
    QString description;
    QStyle::StandardPixmap icon;
};

const ModeOption options[] = {
    {AgentApprovalMode::Ask, "approvalModeAsk", QStringLiteral("请求批准"),
     QStringLiteral("需要批准时，由你决定是否允许"), QStyle::SP_MessageBoxQuestion},
    {AgentApprovalMode::AutoReview, "approvalModeAutoReview", QStringLiteral("帮我批准"),
     QStringLiteral("自动审查，必要时询问你或阻止操作"), QStyle::SP_VistaShield},
    {AgentApprovalMode::FullAccess, "approvalModeFullAccess", QStringLiteral("完全访问权限"),
#ifdef Q_OS_WIN
     QStringLiteral("普通会话可运行本机命令，可能删改文件或系统设置"),
#else
     QStringLiteral("可能删改项目外的文件、更改系统设置或访问网络"),
#endif
     QStyle::SP_MessageBoxWarning}
};

const QString fullAccessNotice =
#ifdef Q_OS_WIN
    QStringLiteral("普通会话可直接在 Windows 本机执行命令，无需 WSL。\n") +
#endif
    QStringLiteral("命令以当前用户权限运行，无需逐条批准。\n"
                   "可能删除项目外的文件、更改系统设置或访问网络。\n"
                   "项目协调、受控导出、工单、验证和临时子 Agent\n"
                   "仍受各自的授权范围和隔离规则限制。");

// Keep Qt's menu actions, keyboard navigation and accessibility while allowing a second line.
class ApprovalMenuStyle final : public QProxyStyle {
    QSize sizeFromContents(ContentsType type, const QStyleOption* option, const QSize& size,
                           const QWidget* widget) const override {
        auto result = QProxyStyle::sizeFromContents(type, option, size, widget);
        const auto* item = qstyleoption_cast<const QStyleOptionMenuItem*>(option);
        if (type == CT_MenuItem && item && item->text.contains('\n')) {
            const auto lines = item->text.split('\n');
            const int h = item->fontMetrics.height();
            result.setHeight(qMax(result.height(), 2 * h + 12));
            result.setWidth(qMax(item->fontMetrics.horizontalAdvance(lines[0]),
                                 item->fontMetrics.horizontalAdvance(lines[1])) + 3 * h + 20);
        }
        return result;
    }

    void drawControl(ControlElement control, const QStyleOption* option, QPainter* painter,
                     const QWidget* widget) const override {
        const auto* item = qstyleoption_cast<const QStyleOptionMenuItem*>(option);
        if (control != CE_MenuItem || !item || !item->text.contains('\n')) {
            QProxyStyle::drawControl(control, option, painter, widget);
            return;
        }
        auto background = *item;
        background.text.clear();
        background.icon = {};
        background.checked = false;
        background.checkType = QStyleOptionMenuItem::NotCheckable;
        QProxyStyle::drawControl(control, &background, painter, widget);
        painter->save();
        const auto lines = item->text.split('\n');
        const auto& rect = item->rect;
        const int h = item->fontMetrics.height();
        const int top = rect.center().y() - h;
        const int x = rect.left() + h + 16;
        const auto role = item->state.testFlag(State_Selected) ? QPalette::HighlightedText : QPalette::Text;
        QColor color = item->palette.color(role);
        if (lines[0] == options[2].title && role == QPalette::Text)
            color = item->palette.color(QPalette::Window).lightness() < 128 ? QColor(255,171,100) : QColor(155,61,0);
        item->icon.paint(painter, rect.left() + 8, rect.center().y() - h / 2, h, h);
        auto bold = item->font;
        bold.setBold(true);
        painter->setPen(color);
        painter->setFont(bold);
        painter->drawText(QRect(x, top, rect.right() - x - h, h), Qt::AlignLeft | Qt::AlignVCenter, lines[0]);
        if (item->checked)
            painter->drawText(rect.adjusted(0,0,-9,0), Qt::AlignRight | Qt::AlignVCenter, QStringLiteral("✓"));
        painter->setFont(item->font);
        painter->drawText(QRect(x, top + h, rect.right() - x - h, h), Qt::AlignLeft | Qt::AlignVCenter, lines[1]);
        painter->restore();
    }
};
}

void SessionUI::CreateApprovalMenu() {
    auto* button = ui_.approvalModeButton;
    auto* menu = new QMenu(button);
    menu->setObjectName("approvalModeMenu");
    menu->setToolTipsVisible(true);
    auto* style = new ApprovalMenuStyle;
    style->setParent(menu);
    menu->setStyle(style);
    // A native section can be hidden by the Windows style. Keep help keyboard-accessible.
    auto* help = menu->addAction(QStringLiteral("如何批准本会话的操作？\t了解更多"));
    help->setObjectName("approvalModeHelp");
    QObject::connect(help, &QAction::triggered, panel_, [this] {
        QMessageBox::information(panel_, QStringLiteral("会话审批"),
            QStringLiteral("设置仅用于当前会话，从下次发送起生效，重启后仍保留。\n\n"
                           "完全访问权限\n") + fullAccessNotice);
    });
    menu->addSeparator();
    approvalModes_ = new QActionGroup(menu);
    for (const auto& option : options) {
        auto* action = menu->addAction(button->style()->standardIcon(option.icon),
                                       option.title + '\n' + option.description);
        action->setObjectName(option.name);
        action->setCheckable(true);
        action->setData(static_cast<int>(option.mode));
        action->setToolTip(option.mode == AgentApprovalMode::FullAccess ? fullAccessNotice : option.description);
        approvalModes_->addAction(action);
    }
    QObject::connect(approvalModes_, &QActionGroup::triggered, panel_, [this](QAction* action) {
        if (!ui_.approvalModeButton->isEnabled()) return;
        const auto owner = displayedSession_;
        QString error;
        if (!sessions_->SetApprovalMode(owner, static_cast<AgentApprovalMode>(action->data().toInt()), error)
            && displayedSession_ == owner) {
            RefreshSelection();
            ui_.sessionStatus->setText(error);
            ui_.sessionStatus->show();
        }
    });
    button->setMenu(menu);
}

void SessionUI::ShowApprovalMode(AgentApprovalMode mode) {
    for (auto* action : approvalModes_->actions()) {
        if (action->data().toInt() != static_cast<int>(mode)) continue;
        action->setChecked(true);
        auto* button = ui_.approvalModeButton;
        const auto title = action->text().section('\n',0,0);
        button->setText(title);
        button->setIcon(action->icon());
        button->setAccessibleName(QStringLiteral("会话审批模式，%1").arg(title));
        button->setToolTip(action->toolTip());
        return;
    }
}
