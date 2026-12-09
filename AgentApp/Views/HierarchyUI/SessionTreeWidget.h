#pragma once

#include <QTreeWidget>
#include <QMouseEvent>
#include <QHelpEvent>
#include <QToolTip>
#include <functional>

class SessionTreeWidget final : public QTreeWidget {
public:
    using QTreeWidget::QTreeWidget;

    std::function<void(QTreeWidgetItem*)> openTicket;
    void UpdateColumns() {
        const auto width = viewport()->width();
        setColumnWidth(1, qMin(width / 3, qMax(65, sizeHintForColumn(1) + 4)));
    }

protected:
    QTreeWidgetItem* ticketAt(const QPoint& position) const {
        auto* row = itemAt(position);
        if (row && columnAt(position.x())==0 && !row->text(2).isEmpty() &&
            position.y() >= visualItemRect(row).bottom()-19) return row;
        return nullptr;
    }
    bool viewportEvent(QEvent* event) override {
        if (event->type() == QEvent::ToolTip) {
            auto* help=static_cast<QHelpEvent*>(event);
            if (auto* row=ticketAt(help->pos())) {
                QToolTip::showText(help->globalPos(), row->toolTip(2), viewport());
                return true;
            }
        }
        return QTreeWidget::viewportEvent(event);
    }
    void mousePressEvent(QMouseEvent* e) override {
        auto* row = itemAt(e->position().toPoint());
        if (e->button() == Qt::RightButton && row && !row->parent()) {
            e->accept();
            return;
        }
        QTreeWidget::mousePressEvent(e);
    }
    void mouseReleaseEvent(QMouseEvent* e) override {
        auto* item = ticketAt(e->position().toPoint());
        if (e->button() == Qt::LeftButton && item) {
            if (openTicket) openTicket(item);
            return;
        }
        QTreeWidget::mouseReleaseEvent(e);
    }
    void resizeEvent(QResizeEvent* event) override {
        QTreeWidget::resizeEvent(event);
        UpdateColumns();
    }
};
