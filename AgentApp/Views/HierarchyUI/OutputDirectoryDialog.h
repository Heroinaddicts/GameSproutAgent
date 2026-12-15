#pragma once

#include <QDialog>

struct AgentProject;
class IProjectSetup;
namespace AgentApp { class BackgroundQueue; }

class OutputDirectoryDialog final : public QDialog {
public:
    enum class Mode { Project, OutputOnly };
    OutputDirectoryDialog(const AgentProject& project, Mode mode, IProjectSetup& setup,
                          AgentApp::BackgroundQueue& directoryChecks, QWidget* parent);
protected:
    bool event(QEvent* event) override;
private:
    quint64 revision_ = 0;
};
