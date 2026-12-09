#include "ConversationTranscript.h"
#include <QAbstractTextDocumentLayout>
#include <QDateTime>
#include <QFontDatabase>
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
#include <algorithm>

namespace {
QTextCharFormat ink(const QColor& color,bool bold=false) {
    QTextCharFormat style;
    style.setForeground(color);
    if (bold) style.setFontWeight(QFont::DemiBold);
    return style;
}
void link(QTextCursor& cursor,const QString& caption,const QString& href) {
    auto style=ink(QColor("#23654d"),true);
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
    return role+"/"+turn+"/"+QString::number(index);
}
}

ConversationTranscript::ConversationTranscript(QWidget* parent) : QTextBrowser(parent) {
    setOpenLinks(false);
    setOpenExternalLinks(false);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    connect(this,&QTextBrowser::anchorClicked,this,[this](const QUrl& url) {
        const auto parts=url.path().split('/');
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
        } else if (url.scheme()=="fold" && row.folded) {
            const auto id=key(row.role,row.turn,index);
            if (!toggledFolds_.remove(id)) toggledFolds_.insert(id);
        } else return;
        auto rowY=[&] {
            QTextCursor cursor(document());
            cursor.setPosition(rowStarts_[index]);
            return cursorRect(cursor).top();
        };
        const int desiredY=qMax(0,rowY());
        Redraw(0,true,false);
        verticalScrollBar()->setValue(verticalScrollBar()->value()+rowY()-desiredY);
    });
}
void ConversationTranscript::resizeEvent(QResizeEvent* event) {
    const bool atEnd=verticalScrollBar()->value()==verticalScrollBar()->maximum();
    QTextBrowser::resizeEvent(event);
    QTextCursor layout(document());
    layout.beginEditBlock();
    for (const auto& card : cards_) FitCard(card);
    layout.endEditBlock();
    if (atEnd) verticalScrollBar()->setValue(verticalScrollBar()->maximum());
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
    cards_.append({table,width,border,column});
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
    if (ref.sessionId==session_ && ref.parentThreadId==thread_ && ref.taskId.isEmpty()) thinking_.remove(ref.parentTurnId);
}

