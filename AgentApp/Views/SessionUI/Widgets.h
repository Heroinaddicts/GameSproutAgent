#pragma once

#include <QComboBox>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QVariant>

namespace UiParts {
inline QLabel* label(const char* id, const QString& text = {}) {
    auto* widget = new QLabel;
    widget->setTextFormat(Qt::PlainText);
    widget->setObjectName(id);
    widget->setText(text);
    return widget;
}

inline QPushButton* button(const char* id, const QString& title, bool primary = false) {
    auto* widget = new QPushButton(title);
    widget->setObjectName(id);
    widget->setAutoDefault(false);
    if (primary) widget->setProperty("primary", true);
    return widget;
}

inline QLineEdit* field(const char* id, const QString& hint = {}) {
    auto* widget = new QLineEdit;
    widget->setObjectName(id);
    widget->setPlaceholderText(hint);
    return widget;
}

inline QComboBox* choices(const char* id, const QString& title) {
    auto* widget = new QComboBox;
    widget->setObjectName(id);
    widget->setAccessibleName(title);
    widget->setToolTip(title);
    widget->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    widget->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    return widget;
}
}
