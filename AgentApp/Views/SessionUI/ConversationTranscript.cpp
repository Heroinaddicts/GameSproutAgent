#include "ConversationTranscript.h"
#include "CollaborationPresentation.h"
#include "ReplyDocuments.h"
#include "ToolReceiptPresentation.h"
#include "TracePresentation.h"
#include <QAbstractTextDocumentLayout>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QFontDatabase>
#include <QFontInfo>
#include <QMap>
#include <QPainter>
#include <QPainterPath>
#include <QPaintEvent>
#include <QRegularExpression>
#include <QScrollBar>
#include <QTextBlock>
#include <QTextBoundaryFinder>
#include <QTextFrame>
#include <QTextTable>
#include <QTextTableCellFormat>
#include <QUrl>
#include <QUuid>
#include <algorithm>
#include <utility>

namespace {
constexpr qsizetype ProgressPageSize=12;
QString receiptProgress(const AgentTraceEvent& start, const AgentTraceEvent& result) {
    const auto action = TracePresentation::toolAction(start).simplified();
    if (result.outcome=="error") return QStringLiteral("失败 · ") + action;
    // A request to stage a part is not proof that it was saved. Match the
    // structured acknowledgement to the original call before reporting it.
    const int part=start.toolTarget.value("part").toInt();
    if (part>0 && part<=DocumentLimits::MaxParts && start.toolTarget.value("final")==false && result.outcome=="ok") {
        const auto body=ToolReceiptPresentation::receiptBody(start,result);
        const auto receipt=QJsonDocument::fromJson(body.toUtf8()).object();
        const auto path=start.toolTarget.value("path").toString();
        if (!path.isEmpty() && receipt["path"]==path && receipt["ok"]==true && receipt["staged"]==true &&
            receipt["part"].toInt()==part && receipt["next_part"].toInt()==part+1)
            return QStringLiteral("第 %1 段已暂存 · ").arg(part) + path.section('/',-1).simplified();
        return QStringLiteral("分段回执待核对");
    }
    return QStringLiteral("已返回 · ") + action;
}

QTextCharFormat ink(const QColor& color,bool bold=false) {
    QTextCharFormat style;
    style.setForeground(color);
    if (bold) style.setFontWeight(QFont::DemiBold);
    return style;
}
void link(QTextCursor& cursor,const QString& caption,const QString& href,QTextCharFormat style=ink(QColor("#23654d"),true)) {
    style.setAnchor(true);
    style.setAnchorHref(href);
    style.setFontUnderline(true);
    cursor.insertText(caption,style);
}
QString preview(const QString& text) {
    auto lead=text.trimmed().section('\n',0,0).simplified();
    if (lead.size()>128) {
        QTextBoundaryFinder finder(QTextBoundaryFinder::Grapheme,lead);
        finder.setPosition(128);
        if (!finder.isAtBoundary()) finder.toPreviousBoundary();
        lead.truncate(finder.position());
    }
    return lead.size()<text.trimmed().size() ? lead+QStringLiteral("…") : lead;
}
QString key(const QString& role,const QString& turn,qsizetype index) {
    // Row numbers change when an earlier request or an async summary arrives.
    return role + (turn.isEmpty() ? "/row/"+QString::number(index) : "/turn/"+turn);
}

void prepareReplyMarkdown(QTextDocument* document,int start,int end,const QFontMetrics& measure,
                          qsizetype longestSourceLine,int& preferred) {
    QList<QPair<int,int>> ranges;
    for (auto block=document->findBlock(start); block.isValid() && block.position()<end; block=block.next()) {
        // Soft breaks can form a paragraph wider than any source line. Keep
        // the original sizing for short answers, lists and tables.
        if (block.length()-1>longestSourceLine && preferred<QWIDGETSIZE_MAX) {
            // Avoid shaping a very long paragraph just for sizing.
            if (block.length()>512) preferred=QWIDGETSIZE_MAX;
            else preferred=qMax(preferred,measure.horizontalAdvance(block.text())+32);
        }
        // Qt marks fenced code as unbreakable. Let long lines wrap in narrow bubbles.
        auto format=block.blockFormat();
        if (format.hasProperty(QTextFormat::BlockCodeLanguage) && format.nonBreakableLines()) {
            format.setNonBreakableLines(false);
            QTextCursor(block).setBlockFormat(format);
        }
        // Only the transcript may create document or replay actions. Keep captions.
        for (auto it=block.begin(); !it.atEnd(); ++it) {
            const auto fragment=it.fragment();
            const auto href=fragment.charFormat().anchorHref();
            if (href.isEmpty()) continue;
            const auto scheme=QUrl(href).scheme();
            if (scheme!="replydoc" && scheme!="trace") continue;
            const auto begin=qMax(start,fragment.position());
            const auto finish=qMin(end,fragment.position()+fragment.length());
            if (finish>begin) ranges.append({begin,finish});
        }
    }
    if (ranges.isEmpty()) return;
    QTextCharFormat plain;
    plain.setAnchor(false);
    plain.setAnchorHref({});
    plain.setFontUnderline(false);
    QTextCursor cursor(document);
    for (const auto& range : ranges) {
        cursor.setPosition(range.first);
        cursor.setPosition(range.second,QTextCursor::KeepAnchor);
        cursor.mergeCharFormat(plain);
    }
}

// A streamed line may end up in the middle of a Markdown paragraph. Only
// trust a unique match inside this reply, excluding its speaker heading.
int replyLinePosition(const QTextTable& table,const QString& line) {
    const auto cell=table.cellAt(0,0);
    const int end=cell.lastCursorPosition().position();
    int result=-1;
    for (auto block=cell.firstCursorPosition().block().next(); block.isValid() && block.position()<end; block=block.next()) {
        const auto text=block.text();
        const auto offset=text.indexOf(line);
        if (offset<0) continue;
        if (result>=0 || text.indexOf(line,offset+1)>=0) return -1;
        result=block.position()+int(offset+line.size()/2);
    }
    return result;
}

}