void ConversationTranscript::Display(const QString& session,const QString& thread,const AgentConversation& chat,
                                     const QList<SessionDispatchReceipt>& receipts,const QSet<qint64>& ticketNumbers,
                                     const IAgentHistory& history, qint64 blockedTicket) {
    const bool switched=session_!=session || thread_!=thread;
    const bool reuse=!switched && ticketNumbers_==ticketNumbers;
    ticketNumbers_=ticketNumbers;
    if (switched) {
        session_=session;
        thread_=thread;
        toggledFolds_.clear();
        thinking_.clear();
        thinkingOpen_.clear();
    }
    QHash<QString,QList<SessionDispatchReceipt::Ticket>> confirmed;
    for (const auto& receipt : receipts)
        if (receipt.afterMessage>=0 && receipt.afterMessage<chat.messages.size() && !receipt.tickets.isEmpty())
            confirmed[chat.messages[receipt.afterMessage].turnId].append(receipt.tickets);
    QSet<QString> attached;
    QHash<qsizetype,const SessionDispatchReceipt*> after;
    for (const auto& receipt : receipts)
        if (!receipt.tickets.isEmpty() || !receipt.unconfirmedRecipients.isEmpty()) after.insert(receipt.afterMessage,&receipt);
    QList<Row> next;
    for (qsizetype i=0;i<chat.messages.size();) {
        const auto& first=chat.messages[i];
        auto last=i;
        if (first.role=="assistant" && !first.turnId.isEmpty()) {
            while (last+1<chat.messages.size() && chat.messages[last+1].role=="assistant" &&
                   chat.messages[last+1].turnId==first.turnId) ++last;
        }
        if (last>i) {
            QStringList earlier;
            for (auto j=i;j<last;++j) earlier.append(chat.messages[j].text);
            next.append({"progress",first.turnId,earlier.join("\n\n"),{},{},true});
        }
        const auto& final=chat.messages[last];
        const auto* receipt=after.value(last);
        const bool stream=chat.busy && last+1==chat.messages.size() && final.role=="assistant";
        const bool fold=!stream && (final.role=="user" || (final.role=="assistant" && receipt)) &&
                        (final.text.size()>260 || final.text.count('\n')>7);
        next.append({final.role, final.turnId, final.text, {},{}, fold,stream});
        if (blockedTicket && final.role == "assistant" && final.turnId == chat.lastTurnId && !stream)
            next.last().blockedTicket = blockedTicket;
        if (final.role=="user" && !final.turnId.isEmpty() && !attached.contains(final.turnId)) {
            attached.insert(final.turnId);
            if (!thinking_.contains(final.turnId))
                thinking_.insert(final.turnId,PublicUpdates(history.Timeline({session,thread,final.turnId,{}})));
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
        i=last+1;
    }

    const bool follow=switched || verticalScrollBar()->value()>=verticalScrollBar()->maximum()-2;
    qsizetype common=0;
    if (reuse) {
        while (common<rows_.size() && common<next.size() && rows_[common]==next[common]) ++common;
        if (common==rows_.size() && common==next.size()) return;
    }
    const bool delta=reuse && common+1==rows_.size() && next.size()==rows_.size() &&
                     !cards_.isEmpty() && cards_.last().table && rows_.last().streaming && next.last().streaming && next.last().turn==rows_.last().turn &&
                     next.last().text.startsWith(rows_.last().text);
    if (delta) {
        auto cursor=cards_.last().table->cellAt(0,0).lastCursorPosition();
        cursor.insertText(next.last().text.mid(rows_.last().text.size()));
        if (follow) verticalScrollBar()->setValue(verticalScrollBar()->maximum());
    }
    const bool updatingCard=reuse && common+1==rows_.size() && rows_.size()==next.size() &&
                            rows_.last().role=="thinking" && next.last().role=="thinking" &&
                            rows_.last().turn==next.last().turn && !cards_.isEmpty() && cards_.last().table;
    if (updatingCard) {
        rows_.last()=std::move(next.last());
        auto cell=cards_.last().table->cellAt(0,0);
        auto cursor=cell.firstCursorPosition();
        const auto header=cursor.blockFormat();
        const auto previous=verticalScrollBar()->value();
        cursor.beginEditBlock();
        cursor.setPosition(cell.lastCursorPosition().position(),QTextCursor::KeepAnchor);
        cursor.removeSelectedText();
        cursor.setBlockFormat(header);
        WriteThinking(cursor,common);
        cursor.endEditBlock();
        verticalScrollBar()->setValue(follow ? verticalScrollBar()->maximum() : previous);
        return;
    }
    const bool rebuild=!reuse || common<rows_.size();
    rows_=std::move(next);
    if (!delta) Redraw(common,rebuild,follow);
}

void ConversationTranscript::Redraw(qsizetype first,bool rebuild,bool follow) {
    const auto previous=verticalScrollBar()->value();
    if (rebuild) { cards_.clear(); clear(); SetMargins(); rowStarts_.clear(); first=0; }
    QTextCursor cursor(document());
    cursor.movePosition(QTextCursor::End);
    cursor.beginEditBlock();
    for (auto i=first;i<rows_.size();++i) DrawRow(cursor,i);
    cursor.endEditBlock();
    verticalScrollBar()->setValue(follow ? verticalScrollBar()->maximum() : previous);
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
    for (const auto& update : row.updates) {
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
        link(c,expanded ? QStringLiteral("收起过程回复") : QStringLiteral("查看本轮过程回复"),"fold:"+QString::number(i));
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
    const auto speaker=row.blockedTicket ? QStringLiteral("助手 · 历史回复　工单 #%1 当前已受阻").arg(row.blockedTicket)
                      : user ? QStringLiteral("你") : row.role=="assistant" ? QStringLiteral("助手") : QStringLiteral("系统");
    const auto shown=row.folded && !expanded ? preview(row.text) : row.text;
    auto bodyFont=document()->defaultFont();
    bodyFont.setPointSizeF(11.5);
    const QFontMetrics measure(bodyFont,viewport());
    int preferred=qMax(96, measure.horizontalAdvance(speaker)+32);
    if (row.streaming) preferred=QWIDGETSIZE_MAX;
    else for (const auto& line : shown.split(u'\n'))
        preferred=qMax(preferred,measure.horizontalAdvance(line)+32);
    BeginCard(c,user ? Qt::AlignRight : Qt::AlignLeft,preferred,
              user ? QColor("#eaf4ed") : QColor("#f7f7f4"),user ? QColor("#c5dccb") : QColor("#dddeda"));
    c.insertText(speaker,ink(user ? QColor("#36594f") : QColor("#176749"),true));
    c.insertBlock();
    QTextBlockFormat body;
    body.setTopMargin(4); body.setBottomMargin(4);
    body.setLineHeight(145,QTextBlockFormat::ProportionalHeight);
    c.setBlockFormat(body);
    auto prose=ink(QColor("#22332f"));
    prose.setFontPointSize(bodyFont.pointSizeF());
    c.setCharFormat(prose);
    const int start=c.position();
    if (row.role=="assistant" && !row.streaming && (!row.folded || expanded))
        c.insertMarkdown(shown,QTextDocument::MarkdownFeatures(QTextDocument::MarkdownDialectGitHub)|QTextDocument::MarkdownNoHTML);
    else c.insertText(shown);
    if (!row.streaming) LinkTicketMentions(start,c.position(),i);
    if (row.folded) {
        c.insertBlock();
        link(c,expanded ? QStringLiteral("收起原文") : user ? QStringLiteral("展开完整请求") : QStringLiteral("展开完整答复"),
             "fold:"+QString::number(i));
    }
    c.movePosition(QTextCursor::End);
}
