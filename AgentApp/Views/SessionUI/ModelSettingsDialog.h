#pragma once

#include "IModelSettings.h"
#include <QDialog>

class QListWidget;
class QLineEdit;
class QSpinBox;
class QLabel;

class ModelSettingsDialog final : public QDialog {
public:
    ModelSettingsDialog(IModelSettings& settings, QWidget* parent);

private:
    void select(int index);
    void refreshNames();
    void resetKey();
    void save();

    IModelSettings& settings_;
    AgentModelSettings draft_;
    QListWidget* list_;
    QWidget* form_;
    QLineEdit *name_, *base_, *model_, *key_;
    QSpinBox* context_;
    QLabel *keyNote_, *error_;
    QPushButton *makeDefault_, *remove_, *clearKey_;
    int selected_ = -1;
};
