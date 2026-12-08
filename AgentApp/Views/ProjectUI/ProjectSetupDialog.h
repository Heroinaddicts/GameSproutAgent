#pragma once

#include "IProjectSetup.h"
#include <QDialog>

class ChildSetupCard;
class QLabel;
class QLineEdit;
class QScrollArea;
class QVBoxLayout;

class ProjectSetupDialog final : public QDialog {
public:
    ProjectSetupDialog(IProjectSetup& projects, QWidget* parent);
private:
    void AddChild();
    void ChooseDirectories(ChildSetupCard* child);
    void Save();

    IProjectSetup& projects_;
    QLineEdit *root_, *name_;
    QLabel *mainScope_, *error_;
    QScrollArea* scroll_;
    QVBoxLayout* children_;
    QList<ChildSetupCard*> cards_;
    QString suggestedName_, scopeRoot_;
};