ConversationTranscript::ConversationTranscript(QWidget* parent) : FollowTextBrowser(parent) {
    setOpenLinks(false);
    setOpenExternalLinks(false);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    connect(this,&QTextBrowser::anchorClicked,this,[this](const QUrl& url) {
        if (url.scheme()=="trace") {
            const auto href=url.toString(QUrl::FullyEncoded);
            if (!openTrace || tracePrefix_.isEmpty() || !href.startsWith(tracePrefix_)) return;
            bool ok=false;
            const auto index=href.mid(tracePrefix_.size()).toInt(&ok);
            if (!ok || index<0 || index>=rows_.size() || href!=tracePrefix_+QString::number(index)) return;
            const auto& row=rows_.at(index);
            if (row.role=="user" && !row.turn.isEmpty() && !session_.isEmpty() && !thread_.isEmpty())
                openTrace({session_,thread_,row.turn,{}});
            return;
        }
        if (url.scheme()=="replydoc") {
            const auto item=documentLinks_.value(url.toString(QUrl::FullyEncoded));
            if (openReplyDocument && !item.path.isEmpty()) openReplyDocument(item.path,item.action);
            return;
        }
        const auto parts=url.path().split('/');
        if (url.scheme()=="report") {
            if (!openReport || parts.size()!=3) return;
            bool numberOk=false, versionOk=false, indexOk=false;
            const auto number=parts[0].toLongLong(&numberOk);
            const auto version=parts[1].toInt(&versionOk);
            const auto file=parts[2].toInt(&indexOk);
            const bool note=parts[2]=="note";
            if (!numberOk || !versionOk || (!note && (!indexOk || file<0))) return;
            for (const auto& row : std::as_const(rows_))
                for (const auto& delivery : row.deliveries) {
                    if (delivery.number!=number || delivery.version!=version) continue;
                    if (note && !delivery.inlineNote.isEmpty()) openReport(delivery,{});
                    else if (!note && file<delivery.paths.size()) openReport(delivery,delivery.paths[file]);
                    return;
                }
            return;
        }
        bool valid=false;
        const int index=parts.first().toInt(&valid);
        if (!valid || index<0 || index>=rows_.size()) return;
        const auto& row=rows_[index];
        if (url.scheme()=="order" && parts.size()==2) {
            const auto number=parts.last().toLongLong(&valid);
            if (valid && ticketNumbers_.contains(number) && openTicket) openTicket(number,row.turn);
            return;
        }
        if (url.scheme()=="thinking" && row.role=="thinking") {
            thinkingOpen_.insert(row.turn,!thinkingOpen_.value(row.turn,row.openByDefault));
        } else if (url.scheme()=="progress" && row.role=="thinking" && parts.size()==2) {
            const auto end=parts.last().toLongLong(&valid);
            if (!valid || end<=0 || end>row.updates.size()) return;
            pinnedProgress_.remove(row.turn);
            if (end==row.updates.size()) thinkingPageEnd_.remove(row.turn);
            else thinkingPageEnd_.insert(row.turn,end);
        } else if (url.scheme()=="fold" && row.folded) {
            const auto id=key(row.role,row.turn,index);
            if (!toggledFolds_.remove(id)) toggledFolds_.insert(id);
        } else return;
        const bool wasFollowing=Following();
        PauseFollowing();
        const auto guard=AdjustLayout();
        auto rowY=[&] {
            QTextCursor cursor(document());
            cursor.setPosition(rowStarts_[index]);
            return cursorRect(cursor).top();
        };
        const int desiredY=qMax(0,rowY());
        if (row.role!="thinking" || !RefreshThinking(index)) Redraw(0,true);
        verticalScrollBar()->setValue(verticalScrollBar()->value()+rowY()-desiredY);
        if (wasFollowing && verticalScrollBar()->value()==verticalScrollBar()->maximum()) FollowEnd();
    });
}
void ConversationTranscript::FitContents() {
    QTextCursor layout(document());
    layout.beginEditBlock();
    for (const auto& card : cards_) FitCard(card);
    layout.endEditBlock();
}
void ConversationTranscript::SetMargins() {
    auto* root=document()->rootFrame();
    auto format=root->frameFormat();
    // The session layout already insets the header, transcript and composer together.
    constexpr int margin=4;
    format.setLeftMargin(margin);
    format.setRightMargin(margin);
    format.setTopMargin(8);
    format.setBottomMargin(16);
    root->setFrameFormat(format);
}

void ConversationTranscript::FitCard(const Card& card) {
    if (!card.table) return;
    const auto root=document()->rootFrame()->frameFormat();
    const int lane=qMax(24,int(viewport()->width()-root.leftMargin()-root.rightMargin()-4));
    // Leave a clear opposite edge on desktop. In a narrow dock give the space back to the text.
    const int oppositeInset=qMin(lane/4,qMax(24,(lane-360)/3));
    const bool thinking=card.preferredWidth==0;
    const int width=thinking ? qRound(lane*2.0/3.0) : qMin(card.preferredWidth,lane-oppositeInset);
    const int tableWidth=card.column ? lane : width;
    auto fmt=card.table->format();
    QList<QTextLength> columns;
    if (card.column) columns.append(QTextLength(QTextLength::FixedLength,lane-width));
    columns.append(QTextLength(QTextLength::FixedLength,width));
    if (fmt.width().rawValue()==tableWidth && fmt.columnWidthConstraints()==columns) return;
    fmt.setWidth(tableWidth);
    fmt.setColumnWidthConstraints(columns);
    card.table->setFormat(fmt);
    if (thinking) {
        auto header=card.table->cellAt(0,0).firstCursorPosition();
        QTextOption::Tab end;
        end.position=qMax(12,width-28);
        end.type=QTextOption::RightTab;
        auto block=header.blockFormat();
        block.setTabPositions({end});
        header.setBlockFormat(block);
    }
}

void ConversationTranscript::BeginCard(QTextCursor& c,Qt::Alignment side,int width,const QColor& fill,const QColor& border) {
    QTextTableFormat format;
    format.setAlignment(Qt::AlignLeft);
    format.setBorder(0);
    format.setCellPadding(12);
    format.setCellSpacing(0);
    const int column=side==Qt::AlignRight ? 1 : 0;
    auto* table=c.insertTable(1,column+1,format);
    auto cell=table->cellAt(0,column);
    auto style=cell.format().toTableCellFormat();
    style.setBackground(fill);
    cell.setFormat(style);
    cards_.append({table,width,border,column,rowStarts_.size()-1});
    FitCard(cards_.last());
    c=cell.firstCursorPosition();
}

void ConversationTranscript::paintEvent(QPaintEvent* event) {
    QTextBrowser::paintEvent(event);
    QPainter painter(viewport());
    painter.setClipRegion(event->region());
    painter.setRenderHint(QPainter::Antialiasing);
    for (const auto& card : cards_) {
        if (!card.table) continue;
        const auto frame=document()->documentLayout()->frameBoundingRect(card.table);
        const auto cell=card.table->cellAt(0,card.column);
        const auto format=card.table->format();
        const auto padding=format.cellPadding();
        const auto origin=cursorRect(cell.firstCursorPosition()).topLeft()-QPointF(padding,padding);
        const QRectF bounds(origin,QSizeF(format.columnWidthConstraints().last().rawValue(),frame.height()));
        if (!bounds.intersects(event->rect())) continue;
        QPainterPath outline;
        outline.addRoundedRect(bounds.adjusted(.5,.5,-.5,-.5),9,9);
        QPainterPath exterior;
        exterior.addRect(bounds);
        painter.fillPath(exterior.subtracted(outline),palette().brush(QPalette::Base));
        painter.setPen(card.border);
        painter.setBrush(Qt::NoBrush);
        painter.drawPath(outline);
    }
}

