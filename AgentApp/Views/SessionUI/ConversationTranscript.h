#pragma once
#include "IAgentHistory.h"
#include "ISessionModule.h"
#include "DeliverySummary.h"
#include "FollowTextBrowser.h"
#include <QHash>
#include <QPointer>
#include <QSet>
#include <QTextTable>
#include <functional>

struct ConversationDelivery {
    qint64 number = 0;
    int version = 0;
    QString thread, turn, title, status, snapshot;
    QStringList paths;
    DeliverySummary summary;
    QString inlineNote, workflow;
    bool blocked = false;
    QString outputOwner;
    int executionRevision = 0;
    bool operator==(const ConversationDelivery&) const = default;
};

class ConversationTranscript final : public FollowTextBrowser {
public:
    explicit ConversationTranscript(QWidget* parent=nullptr);
    void Display(const QString& session, const QString& thread, const AgentConversation& chat,
                 const QList<SessionDispatchReceipt>& receipts, const QSet<qint64>& ticketNumbers, const IAgentHistory& history,
                 const QSet<qint64>& blockedTickets = {}, const QList<ConversationDelivery>& deliveries = {},
                 const QString& projectRoot = {}, const QHash<QString,QStringList>& publishedFiles = {},
                 const QHash<QString,QString>& acceptanceFailures = {});
    void InvalidateThinking(const AgentTraceRef& actor);
    void ResumeLiveProgress();
    struct TurnProgress {
        QString currentTool, lastReceipt;
        bool processingReceipt=false, answering=false;
    };
    TurnProgress ProgressFor(const AgentTraceRef& turn, const IAgentHistory& history);
    std::function<void(const AgentTraceRef&)> openTrace;
    std::function<void(qint64,QString)> openTicket;
    std::function<void(const ConversationDelivery&, const QString&)> openReport;
    std::function<void(const QString&,const QString&)> openReplyDocument;

protected:
    void FitContents() override;
    void paintEvent(QPaintEvent* event) override;

private:
    struct Update {
        qint64 ms;
        QString text, source;
        qint64 ticket=0;
        bool operator==(const Update&) const = default;
    };
    struct Row {
        QString role, turn, text;
        QList<SessionDispatchReceipt::Ticket> tickets;
        QStringList warnings;
        bool folded=false, streaming=false;
        QList<Update> updates;
        bool openByDefault=false;
        QStringList blockedTickets;
        QList<ConversationDelivery> deliveries;
        qint64 reviewTicket=0;
        QStringList documents;
        bool partialReply=false;
        bool operator==(const Row&) const = default;
    };
    struct ParsedReply {
        QString text;
        QStringList paths;
        bool pathOnly=false;
    };
    struct DocumentLink {
        QString path, action;
    };
    struct Card {
        QPointer<QTextTable> table;
        int preferredWidth;
        QColor border;
        int column=0;
        qsizetype row=0;
    };
    static QList<Update> PublicUpdates(const QList<AgentTraceEvent>& events);
    void WriteThinking(QTextCursor& cursor, qsizetype index);
    bool RefreshThinking(qsizetype index);
    void WriteResults(QTextCursor& cursor, qsizetype index);
    void WriteReplyDocuments(QTextCursor& cursor, qsizetype index, bool expanded);
    void LinkTicketMentions(int start, int end, qsizetype row);
    void SetMargins();
    void FitCard(const Card& card);
    void BeginCard(QTextCursor& cursor, Qt::Alignment side, int width, const QColor& fill, const QColor& border);
    void DrawRow(QTextCursor& cursor,qsizetype index);
    void Redraw(qsizetype first,bool rebuild);
    QString session_, thread_, projectRoot_, tracePrefix_;
    QHash<QString,ParsedReply> parsedReplies_;
    QHash<QString,DocumentLink> documentLinks_;
    QList<Row> rows_;
    QSet<qint64> ticketNumbers_;
    QList<int> rowStarts_;
    QList<Card> cards_;
    QHash<QString,QList<Update>> thinking_;
    AgentTraceRef progressTurn_;
    TurnProgress progress_;
    QHash<QString,qint64> reviewTickets_;
    QHash<QString,bool> thinkingOpen_;
    QHash<QString,qsizetype> thinkingPageEnd_, pinnedProgress_;
    QSet<QString> toggledFolds_;
};
