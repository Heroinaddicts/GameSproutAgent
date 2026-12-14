#pragma once

#include "IProjectSetup.h"
#include <QDialog>

class ChildSetupCard;
class QComboBox;
class IModelSettings;
class OutputDirectoryField;
class QLabel;
class QLineEdit;
class QScrollArea;
class QVBoxLayout;

class ProjectSetupDialog final : public QDialog {
public:
    ProjectSetupDialog(IProjectSetup& projects, const IModelSettings* models, QWidget* parent);
private:
    void AddChild();
    void ChooseDirectories(ChildSetupCard* child);
    void Save();

    IProjectSetup& projects_;
    const IModelSettings* models_;
    QComboBox* mainModel_;
    QLineEdit *root_, *name_;
    OutputDirectoryField* output_;
    QLabel *mainScope_, *error_;
    QScrollArea* scroll_;
    QVBoxLayout* children_;
    QList<ChildSetupCard*> cards_;
    QString suggestedName_, scopeRoot_;
};