QList<ConversationTranscript::Update> ConversationTranscript::PublicUpdates(const QList<AgentTraceEvent>& events) {
    QList<Update> result;
    for (const auto& e : events) {
        QString label;
        if (e.kind=="summary") label=QStringLiteral("公开摘要");
        else if (e.kind=="plan") label=QStringLiteral("执行计划");
        else if (e.kind=="progress" || e.kind=="work-note") label=QStringLiteral("执行进展");
        else if (e.kind=="receipt") label=QStringLiteral("子任务回执");
        else if (e.kind=="tool-result" && e.ticket>0 && e.outcome=="ok" && (e.action=="create" || e.action=="reopen")) {
            const auto verb=e.action=="create" ? QStringLiteral("已派单") : QStringLiteral("已重开");
            result.append({e.observedMs,QStringLiteral("%1 · 工单 #%2").arg(verb).arg(e.ticket),QStringLiteral("派单记录"),e.ticket});
            continue;
        } else continue;
        if (!e.text.trimmed().isEmpty()) result.append({e.observedMs,e.text,label});
    }
    return result;
}

void ConversationTranscript::InvalidateThinking(const AgentTraceRef& ref) {
    if (ref==progressTurn_) progressTurn_={};
    if (ref.sessionId==session_ && ref.parentThreadId==thread_ && ref.taskId.isEmpty()) {
        thinking_.remove(ref.parentTurnId);
        reviewTickets_.remove(ref.parentTurnId);
    }
}

void ConversationTranscript::ResumeLiveProgress() {
    if (pinnedProgress_.isEmpty()) return;
    const auto guard=AdjustLayout();
    const auto pinned=std::exchange(pinnedProgress_,{});
    for (qsizetype i=0;i<rows_.size();++i)
        if (rows_.at(i).role=="thinking" && pinned.contains(rows_.at(i).turn)) RefreshThinking(i);
    verticalScrollBar()->setValue(verticalScrollBar()->maximum());
}

ConversationTranscript::TurnProgress ConversationTranscript::ProgressFor(const AgentTraceRef& turn,
                                                                       const IAgentHistory& history) {
    if (turn.sessionId!=session_ || turn.parentThreadId!=thread_ || turn.parentTurnId.isEmpty() ||
        !turn.taskId.isEmpty()) return {};
    if (turn==progressTurn_) return progress_;
    progressTurn_=turn;
    progress_={};
    // Share one main-actor projection with Thinking. Never put tool bodies
    // in a message, or keep the full timeline between display refreshes.
    const auto events=history.DisplayTimeline(turn);
    thinking_.insert(turn.parentTurnId,PublicUpdates(events));
    QHash<QString,const AgentTraceEvent*> pending;
    const AgentTraceEvent *lastStart=nullptr, *lastResult=nullptr;
    for (const auto& e : events) {
        if (e.kind=="tool-start") pending.insert(e.itemId,&e);
        else if (e.kind=="tool-result") {
            lastStart=pending.take(e.itemId);
            lastResult=&e;
        } else if (e.kind=="receipt") {
            lastStart=nullptr;
            lastResult=&e;
        }
    }
    const AgentTraceEvent* current=nullptr;
    for (const auto* start : std::as_const(pending))
        if (!current || current->sequence<start->sequence) current=start;
    if (current) progress_.currentTool=TracePresentation::toolAction(*current).simplified();
    if (lastResult) {
        progress_.processingReceipt=lastResult==&events.constLast();
        if (lastStart) progress_.lastReceipt=receiptProgress(*lastStart,*lastResult);
        else if (lastResult->kind=="receipt") progress_.lastReceipt=QStringLiteral("已收到子任务回执");
    }
    progress_.answering=!events.isEmpty() && events.constLast().kind=="answer";
    return progress_;
}

