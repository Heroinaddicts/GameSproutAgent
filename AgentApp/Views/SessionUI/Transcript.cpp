#include "Transcript.h"

#include <QJsonObject>
#include <QPainter>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QUuid>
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

QTextCharFormat bodyFormat(const QString& role) {
    const auto style = styleFor(role);
    QTextCharFormat body;
    if (role == "error" || role == "reasoning") body.setForeground(style.ink);
    if (role == "tool") {
        body.setFontFamilies({"Cascadia Mono", "Consolas", "Menlo", "DejaVu Sans Mono",
                              "Microsoft YaHei UI", "Microsoft YaHei", "PingFang SC"});
    }
    return body;
}

void drawRow(QTextCursor& cursor, const QJsonObject& row, const QString& text, bool streaming, const QString& outputLink) {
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
    if (role == "tool" && row.value("outputDeferred").toBool()) {
        cursor.insertText(QStringLiteral("    "),header);
        if (row.value("outputLoading").toBool()) {
            cursor.insertText(QStringLiteral("正在读取结果…"),header);
        } else if (!outputLink.isEmpty()) {
            auto link = header;
            link.setAnchor(true);
            link.setAnchorHref(outputLink);
            link.setFontUnderline(true);
            link.setForeground(QColor("#176548"));
            cursor.insertText(QStringLiteral("查看完整结果"),link);
        }
    }
    block.setTopMargin(0);
    block.setBottomMargin(0);
    block.setLineHeight(130, QTextBlockFormat::ProportionalHeight);
    const auto body = bodyFormat(role);
    cursor.insertBlock(block, body);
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
    connect(this,&QTextBrowser::anchorClicked,this,[this](const QUrl& url) {
        if (!readOutput || url.scheme() != "tooloutput") return;
        // Only links issued for the current projection can fetch an item.
        // An arbitrary Markdown URL never supplies a thread, turn or item ID.
        const auto link = outputLinks_.constFind(url.toString());
        if (link == outputLinks_.cend()) return;
        const auto id = link.value();
        readOutput(id.first,id.second);
    });
}

ChatTranscript::Key ChatTranscript::key(const QJsonObject& row) {
    return {row["turnId"].toString(),row["id"].toString()};
}

qsizetype ChatTranscript::rowAt(int position) const {
    const auto it = std::upper_bound(rows_.cbegin(),rows_.cend(),position,
        [](int pos,const Row& row) { return pos < row.start(); });
    return it - rows_.cbegin() - 1;
}

int ChatTranscript::endOf(qsizetype index) const {
    return index+1 < rows_.size() ? rows_.at(index+1).start()-1 : document()->characterCount()-1;
}

void ChatTranscript::deferLayout(bool deferred) {
    if (document()->isLayoutEnabled() == !deferred) return;
    const auto guard = AdjustLayout();
    if (deferred) {
        if (!Following()) {
            const auto top = cursorForPosition(QPoint(12,1));
            deferredPosition_ = top.position();
            deferredY_ = cursorRect(top).top();
        }
        // Keep the native document, selection and accessible text current.
        // Only line layout waits until the sidebar becomes visible again.
        document()->setLayoutEnabled(false);
        return;
    }
    document()->setLayoutEnabled(true);
    if (Following()) FollowEnd();
    else if (deferredPosition_ >= 0) {
        QTextCursor top(document());
        top.setPosition(deferredPosition_);
        Position(verticalScrollBar()->value()+cursorRect(top).top()-deferredY_);
    }
    deferredPosition_ = -1;
}

void ChatTranscript::paintEvent(QPaintEvent* event) {
    // Keep Qt's lazy rich-text layout. Asking for the cursor rectangle at the
    // end of a large log can force layout far beyond the current viewport.
    if (!rows_.isEmpty()) {
        const auto top = rowAt(cursorForPosition(QPoint(1,0)).position());
        const int bottom = viewport()->height()+16;
        const int visibleEnd = cursorForPosition(QPoint(viewport()->width()-1,bottom)).position();
        QPainter paint(viewport());
        paint.setRenderHint(QPainter::Antialiasing);
        paint.setPen(Qt::NoPen);
        QTextCursor cursor(document());
        for (auto i = qMax<qsizetype>(0,top); i < rows_.size(); ++i) {
            const auto& row = rows_.at(i);
            if (row.start() > visibleEnd) break;
            const auto style = styleFor(row.message.value("role").toString());
            if (!style.paper.isValid()) continue;
            cursor.setPosition(row.start());
            const int y = qMax(-16,cursorRect(cursor).top()-6);
            if (y > viewport()->height()) break;
            int edge = bottom;
            if (const int end = endOf(i); end <= visibleEnd) {
                cursor.setPosition(end);
                edge = cursorRect(cursor).bottom()+7;
            }
            paint.setBrush(style.paper);
            paint.drawRoundedRect(QRect(6,y,viewport()->width()-12,edge-y),8,8);
        }
    }
    QTextBrowser::paintEvent(event);
}

