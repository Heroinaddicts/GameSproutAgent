#pragma once

#include <QDialog>
#include <QLineEdit>
#include <QPushButton>
#include <QTreeWidget>
#include <stdexcept>
#include <utility>

namespace SessionTreeDriver {
inline QTreeWidgetItem* row(QTreeWidget* tree, const QString& id) {
    for (QTreeWidgetItemIterator it(tree); *it; ++it) {
        if ((*it)->data(0, Qt::UserRole).toString() == id &&
            !(*it)->data(0, Qt::UserRole + 1).isValid()) return *it;
    }
    throw std::runtime_error(("Session missing from tree: " + id).toStdString());
}

inline QDialog* openForm(QWidget* window, const char* action) {
    auto* button = window->findChild<QPushButton*>(action);
    if (!button || !button->isEnabled()) throw std::runtime_error(action);
    button->click();
    for (auto* form : window->findChildren<QDialog*>())
        if (form->isVisible() && form->findChild<QPushButton*>("saveSessionButton")) return form;
    throw std::runtime_error("Session configuration form did not open");
}

inline void fill(QDialog* form, const QString& name, const QString& duty, const QString& directory,
                 const char* submit = "saveSessionButton") {
    for (const auto& field : {std::pair{"sessionNameEdit", name}, std::pair{"sessionResponsibilityEdit", duty},
                               std::pair{"sessionDirectoryEdit", directory}}) {
        auto* edit = form->findChild<QLineEdit*>(field.first);
        if (!edit) throw std::runtime_error(field.first);
        edit->setText(field.second);
    }
    auto* button = form->findChild<QPushButton*>(submit);
    if (!button || !button->isEnabled()) throw std::runtime_error(submit);
    button->click();
}

inline void create(QWidget* window, const QString& name, const QString& duty = {}, const QString& directory = ".") {
    auto* form = openForm(window, "createSessionButton");
    fill(form, name, duty.isEmpty() ? name : duty, directory);
    if (form->isVisible()) throw std::runtime_error(("Could not create " + name).toStdString());
}
}