void ConversationTranscript::Display(const QString& session,const QString& thread,const AgentConversation& chat,
                                     const QList<SessionDispatchReceipt>& receipts,const QSet<qint64>& ticketNumbers,
                                     const IAgentHistory& history, const QSet<qint64>& blockedTickets,
                                     const QList<ConversationDelivery>& deliveries,
                                     const QString& projectRoot, const QHash<QString,QStringList>& publishedFiles,
                                     const QHash<QString,QString>& acceptanceFailures) {
    const bool switched=session_!=session || thread_!=thread || projectRoot_!=projectRoot;
    const bool reuse=!switched && ticketNumbers_==ticketNumbers;
    ticketNumbers_=ticketNumbers;
    if (switched) {
        // The first acknowledgement may assign a thread to an already open
        // session. It must not override scrolling since submission.
        if (session_!=session || projectRoot_!=projectRoot || !thread_.isEmpty()) FollowEnd();
        session_=session;
        thread_=thread;
        projectRoot_=projectRoot;
        parsedReplies_.clear();
        toggledFolds_.clear();
        thinking_.clear();
        progressTurn_={};
        progress_={};
        thinkingOpen_.clear();
        thinkingPageEnd_.clear();
        pinnedProgress_.clear();
        reviewTickets_.clear();
    }
    QHash<QString,QList<SessionDispatchReceipt::Ticket>> confirmed;
    for (const auto& receipt : receipts)
        if (receipt.afterMessage>=0 && receipt.afterMessage<chat.messages.size() && !receipt.tickets.isEmpty())
            confirmed[chat.messages[receipt.afterMessage].turnId].append(receipt.tickets);
    QSet<QString> attached;
    QHash<qsizetype,const SessionDispatchReceipt*> after;
    for (const auto& receipt : receipts)
        if (!receipt.tickets.isEmpty() || !receipt.unconfirmedRecipients.isEmpty()) after.insert(receipt.afterMessage,&receipt);
    // The current session error clears on send. A failed turn's partial reply
    // must still be distinct from a final answer on later pages and redraws.
    QSet<QString> failedTurns;
    QHash<QString,qsizetype> verdictAfter;
    for (qsizetype i=0;i<chat.messages.size();++i) {
        const auto& message=chat.messages.at(i);
        if (acceptanceFailures.contains(message.turnId)) verdictAfter.insert(message.turnId,i);
        if (message.role=="turn_failure" && !message.turnId.isEmpty() && !acceptanceFailures.contains(message.turnId))
            failedTurns.insert(message.turnId);
    }
    QList<Row> next;
    QHash<QString,QList<ConversationDelivery>> byRequest;
    QSet<qint64> resultTickets;
    for (const auto& delivery : deliveries) {
        if (delivery.thread!=thread || delivery.turn.isEmpty()) continue;
        auto& group = byRequest[delivery.turn];
        group.append(delivery);
        group.last().blocked = blockedTickets.contains(delivery.number);
        resultTickets.insert(delivery.number);
    }
    // Keep the result at the end of its human request, after any automatic review messages.
    QString requestTurn;
    QStringList mentionedFiles;
    bool hasRequest=false;
    const auto finishRequest=[&] {
        // A published file remains available even if the model only says
        // "done". Combine the receipt with any other files in the final reply.
        auto files=publishedFiles.value(requestTurn);
        if (files.isEmpty()) files=mentionedFiles;
        else {
            for (const auto& path : std::as_const(mentionedFiles)) {
#ifdef Q_OS_WIN
                if (files.contains(path,Qt::CaseInsensitive)) continue;
#else
                if (files.contains(path)) continue;
#endif
                files.append(path);
            }
        }
        mentionedFiles.clear();
        if (!files.isEmpty() && !(chat.busy && chat.lastTurnId==requestTurn)) {
            Row documents{"replydocs",requestTurn};
            documents.folded=files.size()>1;
            documents.documents=std::move(files);
            next.append(std::move(documents));
        }
        auto results=byRequest.take(requestTurn);
        if (results.isEmpty()) return;
        Row card{"results",requestTurn};
        card.deliveries=std::move(results);
        next.append(std::move(card));
    };
    for (qsizetype i=0;i<chat.messages.size();) {
        const auto& first=chat.messages[i];
        // A direct task's native answer and its host verdict have different
        // sources. Show one verdict on both the live and the restored turn.
        if (first.role=="turn_failure" && acceptanceFailures.contains(first.turnId)) {
            if (verdictAfter.value(first.turnId)==i)
                next.append({"acceptance_failure",first.turnId,acceptanceFailures.value(first.turnId)});
            ++i;
            continue;
        }
        if (first.role=="user") hasRequest=true;
        if (first.role=="user" && first.turnId!=requestTurn) {
            finishRequest();
            requestTurn=first.turnId;
        }
        auto last=i;
        if (first.role=="assistant" && !first.turnId.isEmpty()) {
            while (last+1<chat.messages.size() && chat.messages[last+1].role=="assistant" &&
                   chat.messages[last+1].turnId==first.turnId) ++last;
        }
        const bool stream=chat.busy && last+1==chat.messages.size() && first.role=="assistant" &&
            (chat.lastTurnId.isEmpty() || chat.lastTurnId==first.turnId);
        if (!stream && first.role=="assistant" && first.turnId!=requestTurn && !first.turnId.isEmpty() && !resultTickets.isEmpty()) {
            if (!reviewTickets_.contains(first.turnId)) {
                const auto events=history.DisplayTimeline({session,thread,first.turnId,{}});
                const auto assigned=!events.isEmpty() && events.first().kind=="state" && events.first().itemId=="running"
                                  ? events.first().ticket : 0;
                reviewTickets_.insert(first.turnId,assigned);
            }
            const auto ticket=reviewTickets_.value(first.turnId);
            if (resultTickets.contains(ticket)) {
                QStringList notes;
                for (auto j=i;j<=last;++j) notes.append(chat.messages[j].text);
                Row progress{"progress",first.turnId,notes.join("\n\n"),{},{},true};
                progress.reviewTicket=ticket;
                next.append(std::move(progress));
                i=last+1;
                continue;
            }
        }
        if (last>i) {
            QStringList earlier;
            for (auto j=i;j<last;++j) earlier.append(chat.messages[j].text);
            next.append({"progress",first.turnId,earlier.join("\n\n"),{},{},true});
        }
        const auto& final=chat.messages[last];
        const auto* receipt=after.value(last);
        const bool fold=!stream && (final.role=="user" || (final.role=="assistant" && receipt)) &&
                        (final.text.size()>260 || final.text.count('\n')>7);
        next.append({final.role, final.turnId, final.text, {},{}, fold,stream});
        next.last().partialReply=final.role=="assistant" && failedTurns.contains(final.turnId);
        // The host binds both creation and reopening receipts to their actual
        // thread and turn. Never attach a blocked order to a newer reply.
        if (!stream && final.role == "assistant" && !blockedTickets.isEmpty()) {
            for (const auto& ticket : confirmed.value(final.turnId))
                if (blockedTickets.contains(ticket.number))
                    next.last().blockedTickets.append(QStringLiteral("#%1").arg(ticket.number));
        }
        // A host-dispatched turn has no matching human input. Its reports belong
        // to the versioned result card, not the live files mentioned in prose.
        const bool latestReply=chat.lastTurnId.isEmpty() ? last+1==chat.messages.size() : final.turnId==chat.lastTurnId;
        if (final.role=="assistant" && !stream && !next.last().partialReply && !acceptanceFailures.contains(final.turnId) &&
            hasRequest && final.turnId==requestTurn &&
            !receipt && !byRequest.contains(requestTurn) && next.last().blockedTickets.isEmpty() &&
            !(latestReply && (chat.interrupted || !chat.error.isEmpty())) && !session.isEmpty() && !projectRoot.isEmpty()) {
            // Cache both hits and misses by turn, even when paging changes
            // message positions. Replaced replies still have to match the text.
            auto& parsed=parsedReplies_[final.turnId];
            if (parsed.text!=final.text) {
                parsed={final.text,ReplyDocumentPaths(final.text,projectRoot)};
                parsed.pathOnly=parsed.paths.size()==1 && IsReplyDocumentOnly(final.text,parsed.paths.first());
            }
            if (!parsed.paths.isEmpty()) {
                // A path-only receipt is the attachment. Keep the original message
                // in the session, but don't draw a second, non-interactive bubble.
                if (parsed.pathOnly) next.removeLast();
                mentionedFiles=parsed.paths;
            }
        }
        if (final.role=="user" && !final.turnId.isEmpty() && !attached.contains(final.turnId)) {
            attached.insert(final.turnId);
            if (chat.busy && chat.canInterrupt && chat.lastTurnId==final.turnId)
                ProgressFor({session,thread,final.turnId,{}},history);
            else if (!thinking_.contains(final.turnId))
                thinking_.insert(final.turnId,PublicUpdates(history.DisplayTimeline({session,thread,final.turnId,{}})));
            auto updates=thinking_.value(final.turnId);
            for (const auto& ticket : confirmed.value(final.turnId)) {
                if (std::any_of(updates.cbegin(),updates.cend(),[&](const Update& u){return u.ticket==ticket.number;})) continue;
                const auto verb=ticket.action=="reopen" ? QStringLiteral("已重开") : QStringLiteral("已派单");
                updates.append({0,QStringLiteral("%1 · 工单 #%2 · %3").arg(verb).arg(ticket.number).arg(ticket.recipient),
                                QStringLiteral("派单记录"),ticket.number});
            }
            const bool latest=chat.lastTurnId==final.turnId || (chat.lastTurnId.isEmpty() && chat.messages.last().turnId==final.turnId);
            if (!updates.isEmpty() || (latest && chat.busy && chat.canInterrupt)) {
                Row card{"thinking",final.turnId,{}};
                card.updates=std::move(updates);
                card.openByDefault=latest;
                next.append(std::move(card));
            }
        }
        if (receipt) next.append({"receipt",final.turnId,{},receipt->tickets,receipt->unconfirmedRecipients});
        if (verdictAfter.value(final.turnId,-1)==last)
            next.append({"acceptance_failure",final.turnId,acceptanceFailures.value(final.turnId)});
        i=last+1;
    }
    finishRequest();

    qsizetype common=0;
    if (reuse) {
        while (common<rows_.size() && common<next.size() && rows_[common]==next[common]) ++common;
        if (common==rows_.size() && common==next.size()) return;
    }
    const auto guard=AdjustLayout();
    const bool delta=reuse && common+1==rows_.size() && next.size()==rows_.size() &&
                     !cards_.isEmpty() && cards_.last().table && rows_.last().streaming && next.last().streaming && next.last().turn==rows_.last().turn &&
                     next.last().text.startsWith(rows_.last().text);
    if (delta) {
        auto cursor=cards_.last().table->cellAt(0,0).lastCursorPosition();
        cursor.insertText(next.last().text.mid(rows_.last().text.size()));
        if (Following()) verticalScrollBar()->setValue(verticalScrollBar()->maximum());
    }
    const bool updatingCard=reuse && common<rows_.size() && rows_.size()==next.size() &&
                            rows_.at(common).role=="thinking" && next.at(common).role=="thinking" &&
                            rows_.at(common).turn==next.at(common).turn &&
                            std::equal(rows_.cbegin()+common+1,rows_.cend(),next.cbegin()+common+1);
    // Preserve the first visible card when older summaries arrive or the
    // latest page advances. A raw scrollbar offset would jump by a whole card.
    qsizetype anchor=-1;
    int anchorY=0;
    qsizetype replyRow=-1;
    QString readingLine;
    int readingY=0;
    const auto rowTop=[this](qsizetype index) {
        QTextCursor cursor(document());
        cursor.setPosition(rowStarts_.at(index));
        return cursorRect(cursor).top();
    };
    if (!Following() && !switched && !delta && !rowStarts_.isEmpty()) {
        // A fixed scrollbar alone does not pin the text inside a rolling
        // progress card. Keep its first visible page until following resumes.
        for (const auto& old : std::as_const(rows_)) {
            if (old.role!="thinking" || !thinkingOpen_.value(old.turn,old.openByDefault) ||
                thinkingPageEnd_.contains(old.turn) || pinnedProgress_.contains(old.turn)) continue;
            const auto end=qMax(ProgressPageSize,old.updates.size());
            if (thinking_.value(old.turn).size()>end) pinnedProgress_.insert(old.turn,end);
        }
        const auto rowAt=[this](int position) {
            return std::upper_bound(rowStarts_.cbegin(),rowStarts_.cend(),position)-rowStarts_.cbegin()-1;
        };
        const auto top=rowAt(cursorForPosition(QPoint(viewport()->width()/2,1)).position());
        if (top>=0 && top<rows_.size() && !rows_.at(top).turn.isEmpty()) {
            const auto& old=rows_.at(top);
            const auto it=std::find_if(next.cbegin(),next.cend(),[&](const auto& row) {
                return row.turn==old.turn && row.role==old.role;
            });
            if (it!=next.cend()) {
                anchor=it-next.cbegin();
                anchorY=rowTop(top);
            }
        }
        // The card top alone cannot preserve a reader's place across the
        // plain-text to Markdown reflow. Keep one visible line for this redraw.
        auto reading=cursorForPosition(viewport()->rect().center());
        const auto middle=rowAt(reading.position());
        if (middle>=0 && middle<rows_.size() && rows_.at(middle).streaming && !rows_.at(middle).turn.isEmpty()) {
            const auto& old=rows_.at(middle);
            const auto it=std::find_if(next.cbegin(),next.cend(),[&](const auto& row) {
                return !row.streaming && row.role==old.role && row.turn==old.turn;
            });
            const auto* table=reading.currentTable();
            if (it!=next.cend() && table && reading.block()!=table->cellAt(0,0).firstCursorPosition().block()) {
                readingY=cursorRect(reading).top();
                reading.select(QTextCursor::LineUnderCursor);
                readingLine=reading.selectedText().trimmed().left(96);
                replyRow=it-next.cbegin();
            }
        }
    }
    const auto restoreAnchor=[&] {
        if (!readingLine.isEmpty()) {
            const auto card=std::find_if(cards_.crbegin(),cards_.crend(),[&](const auto& item){return item.row==replyRow;});
            if (card!=cards_.crend() && card->table) {
                const int position=replyLinePosition(*card->table,readingLine);
                if (position>=0) {
                    QTextCursor cursor(document());
                    cursor.setPosition(position);
                    verticalScrollBar()->setValue(verticalScrollBar()->value()+cursorRect(cursor).top()-readingY);
                    return;
                }
            }
        }
        if (anchor>=0 && anchor<rowStarts_.size())
            verticalScrollBar()->setValue(verticalScrollBar()->value()+rowTop(anchor)-anchorY);
    };
    if (updatingCard) {
        rows_[common]=next.at(common);
        const auto previous=verticalScrollBar()->value();
        if (RefreshThinking(common)) {
            verticalScrollBar()->setValue(Following() ? verticalScrollBar()->maximum() : previous);
            restoreAnchor();
            return;
        }
    }
    const bool rebuild=!reuse || common<rows_.size();
    rows_=std::move(next);
    if (!delta) Redraw(common,rebuild);
    restoreAnchor();
}

