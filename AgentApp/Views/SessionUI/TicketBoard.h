#pragma once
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

class TicketBoard final : public QWidget {
public:
    TicketBoard(IProjectModule&, ISessionModule&, ICollaborationModule&);
    void Refresh();
    std::function<void(const QString&, const QString&, qint64)> navigate;

private:
    IProjectModule& projects_;
    ISessionModule& sessions_;
    ICollaborationModule& tickets_;
    QGraphicsView* map_;
    QTextBrowser* list_;
    QLabel *title_, *crumb_;
    QStackedWidget* pages_;
    QPushButton *relations_, *all_, *chat_;
};
