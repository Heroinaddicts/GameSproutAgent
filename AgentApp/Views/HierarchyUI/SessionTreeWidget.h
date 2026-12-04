#pragma once

#include <QTreeWidget>

class SessionTreeWidget final : public QTreeWidget {
public:
    using QTreeWidget::QTreeWidget;

    void UpdateColumns() {
        const auto width = viewport()->width();
        const auto em = fontMetrics().horizontalAdvance(QStringLiteral("字"));
        // Leave space for the hierarchy and its indentation, including in a narrow dock.
        if (isColumnHidden(2)) {
            setColumnWidth(1, qMin(width * 62 / 100, sizeHintForColumn(1) + 4));
        } else {
            setColumnWidth(1, qMin(width * 32 / 100, 25 * em));
            setColumnWidth(2, qMin(width * 31 / 100, 18 * em));
        }
    }

protected:
    void resizeEvent(QResizeEvent* event) override {
        QTreeWidget::resizeEvent(event);
        UpdateColumns();
    }
};
