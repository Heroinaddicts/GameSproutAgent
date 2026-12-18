#pragma once
#include <QHash>
#include <QSet>
#include <QWidget>
#include <functional>
class IProjectModule;
class ISessionModule;
class ICollaborationModule;
class QGraphicsView;
class QLabel;
class QPushButton;
class QTextBrowser;
class QStackedWidget;
struct AgentCollaborationWork;

struct DispatchBlockerText {
    QString cause, guidance;
    bool current = false;
};
DispatchBlockerText dispatchBlockerText(const AgentCollaborationWork& work);

class TicketBoard final : public QWidget {
public:
    TicketBoard(IProjectModule&, ISessionModule&, ICollaborationModule&);
    void Refresh();
    void WorkChanged(const QString& owner, bool busy);
    std::function<void(const QString&, const QString&, qint64)> navigate;

private:
    using Blockers = QHash<QPair<qint64, int>, QString>;
    Blockers BlockedExecutions(const QString& owner) const;
    QHash<QString, Blockers> displayedBlockers_;
    QSet<QString> busyOwners_;
    IProjectModule& projects_;
    ISessionModule& sessions_;
    ICollaborationModule& tickets_;
    QGraphicsView* map_;
    QTextBrowser* list_;
    QString lanesHtml_;
    QLabel *title_, *crumb_;
    QStackedWidget* pages_;
    QPushButton *relations_, *all_, *chat_;
};