void ConversationTranscript::Redraw(qsizetype first,bool rebuild) {
    const auto previous=verticalScrollBar()->value();
    if (rebuild) { documentLinks_.clear(); cards_.clear(); clear(); SetMargins(); rowStarts_.clear(); first=0; }
    if (!first) tracePrefix_="trace:"+QUuid::createUuid().toString(QUuid::Id128)+'/';
    QTextCursor cursor(document());
    cursor.movePosition(QTextCursor::End);
    cursor.beginEditBlock();
    for (auto i=first;i<rows_.size();++i) DrawRow(cursor,i);
    cursor.endEditBlock();
    verticalScrollBar()->setValue(Following() ? verticalScrollBar()->maximum() : previous);
}

void ConversationTranscript::LinkTicketMentions(int start,int end,qsizetype row) {
    if (start>=end || ticketNumbers_.isEmpty()) return;
    static const QRegularExpression mentions(QStringLiteral(
        R"((?:https?://\S+|\x60+[^\x60\n]*\x60+)(*SKIP)(*F)|(?:(?:工单|原单|新单|旧单)\h*|(?<![A-Za-z0-9_/#=]))[#＃]([1-9][0-9]*)(?![A-Za-z0-9_]))"));
    static const auto codeFamilies=QFontDatabase::systemFont(QFontDatabase::FixedFont).families();
    for (auto block=document()->findBlock(start); block.isValid() && block.position()<end; block=block.next()) {
        if (block.blockFormat().hasProperty(QTextFormat::BlockCodeLanguage)) continue;
        const auto text=block.text();
        const int offset=block.position();
        auto matches=mentions.globalMatch(text,qMax(0,start-offset));
        while (matches.hasNext()) {
            const auto match=matches.next();
            if (offset+match.capturedEnd()>end) break;
            const auto number=match.capturedView(1).toLongLong();
            if (!ticketNumbers_.contains(number)) continue;
            QTextCursor cursor(document());
            cursor.setPosition(offset+match.capturedStart(1)+1);
            const auto format=cursor.charFormat();
            if (format.isAnchor() || format.fontFixedPitch() || format.fontFamilies().toStringList()==codeFamilies) continue;
            cursor.setPosition(offset+match.capturedStart());
            cursor.setPosition(offset+match.capturedEnd(),QTextCursor::KeepAnchor);
            auto style=ink(QColor("#23654d"));
            style.setAnchor(true);
            style.setAnchorHref(QStringLiteral("order:%1/%2").arg(row).arg(number));
            style.setFontUnderline(true);
            style.setToolTip(QStringLiteral("查看工单 #%1").arg(number));
            cursor.mergeCharFormat(style);
        }
    }
}

