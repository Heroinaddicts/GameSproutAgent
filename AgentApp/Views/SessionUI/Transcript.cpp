#include "Transcript.h"

#include <QJsonObject>
#include <QPainter>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <algorithm>

namespace {
struct Style { QString label; QColor ink, paper; };
Style styleFor(const QString& role) {
    if (role == "user") return {QStringLiteral("你"), QColor("#176548"), QColor("#e9f4e8")};
    if (role == "assistant") return {QStringLiteral("助手"), QColor("#176548"), {}};
    if (role == "reasoning") return {QStringLiteral("公开摘要"), QColor("#436850"), QColor("#fffefa")};
    if (role == "plan") return {QStringLiteral("拟定计划"), QColor("#245784"), QColor("#edf5fc")};
    if (role == "tool") return {QStringLiteral("工具活动"), QColor("#285e51"), QColor("#edf3f2")};
    if (role == "error") return {QStringLiteral("执行错误"), QColor("#933d2c"), QColor("#fff0e8")};
    return {QStringLiteral("系统消息"), QColor("#595c63"), QColor("#f4f4ef")};
}

void drawRow(QTextCursor& cursor, const QJsonObject& row, bool streaming) {
    const auto role = row.value("role").toString();
    const auto style = styleFor(role);
    QTextBlockFormat block;
    block.setLeftMargin(12);
    block.setRightMargin(12);
    block.setTopMargin(18);
    block.setBottomMargin(3);
    cursor.setBlockFormat(block);
    QTextCharFormat header;
    header.setFontWeight(QFont::DemiBold);
    header.setProperty(QTextFormat::FontPixelSize, 13);
    header.setForeground(style.ink);
    cursor.insertText(style.label, header);
    block.setTopMargin(0);
    block.setBottomMargin(0);
    block.setLineHeight(130, QTextBlockFormat::ProportionalHeight);
    QTextCharFormat body;
    if (role == "error" || role == "reasoning") body.setForeground(style.ink);
    if (role == "tool") {
        body.setFontFamilies({"Cascadia Mono", "Consolas", "Menlo", "DejaVu Sans Mono",
                              "Microsoft YaHei UI", "Microsoft YaHei", "PingFang SC"});
    }
    cursor.insertBlock(block, body);
    const auto text = row.value("text").toString();
    if (role != "assistant" || streaming || text.isEmpty()) {
        cursor.insertText(text, body);
        return;
    }
    const auto start = cursor.position();
    cursor.insertMarkdown(text, QTextDocument::MarkdownFeatures(QTextDocument::MarkdownDialectGitHub)
                                    | QTextDocument::MarkdownNoHTML);
    const int end = cursor.position();
    for (auto b = cursor.document()->findBlock(start); b.isValid() && b.position() <= end; b = b.next()) {
        auto format = b.blockFormat();
        if (!format.nonBreakableLines()) continue;
        format.setNonBreakableLines(false);
        QTextCursor(b).setBlockFormat(format);
    }
}
}

ChatTranscript::ChatTranscript() {
    setObjectName("messageHistory");
    setOpenLinks(false);
    setOpenExternalLinks(false);
    setReadOnly(true);
    setUndoRedoEnabled(false);
    setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    setMinimumSize(90, 65);
    document()->setDocumentMargin(8);
}

void ChatTranscript::paintEvent(QPaintEvent* event) {
    // Paint one backdrop per visible message. Block backgrounds leave stripes
    // between lines and break on paragraphs, selections and list indentation.
    if (!starts_.isEmpty() && starts_.size() == rows_.size()) {
        const auto top = cursorForPosition(QPoint(1, 0)).position();
        auto first = std::upper_bound(starts_.cbegin(), starts_.cend(), top) - starts_.cbegin();
        QPainter paint(viewport());
        paint.setRenderHint(QPainter::Antialiasing);
        paint.setPen(Qt::NoPen);
        QTextCursor cursor(document());
        const auto end = document()->characterCount() - 1;
        for (auto i = first > 0 ? first - 1 : 0; i < starts_.size(); ++i) {
            cursor.setPosition(starts_.at(i));
            const int y = cursorRect(cursor).top() - 6;
            if (y > viewport()->height()) break;
            const auto style = styleFor(rows_.at(i).toObject().value("role").toString());
            if (!style.paper.isValid()) continue;
            cursor.setPosition(i + 1 < starts_.size() ? starts_.at(i + 1) - 1 : end);
            const int bottom = cursorRect(cursor).bottom() + 7;
            paint.setBrush(style.paper);
            paint.drawRoundedRect(QRect(6, y, viewport()->width() - 12, bottom - y), 8, 8);
        }
    }
    QTextBrowser::paintEvent(event);
}

void ChatTranscript::display(const QJsonArray& messages, bool switched, bool busy) {
    const bool streaming = busy && !messages.isEmpty() && messages.last().toObject().value("role") == "assistant";
    if (!switched && messages == rows_ && streaming == streaming_) return;
    const auto guard = AdjustLayout();
    const int y = verticalScrollBar()->value();
    int anchorY = 0, offset = 0;
    QString id, turn;
    if (!switched && !Following() && !starts_.isEmpty()) {
        const auto cursor = cursorForPosition(QPoint(12, 1));
        const int i = int(std::upper_bound(starts_.cbegin(), starts_.cend(), cursor.position()) - starts_.cbegin()) - 1;
        if (i >= 0) {
            const auto row = rows_.at(i).toObject();
            id = row.value("id").toString();
            turn = row.value("turnId").toString();
            offset = cursor.position() - starts_.at(i);
            anchorY = cursorRect(cursor).top();
        }
    }
    // Keep stable blocks (and the user's selection) intact as native items stream.
    qsizetype first = 0;
    if (!switched) {
        while (first < rows_.size() && first < messages.size() && rows_.at(first) == messages.at(first)) ++first;
        if (streaming_ && first == rows_.size()) --first;
        if (streaming && first == messages.size() && !streaming_) --first;
    }
    QTextCursor cursor(document());
    cursor.beginEditBlock();
    if (first < starts_.size()) {
        cursor.setPosition(first ? starts_.at(first) - 1 : 0);
        cursor.movePosition(QTextCursor::End, QTextCursor::KeepAnchor);
        cursor.removeSelectedText();
        starts_.resize(first);
    }
    for (qsizetype i = first; i < messages.size(); ++i) {
        cursor.movePosition(QTextCursor::End);
        if (i) cursor.insertBlock(QTextBlockFormat{}, QTextCharFormat{});
        starts_.append(cursor.position());
        drawRow(cursor, messages.at(i).toObject(), streaming && i + 1 == messages.size());
    }
    cursor.endEditBlock();
    rows_ = messages;
    streaming_ = streaming;
    if (switched || Following()) {
        FollowEnd();
        return;
    }
    if (!id.isEmpty()) {
        for (qsizetype i = 0; i < rows_.size(); ++i) {
            const auto row = rows_.at(i).toObject();
            if (row.value("id") != id || row.value("turnId").toString() != turn) continue;
            const int end = i + 1 < starts_.size() ? starts_.at(i + 1) - 1 : document()->characterCount() - 1;
            cursor.setPosition(qMin(end, starts_.at(i) + offset));
            Position(verticalScrollBar()->value() + cursorRect(cursor).top() - anchorY);
            return;
        }
    }
    Position(y);
}
