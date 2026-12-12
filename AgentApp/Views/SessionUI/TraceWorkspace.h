#pragma once
#include "IAgentHistory.h"
#include "ICollaborationModule.h"
#include <QWidget>
#include <functional>

class QComboBox;
class QLabel;
class QPushButton;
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
    struct Row {
        QString time, icon, title, tag, text, html;
        qint64 toggle = 0;
        bool expanded = false, note = false, markdown = false;
        bool operator==(const Row&) const = default;
    };
    void PaintTimeline(bool scrollToLatest = true);
    void ShowPage(QList<Row> rows, bool scrollToLatest);
    IAgentHistory* history_ = nullptr;
    AgentTraceRef actor_;
    QList<AgentTraceEvent> events_;
    QList<CollaborationRequest> orders_;
    QSet<qint64> expanded_;
    // Pages are presentation-only. The replay cursor still addresses the full turn.
    int pageStart_ = 0, pageEnd_ = 0, visibleCount_ = 0;
    bool followLatest_ = true;
    QList<Row> shown_;
    QPushButton *older_, *newer_, *latest_;
    QLabel *crumb_, *title_, *badge_, *subtitle_, *clock_, *count_;
    QComboBox* rounds_;
    QSlider* cursor_;
    QTextBrowser* timeline_;
};
