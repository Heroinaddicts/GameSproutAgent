#pragma once
#include "IAgentHistory.h"
#include "ICollaborationModule.h"
#include "TracePresentation.h"
#include "CommandPresentation.h"
#include <QStringList>
#include <QTextCursor>
#include <QWidget>
#include <functional>

class QComboBox;
class QFrame;
class QLabel;
class QPushButton;
class QSlider;
class FollowTextBrowser;
class QTextTable;
class QTimer;
class ICodexHistoryPages;

class TraceWorkspace final : public QWidget {
public:
    TraceWorkspace(ICodexHistoryPages* nativePages, IApprovalModule& approvals);
    void RevealCommand(const QString& callId);
    void Deactivate();
    void Invalidate(const AgentTraceRef& ref);
    void InvalidateCommands() { commandsDirty_=true; }
    void RefreshAvailability();
    void Display(IAgentHistory& history, const AgentTraceRef& actor, const QString& project, const QString& session,
                 const AgentRunRecord& child, const QList<CollaborationRequest>& orders = {});
    std::function<void(qint64)> openTicket;
    std::function<void(const AgentTraceRef&)> chooseRound;
    std::function<void(const QString&, const QString&, std::function<void(const QString&)>)> loadEarlier;
    std::function<void(const AgentTraceRef&, qint64)> replay;

private:
    struct Row {
        QString time, icon, title, tag, text, html;
        CommandPresentation::Details command;
        qint64 sequence = 0, toggle = 0;
        bool expanded = false, commandExpanded = false, note = false, markdown = false;
        bool operator==(const Row&) const = default;
    };
    void ProjectThrough(int last);
    void PaintTimeline(bool scrollToLatest = true);
    void ShowPage(QList<Row> rows, bool scrollToLatest);
    void IndexCommands(const AgentRunRecord& child);
    bool eventFilter(QObject* watched,QEvent* event) override;
    void hideEvent(QHideEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void FitCommands();
    void FitBreadcrumb();
    QStringList breadcrumb_;
    void UpdateCount();
    void RefreshRunning();
    void RefreshRunningDetails();
    void RefreshElapsed();
    void LocateRunning();
    void RefreshTurns();
    void EarlierTurns();
    IAgentHistory* history_ = nullptr;
    ICodexHistoryPages* nativePages_;
    IApprovalModule& approvals_;
    QHash<QString,ProjectCommandRecord> commands_;
    QStringList recordOrder_, unpaired_;
    bool commandsDirty_=true;
    QStringList beforeTurns_;
    QSet<QString> pageTurns_;
    QString firstTurn_;
    quint64 loadGeneration_ = 0;
    QLabel* turnNotice_;
    bool hasEarlier_ = false, awaitingEarlier_ = false, turnsDirty_ = true, timelineDirty_ = true;
    AgentTraceRef actor_;
    QList<AgentTraceEvent> events_;
    int projectedThrough_ = -2, lastAnswer_ = -1;
    TracePresentation::Overview overview_;
    QList<int> visible_, commandStarts_;
    QHash<QString,int> starts_, results_;
    QString actorName_, actorStatus_;
    QList<CollaborationRequest> orders_;
    QSet<qint64> expanded_;
    QSet<QString> openCommands_, openOutputs_;
    QFrame* runningBar_;
    QComboBox* runningSelector_;
    QLabel *runningCount_, *runningElapsed_, *runningOutput_;
    QTimer* runningClock_;
    qint64 runningSince_ = 0;
    bool fittingPending_ = false;
    int headerWidth_ = 0;
    // Pages are presentation-only. The replay cursor still addresses the full turn.
    int pageStart_ = 0, pageEnd_ = 0, visibleCount_ = 0;
    qint64 pageAnchor_ = 0;
    QList<Row> shown_;
    QList<QTextCursor> rowStarts_;
    QList<QTextTable*> commandTables_;
    QString copyPrefix_;
    QPushButton *older_, *newer_, *latest_;
    QPushButton *earlierTurns_, *laterTurns_;
    QLabel *crumb_, *title_, *badge_, *subtitle_, *clock_, *count_;
    QComboBox* rounds_;
    QSlider* cursor_;
    FollowTextBrowser* timeline_;
};