bool ConversationTranscript::RefreshThinking(qsizetype index) {
    const auto card=std::find_if(cards_.crbegin(),cards_.crend(),[&](const auto& item){return item.row==index;});
    if (card==cards_.crend() || !card->table) return false;
    const auto before=document()->characterCount();
    auto cell=card->table->cellAt(0,0);
    auto cursor=cell.firstCursorPosition();
    const auto header=cursor.blockFormat();
    cursor.beginEditBlock();
    cursor.setPosition(cell.lastCursorPosition().position(),QTextCursor::KeepAnchor);
    cursor.removeSelectedText();
    cursor.setBlockFormat(header);
    WriteThinking(cursor,index);
    cursor.endEditBlock();
    const auto shift=document()->characterCount()-before;
    for (auto j=index+1; j<rowStarts_.size(); ++j) rowStarts_[j]+=shift;
    return true;
}

void ConversationTranscript::WriteThinking(QTextCursor& c,qsizetype i) {
    const auto& row=rows_[i];
    const bool open=thinkingOpen_.value(row.turn,row.openByDefault);
    auto disclosure=ink(QColor("#42594a"),true);
    disclosure.setAnchor(true);
    disclosure.setAnchorHref(QStringLiteral("thinking:%1").arg(i));
    QTextImageFormat pulse;
    pulse.setName(QStringLiteral(":/workbench/pulse.svg"));
    pulse.setWidth(15);
    pulse.setHeight(15);
    pulse.setVerticalAlignment(QTextCharFormat::AlignMiddle);
    c.insertImage(pulse);
    c.insertText(QStringLiteral("  Thinking · 思考摘要"),disclosure);
    auto count=disclosure;
    count.setFontWeight(QFont::Normal);
    c.insertText(QStringLiteral("     %1 条进展").arg(row.updates.size()),count);
    c.insertText(open ? QStringLiteral("\t⌄") : QStringLiteral("\t›"),disclosure);
    if (open && row.updates.isEmpty()) {
        c.insertBlock();
        c.insertText(QStringLiteral("等待公开进展…"),ink(QColor("#647167")));
    }
    if (!open) return;
    const auto countAll=row.updates.size();
    const auto end=qMin(countAll,thinkingPageEnd_.value(row.turn,pinnedProgress_.value(row.turn,countAll)));
    const auto startIndex=qMax<qsizetype>(0,end-ProgressPageSize);
    if (countAll>ProgressPageSize) {
        QTextBlockFormat nav;
        nav.setTopMargin(6);
        c.insertBlock(nav);
        c.insertText(QStringLiteral("第 %1–%2 条    ").arg(startIndex+1).arg(end),ink(QColor("#657468")));
        const auto jump=[&](const QString& caption,qsizetype target) {
            link(c,caption,QStringLiteral("progress:%1/%2").arg(i).arg(target));
            c.insertText("    ",QTextCharFormat{});
        };
        if (startIndex>0) jump(QStringLiteral("更早进展"),startIndex);
        if (end+ProgressPageSize<countAll) jump(QStringLiteral("下一页"),end+ProgressPageSize);
        if (end<countAll) jump(QStringLiteral("最新进展"),countAll);
    }
    for (auto n=startIndex; n<end; ++n) {
        const auto& update=row.updates.at(n);
        QTextBlockFormat line;
        line.setTopMargin(6);
        c.insertBlock(line);
        if (update.ms>0) {
            const auto time=QDateTime::fromMSecsSinceEpoch(update.ms).toString("HH:mm");
            c.insertText(time+"    ",ink(QColor("#637268")));
        }
        c.insertText(QStringLiteral("主 Agent · "),ink(QColor("#36543e"),true));
        const int start=c.position();
        c.insertText(update.text,ink(QColor("#37493e")));
        LinkTicketMentions(start,c.position(),i);
        c.insertText("    ",QTextCharFormat{});
        if (update.ticket) link(c,update.source,QStringLiteral("order:%1/%2").arg(i).arg(update.ticket));
        else c.insertText(update.source,ink(QColor("#657468")));
    }
}