bool ChatTranscript::highlightHit(const QJsonObject& hit) {
    const auto i = positions_.value({hit["turnId"].toString(),hit["itemId"].toString()},-1);
    if (i < 0) return false;
    const auto& row = rows_.at(i);
    if (row.message["role"] != hit["role"] || row.message["text"] != hit["text"]) return false;
    const auto snippet = hit["snippet"].toString();
    const auto range = hit["snippetMatchRange"].toObject();
    const int first = range["start"].toInt(-1), last = range["end"].toInt(-1);
    if (first < 0 || first >= last || last > snippet.size()) return false;
    QTextCursor cursor(document());
    cursor.setPosition(row.start());
    if (!cursor.movePosition(QTextCursor::NextBlock)) return false;
    const auto start = cursor.position();
    cursor.setPosition(endOf(i),QTextCursor::KeepAnchor);
    const auto text = cursor.selectedText().replace(QChar::ParagraphSeparator,'\n');
    const int pos = text.indexOf(snippet);
    // The protocol reports offsets in the snippet, not in the Markdown document.
    if (pos < 0 || text.indexOf(snippet,pos+1) >= 0) return false;
    cursor.setPosition(start+pos+first);
    cursor.setPosition(start+pos+last,QTextCursor::KeepAnchor);
    const auto guard = AdjustLayout();
    PauseFollowing();
    setTextCursor(cursor);
    ensureCursorVisible();
    setFocus();
    return true;
}

void ChatTranscript::draw(QTextCursor& cursor,qsizetype index,const QJsonObject& message,bool stream) {
    auto& row = rows_[index];
    const auto id = key(message);
    if (!row.link.isEmpty()) outputLinks_.remove(row.link);
    row.link.clear();
    if (message["role"] == "tool" && message["outputDeferred"].toBool() &&
        !message["outputLoading"].toBool() && !id.first.isEmpty() && !id.second.isEmpty()) {
        row.link = "tooloutput:" + QUuid::createUuid().toString(QUuid::WithoutBraces);
        outputLinks_.insert(row.link,id);
    }
    const int start = cursor.position();
    const auto text = message["text"].toString();
    row.endsWithCR = text.endsWith('\r');
    drawRow(cursor,message,text,stream,row.link);
    // A QTextBlock tracks its document position as any earlier item grows.
    row.heading = document()->findBlock(start);
    row.message = message;
    positions_.insert(id,index);
}

void ChatTranscript::patch(QTextCursor& cursor,const Change& change,const QJsonObject& message,bool before,bool after) {
    const auto index = change.index;
    auto& row = rows_[index];
    const auto& old = row.message;
    const auto role = message["role"].toString();
    if ((role != "assistant" || (before && after)) && old["role"] == role &&
        old["outputDeferred"] == message["outputDeferred"] && old["outputLoading"] == message["outputLoading"]) {
        // On consecutive revisions the producer guarantees an exact suffix.
        // Do not materialize either complete JSON string in that case.
        const auto insert = [&](const QString& suffix) {
            // QTextCursor normalizes CRLF even if it spans two wire fragments.
            const bool overlap = row.endsWithCR && suffix.startsWith('\n');
            if (!suffix.isEmpty()) row.endsWithCR = suffix.endsWith('\r');
            if (suffix.size() > int(overlap)) {
                cursor.setPosition(endOf(index));
                cursor.insertText(overlap ? suffix.mid(1) : suffix,bodyFormat(role));
            }
            row.message = message;
        };
        if (!change.appended.isEmpty()) {
            insert(change.appended);
            return;
        }
        const auto prefix = old["text"].toString();
        const auto text = message["text"].toString();
        if (text.startsWith(prefix)) {
            insert(text.mid(prefix.size()));
            return;
        }
    }
    // Keep the separator before the next heading and every unrelated block.
    cursor.setPosition(row.start());
    cursor.setPosition(endOf(index),QTextCursor::KeepAnchor);
    cursor.removeSelectedText();
    draw(cursor,index,message,after);
}

