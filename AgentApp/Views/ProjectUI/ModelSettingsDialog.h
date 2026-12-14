#pragma once

#include "IModelSettings.h"
#include <QDialog>

class QLabel;
class QDoubleSpinBox;
class QLineEdit;
class QListWidget;
class ModelConnectionTest;
class QPushButton;
class QSpinBox;

class ModelSettingsDialog final : public QDialog {
public:
    explicit ModelSettingsDialog(IModelSettings& settings, QWidget* parent = nullptr);
    ~ModelSettingsDialog() override;

protected:
    void hideEvent(QHideEvent* event) override;

private:
    void SelectProfile(int row);
    void FormEdited();
    void UpdatePricing(const AgentModelProfile& profile);
    void UpdateListLabel(int row);
    void AddProfile();
    void RemoveProfile();
    void MakeDefault();
    void ResetTest();
    void TestConnection();
    void Save();

    IModelSettings& settings_;
    AgentModelSettings draft_;
    ModelConnectionTest* connection_;
    QListWidget* list_;
    QWidget* editor_;
    QLineEdit *name_, *url_, *model_, *key_;
    QSpinBox *context_, *maxOutput_, *outputBudget_;
    QDoubleSpinBox *taskBudget_, *dailyBudget_;
    QSpinBox* retryLimit_;
    QLabel* pricingHelp_;
    QLabel *error_, *testStatus_;
    QPushButton *remove_, *makeDefault_, *test_;
    int selected_ = -1;
    bool loading_ = false;
    quint64 testGeneration_ = 0;
};
