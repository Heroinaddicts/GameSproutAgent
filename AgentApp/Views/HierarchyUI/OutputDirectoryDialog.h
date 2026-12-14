#pragma once

#include <QDialog>

struct AgentProject;
class IProjectSetup;

class OutputDirectoryDialog final : public QDialog {
public:
    OutputDirectoryDialog(const AgentProject& project, IProjectSetup& setup, QWidget* parent);
protected:
    bool event(QEvent* event) override;
};