void ConversationTranscript::WriteResults(QTextCursor& c,qsizetype index) {
    const auto& deliveries=rows_[index].deliveries;
    const auto signedCount=std::count_if(deliveries.cbegin(),deliveries.cend(),[](const auto& d){ return d.status=="signed"; });
    const auto green=ink(QColor("#205940"),true);
    const auto muted=ink(QColor("#54685d"));
    const auto prose=ink(QColor("#22332f"));
    BeginCard(c,Qt::AlignLeft,890,QColor("#f4f8f2"),QColor("#c6d8c4"));
    auto title=green;
    title.setFontPointSize(QFontInfo(document()->defaultFont()).pointSizeF()+2);
    c.insertText(QStringLiteral("任务结果"),title);
    c.insertText(QStringLiteral("    工单已签收 %1/%2　目标验收见“项目需求”").arg(signedCount).arg(deliveries.size()),muted);
    QTextBlockFormat heading;
    heading.setTopMargin(10);
    QTextBlockFormat body;
    body.setTopMargin(4);
    body.setLineHeight(135,QTextBlockFormat::ProportionalHeight);
    for (const auto& d : deliveries) {
        c.insertBlock(heading,green);
        link(c,QStringLiteral("工单 #%1").arg(d.number),QStringLiteral("order:%1/%2").arg(index).arg(d.number));
        c.insertText(QStringLiteral("  %1").arg(d.title),green);
        const auto status = d.status == "signed" ? QStringLiteral("本单已签收")
                          : d.status == "delivered" ? QStringLiteral("已交付 · 待签收")
                          : CollaborationPresentation::state(d.status);
        c.insertText(QStringLiteral("    ")+status,muted);
        if (d.blocked) c.insertText(QStringLiteral(" · 执行受阻"),ink(QColor("#994218"),true));
        if (!d.workflow.isEmpty()) c.insertText(QStringLiteral(" · ")+d.workflow,muted);
        if (!d.version) continue;
        if (d.status=="returned" || d.status=="withdrawn") {
            c.insertBlock(body,muted);
            c.insertText(QStringLiteral("上次交付 R%1").arg(d.version));
        }
        if (!d.summary.conclusions.isEmpty()) {
            c.insertBlock(body,prose);
            c.insertText(QStringLiteral("主要结论  "),green);
            c.insertText(d.summary.conclusions,prose);
        }
        if (!d.summary.verification.isEmpty()) {
            c.insertBlock(body,prose);
            c.insertText(QStringLiteral("验证与限制  "),green);
            c.insertText(d.summary.verification,prose);
        } else if (!d.paths.isEmpty()) {
            c.insertBlock(body,muted);
            c.insertText(QStringLiteral("本轮验证情况请查阅交付原文。"));
        }
        for (qsizetype n=0;n<d.paths.size();++n) {
            const auto& path=d.paths[n];
            const auto markdown=path.endsWith(".md",Qt::CaseInsensitive) || path.endsWith(".markdown",Qt::CaseInsensitive);
            c.insertBlock(body,prose);
            const auto location = d.summary.outputPaths.value(path);
            link(c,(markdown ? QStringLiteral("打开报告") : QStringLiteral("打开附件"))+QStringLiteral("  ·  ")+
                     (location.isEmpty() ? path : location),
                 QStringLiteral("report:%1/%2/%3").arg(d.number).arg(d.version).arg(n));
            c.insertText((location.isEmpty() ? QStringLiteral("    R%1") : QStringLiteral("    快照 R%1")).arg(d.version),muted);
        }
        if (!d.inlineNote.isEmpty()) {
            c.insertBlock(body,prose);
            link(c,QStringLiteral("查看完整交付说明"),QStringLiteral("report:%1/%2/note").arg(d.number).arg(d.version));
            c.insertText(QStringLiteral("    R%1").arg(d.version),muted);
        }
    }
    c.movePosition(QTextCursor::End);
}

void ConversationTranscript::WriteReplyDocuments(QTextCursor& c,qsizetype index,bool expanded) {
    const auto& paths=rows_.at(index).documents;
    const auto accent=ink(QColor("#205940"),true);
    const auto muted=ink(QColor("#54685d"));
    const auto action=ink(QColor("#27664e"));
    auto title=accent;
    title.setFontPointSize(QFontInfo(document()->defaultFont()).pointSizeF()+2);
    const auto href=[this](const QString& path,const QString& operation) {
        const auto id="replydoc:"+operation+'/'+QUuid::createUuid().toString(QUuid::Id128);
        documentLinks_.insert(id,DocumentLink{path,operation});
        return id;
    };
    const auto buttons=[&](const QString& path,const QString& open,bool includeFolder) {
        const auto gap=[&]{ c.insertText(QStringLiteral("     "),muted); };
        link(c,QStringLiteral("打开文件"),open,accent);
        if (includeFolder) {
            gap();
            link(c,QStringLiteral("打开文件夹"),href(path,"folder"),action);
        }
        gap();
        link(c,QStringLiteral("复制路径"),href(path,"copy"),action);
        if (IsReplyTextDocument(path)) {
            gap();
            link(c,QStringLiteral("预览"),href(path,"preview"),action);
        }
    };
    if (paths.size()==1) {
        const auto& path=paths.first();
        const auto filename=path.section('/',-1);
        const auto directory=QDir::toNativeSeparators(QFileInfo(path).path());
        const auto open=href(path,"open");
        const auto font=document()->defaultFont();
        const QFontMetrics metrics(font,viewport());
        const int preferred=qBound(360,qMax(metrics.horizontalAdvance(filename)+84,
                                            metrics.horizontalAdvance(directory)+40),660);
        BeginCard(c,Qt::AlignLeft,preferred,QColor("#eff7f2"),QColor("#bbd8c9"));
        title.setToolTip(QDir::toNativeSeparators(path));
        link(c,filename,open,title);
        QTextBlockFormat line;
        line.setTopMargin(5);
        c.insertBlock(line,muted);
        c.insertText(directory,muted);
        line.setTopMargin(10);
        c.insertBlock(line,action);
        buttons(path,open,true);
        c.movePosition(QTextCursor::End);
        return;
    }
    BeginCard(c,Qt::AlignLeft,890,QColor("#eff7f2"),QColor("#bbd8c9"));
    c.insertText(QStringLiteral("相关文件 · %1").arg(paths.size()),title);
    c.insertText(QStringLiteral("    "),muted);
    link(c,expanded ? QStringLiteral("收起") : QStringLiteral("展开"),"fold:"+QString::number(index),action);
    if (expanded) {
        QMap<QString,QStringList> groups;
        for (const auto& path : paths) {
            const auto slash=path.lastIndexOf('/');
            const bool root=slash==0 || (slash==2 && path.at(1)==':');
            groups[path.left(root ? slash+1 : slash)].append(path);
        }
        QTextBlockFormat directory;
        directory.setTopMargin(10);
        QTextBlockFormat file;
        file.setTopMargin(5);
        file.setLineHeight(130,QTextBlockFormat::ProportionalHeight);
        QTextOption::Tab actions;
        actions.type=QTextOption::LeftTab;
        actions.position=220;
        file.setTabPositions({actions});
        auto name=accent;
        name.setFontPointSize(QFontInfo(document()->defaultFont()).pointSizeF()+1);
        for (auto it=groups.cbegin(); it!=groups.cend(); ++it) {
            c.insertBlock(directory,muted);
            link(c,QStringLiteral("打开文件夹"),href(it.value().first(),"folder"),action);
            c.insertText(QStringLiteral("    ")+QDir::toNativeSeparators(it.key()),muted);
            for (const auto& path : it.value()) {
                c.insertBlock(file,name);
                const auto filename=path.section('/',-1);
                const auto open=href(path,"open");
                name.setToolTip(QDir::toNativeSeparators(path));
                link(c,filename,open,name);
                c.insertText(QStringLiteral("\t"),muted);
                buttons(path,open,false);
            }
        }
    }
    c.movePosition(QTextCursor::End);
}

