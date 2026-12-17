#include "TraceCommandCard.h"
#include <QAbstractTextDocumentLayout>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextTable>
#include <QtMath>

namespace {
QTextCharFormat ink(const char* color, bool bold = false) {
    QTextCharFormat f;
    f.setForeground(QColor(color));
    if (bold) f.setFontWeight(QFont::DemiBold);
    return f;
}

void link(QTextCursor& c, const QString& title, const QString& href, const char* color) {
    auto f = ink(color);
    c.insertText(QStringLiteral("  "), f);
    f.setAnchor(true);
    f.setAnchorHref(href);
    f.setFontUnderline(true);
    c.insertText(title, f);
}

// Insert plain text, preserving indentation and hard line breaks without
// creating a paragraph (and paragraph margins) for every output line.
void code(QTextCursor& c, QString text, const char* color) {
    auto format = ink(color);
    format.setFontFamilies({"Consolas", "Cascadia Mono", "monospace"});
    QTextBlockFormat block;
    block.setTopMargin(4);
    c.insertBlock(block, format);
    text.replace("\r\n","\n").replace('\r','\n').replace('\n',QChar::LineSeparator);
    c.insertText(text, format);
}

bool longText(const QString& text) {
    return text.size() > 800 || text.count('\n') > 7;
}

QString compactOutput(QString text, bool& collapsed) {
    if (text.contains('\r')) text.replace("\r\n","\n").replace('\r','\n');
    while (text.endsWith('\n')) text.chop(1);
    collapsed = text.contains("\n\n\n");
    if (collapsed) {
        static const QRegularExpression blankLines(QStringLiteral("\\n{3,}"));
        text.replace(blankLines,QStringLiteral("\n\n"));
    }
    return text;
}

QString preview(const QString& text, bool expanded) {
    if (expanded || !longText(text)) return text;
    // Keep the tail visible as output streams, including a last error line.
    auto head = text.left(380);
    auto tail = text.right(380);
    if (head.count('\n')>=3) head=head.section('\n',0,2);
    if (tail.count('\n')>=4) tail=tail.section('\n',-4);
    if (!head.isEmpty() && head.back().isHighSurrogate()) head.chop(1);
    if (!tail.isEmpty() && tail.front().isLowSurrogate()) tail.remove(0,1);
    return head + QStringLiteral("\n…\n") + tail;
}

void styleCell(QTextTableCell cell, const char* color) {
    auto style = cell.format().toTableCellFormat();
    style.setBackground(QColor(color));
    style.setLeftPadding(12);
    style.setRightPadding(12);
    style.setTopPadding(7);
    style.setBottomPadding(8);
    cell.setFormat(style);
}
}

namespace TraceCommandCard {
QTextTable* insert(QTextCursor& cursor, const CommandPresentation::Details& command, const QString& time,
                   const QString& copyLink, qint64 event, int width, bool commandExpanded, bool resultExpanded) {
    QTextTableFormat card;
    card.setWidth(QTextLength(QTextLength::PercentageLength,100));
    card.setCellSpacing(0);
    card.setBorder(1);
    card.setBorderBrush(QColor("#c4d4ca"));
    card.setBorderStyle(QTextFrameFormat::BorderStyle_Solid);
    card.setBorderCollapse(true);
    auto* table = cursor.insertTable(2,1,card);
    styleCell(table->cellAt(0,0),"#203d34");
    styleCell(table->cellAt(1,0),"#f2f7f3");
    updateHeader(*table,command,time,copyLink,event,width,commandExpanded);
    updateResult(*table,command,event,resultExpanded);
    cursor.movePosition(QTextCursor::End);
    return table;
}

void updateHeader(QTextTable& table, const CommandPresentation::Details& command, const QString& time,
                  const QString& copyLink, qint64 event, int width, bool expanded) {
    const auto cell = table.cellAt(0,0);
    auto c = cell.firstCursorPosition();
    c.setPosition(cell.lastCursorPosition().position(),QTextCursor::KeepAnchor);
    if (c.hasSelection()) c.removeSelectedText();
    c.setBlockFormat(QTextBlockFormat{});
    auto secondary = ink("#bed4c8");
    const auto* doc = c.document();
    const QFontMetricsF metrics(doc->defaultFont(),doc->documentLayout()->paintDevice());
    // Reserve the cell padding, borders and actions in the actual document font.
    const int available = qMax(0,width-34);
    const bool canCopy = !command.command.isEmpty() && !command.commandTruncated;
    const auto toggle = expanded ? QStringLiteral("收起命令") : QStringLiteral("展开命令");
    const auto copy = available<245 ? QStringLiteral("复制") : QStringLiteral("复制命令");
    const auto actions = QStringLiteral("  ")+toggle+(canCopy ? QStringLiteral("  ")+copy : QString{});
    int room = available-qCeil(metrics.horizontalAdvance(actions));
    const auto kind = command.scriptOffset ? QStringLiteral("PowerShell  ") : QStringLiteral("命令  ");
    if (room>metrics.horizontalAdvance(kind)+72) {
        c.insertText(kind,secondary);
        room-=qCeil(metrics.horizontalAdvance(kind));
    }
    if (room>metrics.horizontalAdvance(time+"  ")+(expanded ? 0 : 380)) {
        c.insertText(time+"  ",secondary);
        room-=qCeil(metrics.horizontalAdvance(time+"  "));
    }
    if (!expanded) c.insertText(CommandPresentation::summary(command,metrics,room),ink("#f4faf5"));
    link(c,toggle,"command:"+QString::number(event),"#b8f0ce");
    if (canCopy) link(c,copy,copyLink,"#b8f0ce");
    if (!expanded) return;
    if (command.commandTruncated) c.insertText(QStringLiteral("  命令记录已截断"),secondary);
    code(c,command.command.isEmpty() ? QStringLiteral("未记录命令内容") : command.command,"#f4faf5");
    if (!command.directory.isEmpty()) {
        c.insertBlock(QTextBlockFormat{},secondary);
        c.insertText(QStringLiteral("工作目录  ") + command.directory,secondary);
    }
}

void updateResult(QTextTable& table, const CommandPresentation::Details& command, qint64 event, bool expanded) {
    const auto cell = table.cellAt(1,0);
    auto c = cell.firstCursorPosition();
    c.setPosition(cell.lastCursorPosition().position(),QTextCursor::KeepAnchor);
    if (c.hasSelection()) c.removeSelectedText();
    c.setBlockFormat(QTextBlockFormat{});
    c.insertText(QStringLiteral("结果    "),ink("#203d34",true));
    const bool failed = command.state=="failed" || command.state=="denied" || command.exitCode.value_or(0)!=0;
    c.insertText(command.label(),ink(failed ? "#9b402b" : "#22694b",true));
    bool collapsed = false;
    const auto output = expanded ? command.output : compactOutput(command.output,collapsed);
    if (expanded || longText(output) || collapsed)
        link(c,expanded ? QStringLiteral("收起") : QStringLiteral("展开全文"),
             "event:"+QString::number(event),"#196449");
    if (command.outputTruncated) c.insertText(QStringLiteral("    输出记录已截断"),ink("#8b5428"));
    if (!output.isEmpty()) code(c,preview(output,expanded),"#20342c");
    else c.insertText(command.state=="running" ? QStringLiteral("    等待输出…") : QStringLiteral("    无输出"),ink("#586f61"));
}
}