void ChatTranscript::display(const QJsonArray& messages,bool switched,bool busy,const QList<Change>* changes) {
    const auto count = messages.size(), previous = rows_.size();
    const bool streaming = busy && count && messages.last().toObject()["role"] == "assistant";
    if (!switched && changes && changes->isEmpty() && count == previous && streaming_ == streaming) return;

    bool reset = switched || previous > count;
    qsizetype prepend = 0;
    QList<Change> edits;
    if (!reset && !changes && previous && count > previous &&
        key(messages.first().toObject()) != key(rows_.first().message)) prepend = count-previous;
    const auto inspect = [&](const Change& change) {
        const auto i = change.index;
        if (i >= previous + prepend) return;
        const auto next = messages.at(i).toObject();
        const auto& old = rows_.at(i-prepend).message;
        if (key(next) != key(old)) reset = true;
        else if (!change.appended.isEmpty() || next != old) edits.append(change);
    };
    if (!reset) {
        if (changes) {
            for (const auto& change : *changes) inspect(change);
        } else {
            for (auto i=prepend; !reset && i<previous+prepend; ++i) inspect({i,{}});
        }
        // The former tail may need Markdown finalization even without a text delta.
        const auto last = previous+prepend-1;
        if (previous && streaming_ != (streaming && last == count-1) && (edits.isEmpty() || edits.last().index!=last))
            edits.append(Change{last,{}});
    }
    if (!reset && edits.isEmpty() && count == previous) return;

    const auto guard = AdjustLayout();
    const int y = verticalScrollBar()->value();
    struct Mark { Key id; int offset = 0; bool body = false; };
    const auto mark = [this](int pos) -> Mark {
        const auto i = rowAt(pos);
        if (i < 0) return {};
        const auto& row = rows_.at(i);
        // "查看完整结果" can change or disappear without changing the body.
        if (pos >= row.body()) return {key(row.message),pos-row.body(),true};
        return {key(row.message),pos-row.start(),false};
    };
    const auto resolve = [this](const Mark& m) {
        const auto i = positions_.value(m.id,-1);
        if (i < 0) return -1;
        const auto& row = rows_.at(i);
        return m.body ? qMin(endOf(i),row.body()+m.offset) : qMin(row.body()-1,row.start()+m.offset);
    };
    const auto selection = textCursor();
    const bool selected = !switched && selection.hasSelection();
    const auto anchor = selected ? mark(selection.anchor()) : Mark{};
    const auto caret = selected ? mark(selection.position()) : Mark{};
    // Only materialize a selection when that particular streamed reply turns
    // into Markdown. Formatting markers may move the selected words.
    const auto lastOld = previous+prepend-1;
    const bool finalizing = streaming_ && (!streaming || lastOld != count-1);
    const auto selectedWords = finalizing && selected && anchor.body && caret.body && anchor.id == caret.id &&
        positions_.value(anchor.id,-1) == previous-1 ? selection.selectedText() : QString{};
    const bool follow = switched || Following();
    const bool deferred = !document()->isLayoutEnabled();
    const auto top = follow || deferred ? QTextCursor{} : cursorForPosition(QPoint(12,1));
    const int anchorY = top.isNull() ? 0 : cursorRect(top).top();
    const auto reading = follow ? Mark{} : mark(deferred ? deferredPosition_ : top.position());

    QTextCursor cursor(document());
    cursor.beginEditBlock();
    if (reset) {
        cursor.select(QTextCursor::Document);
        cursor.removeSelectedText();
        rows_.clear();
        positions_.clear();
        outputLinks_.clear();
    } else {
        if (prepend) {
            // Insert before the first heading without reparsing the old page.
            cursor.insertBlock(cursor.blockFormat(),cursor.blockCharFormat());
            rows_.first().heading = cursor.block();
            cursor.setPosition(0);
            rows_.insert(0,prepend,Row{});
            for (qsizetype i=0; i<prepend; ++i) {
                if (i) cursor.insertBlock(QTextBlockFormat{},QTextCharFormat{});
                draw(cursor,i,messages.at(i).toObject(),false);
            }
            for (auto i=prepend; i<count; ++i) positions_.insert(key(rows_.at(i).message),i);
        }
        for (const auto& change : std::as_const(edits)) {
            const auto i = change.index;
            patch(cursor,change,messages.at(i).toObject(),streaming_ && i==previous+prepend-1,streaming && i==count-1);
        }
    }
    if (rows_.isEmpty()) rows_.reserve(count);
    for (auto i=rows_.size(); i<count; ++i) {
        cursor.setPosition(document()->characterCount()-1);
        if (i) cursor.insertBlock(QTextBlockFormat{},QTextCharFormat{});
        rows_.append(Row{});
        draw(cursor,i,messages.at(i).toObject(),streaming && i==count-1);
    }
    streaming_ = streaming;
    cursor.endEditBlock();
    if (selected) {
        int start = resolve(anchor), end = resolve(caret);
        if (!selectedWords.isEmpty() && start >= 0 && end >= 0) {
            const auto i = positions_.value(anchor.id);
            const int body = rows_.at(i).body();
            cursor.setPosition(body);
            cursor.setPosition(endOf(i),QTextCursor::KeepAnchor);
            const auto rendered = cursor.selectedText();
            const auto at = rendered.indexOf(selectedWords);
            if (at >= 0 && rendered.indexOf(selectedWords,at+1) < 0) {
                start = body+int(at);
                end = start+int(selectedWords.size());
                if (anchor.offset > caret.offset) std::swap(start,end);
            }
        }
        if (start >= 0 && end >= 0 && (textCursor().anchor() != start || textCursor().position() != end)) {
            cursor.setPosition(start);
            cursor.setPosition(end,QTextCursor::KeepAnchor);
            setTextCursor(cursor);
        }
    }
    if (deferred) {
        deferredPosition_ = follow ? -1 : resolve(reading);
        if (switched) FollowEnd();
    } else if (follow) FollowEnd();
    else if (const auto pos = resolve(reading); pos >= 0) {
        cursor.setPosition(pos);
        Position(verticalScrollBar()->value()+cursorRect(cursor).top()-anchorY);
    } else Position(y);
}
