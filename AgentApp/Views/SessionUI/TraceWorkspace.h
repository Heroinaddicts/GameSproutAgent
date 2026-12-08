#pragma once
#include "IAgentHistory.h"
#include "ICollaborationModule.h"
#include <QWidget>
#include <functional>

class QComboBox;
class QLabel;
class QSlider;
class QTextBrowser;

class TraceWorkspace final : public QWidget {
public:
    TraceWorkspace();
    void Display(IAgentHistory& history, const AgentTraceRef& actor, const QString& project, const QString& session, const QList<CollaborationRequest>& orders = {});
    std::function<void(qint64)> openTicket;
    std::function<void(const AgentTraceRef&)> chooseRound;
    std::function<void(const AgentTraceRef&, qint64)> replay;

private:
    void PaintTimeline();
    IAgentHistory* history_ = nullptr;
    AgentTraceRef actor_;
    QList<AgentTraceEvent> events_;
    QList<CollaborationRequest> orders_;
    QSet<qint64> expanded_;
    QLabel *crumb_, *title_, *badge_, *subtitle_, *clock_, *count_;
    QComboBox* rounds_;
    QSlider* cursor_;
    QTextBrowser* timeline_;
};