void ConversationTranscript::DrawRow(QTextCursor& c,qsizetype i) {
    const auto& row=rows_[i];
    const bool user=row.role=="user", receipt=row.role=="receipt", progress=row.role=="progress";
    const bool toggled=toggledFolds_.contains(key(row.role,row.turn,i));
    const bool expanded=progress ? toggled : !toggled;
    if (i) c.insertBlock(QTextBlockFormat{}, QTextCharFormat{});
    rowStarts_.append(c.position());
    auto block=c.blockFormat();
    block.setTopMargin(receipt || progress ? 4 : 12);
    block.setBottomMargin(5);
    c.setBlockFormat(block);
    if (row.role=="results") {
        WriteResults(c,i);
        return;
    }
    if (row.role=="replydocs") {
        WriteReplyDocuments(c,i,expanded);
        return;
    }
    if (receipt) {
        for (qsizetype n=0;n<row.tickets.size();++n) {
            const auto& t=row.tickets[n];
            if (n) c.insertBlock();
            c.insertText(t.action=="reopen" ? QStringLiteral("已重开  ") : QStringLiteral("已派单  "),ink(QColor("#285a42"),true));
            link(c,QStringLiteral("工单 #%1").arg(t.number),QStringLiteral("order:%1/%2").arg(i).arg(t.number));
            c.insertText("   ·   "+t.recipient,ink(QColor("#354c40")));
            if (!t.title.isEmpty()) {
                auto titleStyle=ink(QColor("#54685d"));
                titleStyle.setToolTip(t.title);
                c.insertText("    "+t.title,titleStyle);
            }
        }
        if (!row.warnings.isEmpty()) {
            if (!row.tickets.isEmpty()) c.insertBlock();
            c.insertText(QStringLiteral("未取得工单回执：")+row.warnings.join(QStringLiteral("、")),ink(QColor("#925b18"),true));
        }
        return;
    }
    if (progress) {
        const auto caption=row.reviewTicket ? QStringLiteral("%1工单 #%2 验收过程").arg(expanded ? QStringLiteral("收起") : QStringLiteral("查看")).arg(row.reviewTicket)
                                            : expanded ? QStringLiteral("收起过程回复") : QStringLiteral("查看本轮过程回复");
        link(c,caption,"fold:"+QString::number(i));
        if (expanded) {
            c.insertBlock();
            const int start=c.position();
            c.insertText(row.text,ink(QColor("#53655b")));
            LinkTicketMentions(start,c.position(),i);
        }
        return;
    }
    if (row.role=="thinking") {
        BeginCard(c,Qt::AlignLeft,0,QColor("#f4f6f1"),QColor("#d3dccc"));
        WriteThinking(c,i);
        c.movePosition(QTextCursor::End);
        return;
    }
    if (row.role=="turn_failure" || row.role=="acceptance_failure") {
        BeginCard(c,Qt::AlignLeft,QWIDGETSIZE_MAX,QColor("#fff3ee"),QColor("#e3b4a3"));
        c.insertText(row.role=="acceptance_failure" ? QStringLiteral("原生回合已完成 · 任务验收未通过")
                                                   : QStringLiteral("本轮执行失败"),ink(QColor("#973921"),true));
        QTextBlockFormat reason;
        reason.setTopMargin(4);
        reason.setLineHeight(135,QTextBlockFormat::ProportionalHeight);
        c.insertBlock(reason,ink(QColor("#592e24")));
        // A diagnostic is selectable plain text, never Markdown or a ticket action.
        c.insertText(row.text.trimmed().isEmpty() ? QStringLiteral("未收到具体失败原因。") : row.text);
        c.movePosition(QTextCursor::End);
        return;
    }
    auto speaker = user ? QStringLiteral("你") : row.role=="assistant" ? QStringLiteral("助手") : QStringLiteral("系统");
    if (row.partialReply) speaker += QStringLiteral(" · 部分回复");
    if (!row.blockedTickets.isEmpty())
        speaker += QStringLiteral(" · 历史回复　工单 %1 当前已受阻").arg(row.blockedTickets.join("、"));
    const auto shown=row.folded && !expanded ? preview(row.text) : row.text;
    auto bodyFont=document()->defaultFont();
    bodyFont.setPointSizeF(11.5);
    const QFontMetrics measure(bodyFont,viewport());
    const auto traceLabel = user && !session_.isEmpty() && !thread_.isEmpty() && !row.turn.isEmpty()
                          ? QStringLiteral("查看执行过程") : QString{};
    int preferred=qMax(96, measure.horizontalAdvance(traceLabel.isEmpty() ? speaker : speaker+"   "+traceLabel)+32);
    qsizetype longestSourceLine=0;
    if (row.streaming) preferred=QWIDGETSIZE_MAX;
    else for (const auto& line : shown.split(u'\n')) {
        longestSourceLine=qMax(longestSourceLine,line.size());
        preferred=qMax(preferred,measure.horizontalAdvance(line)+32);
    }
    BeginCard(c,user ? Qt::AlignRight : Qt::AlignLeft,preferred,
              user ? QColor("#eaf4ed") : QColor("#f7f7f4"),user ? QColor("#c5dccb") : QColor("#dddeda"));
    c.insertText(speaker,ink(user ? QColor("#36594f") : QColor("#176749"),true));
    if (!traceLabel.isEmpty()) {
        c.insertText("   ",ink(QColor("#36594f")));
        link(c,traceLabel,tracePrefix_+QString::number(i));
    }
    c.insertBlock();
    QTextBlockFormat body;
    body.setTopMargin(4); body.setBottomMargin(4);
    body.setLineHeight(145,QTextBlockFormat::ProportionalHeight);
    c.setBlockFormat(body);
    auto prose=ink(QColor("#22332f"));
    prose.setFontPointSize(bodyFont.pointSizeF());
    c.setCharFormat(prose);
    const int start=c.position();
    if (row.role=="assistant" && !row.streaming && (!row.folded || expanded)) {
        c.insertMarkdown(shown,QTextDocument::MarkdownFeatures(QTextDocument::MarkdownDialectGitHub)|QTextDocument::MarkdownNoHTML);
        prepareReplyMarkdown(document(),start,c.position(),measure,longestSourceLine,preferred);
        auto& card=cards_.last();
        if (preferred>card.preferredWidth) {
            card.preferredWidth=preferred;
            FitCard(card);
        }
    } else c.insertText(shown);
    if (!row.streaming) LinkTicketMentions(start,c.position(),i);
    if (row.folded) {
        c.insertBlock();
        link(c,expanded ? QStringLiteral("收起原文") : user ? QStringLiteral("展开完整请求")
                        : row.partialReply ? QStringLiteral("展开已有回复") : QStringLiteral("展开完整答复"),
             "fold:"+QString::number(i));
    }
    c.movePosition(QTextCursor::End);
}
