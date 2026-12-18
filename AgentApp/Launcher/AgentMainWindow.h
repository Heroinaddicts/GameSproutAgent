#pragma once

#include <QHash>
#include <QMainWindow>

class QDockWidget;
class QMenu;

namespace AgentApp {

enum class AgentDockArea;
class AgentViewApi;

class AgentMainWindow final : public QMainWindow {
public:
    explicit AgentMainWindow(QWidget* parent = nullptr);
    ~AgentMainWindow() override;
    void MountWorkbench(AgentViewApi&);

    QDockWidget* AddDock(const char* id, QWidget* content, AgentDockArea area);
    void RemoveDock(QDockWidget* dock);
    bool SetCentralPage(const char* id, QWidget* content);
    void RemoveCentralPage(QWidget* content);

protected:
    void closeEvent(QCloseEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void UpdateTraceDocks();
    struct DockWidths { int navigation = 0, inspector = 0; };
    DockWidths ordinaryWidths_, customTraceWidths_;
    int traceLayoutWidth_ = 0;
    QMenu* viewMenu_;
    QHash<QString, QDockWidget*> docks_;
};

} // namespace AgentApp
