#include "BoardPage.h"
#include "SessionTools.h"
#include "Widgets.h"
#include <QListWidget>
#include <QPlainTextEdit>
#include <QScrollBar>
#include <QTextCursor>
#include <QVBoxLayout>
#include <utility>

using namespace UiParts;

BoardPage::BoardPage(SessionTools& tools) : tools_(tools) {
    auto* layout = new QVBoxLayout(this);
    layout->setSpacing(8);
    auto* top = new QHBoxLayout;
    home_ = button("boardChannels",QStringLiteral("全部频道"));
    back_ = button("boardBack",QStringLiteral("返回讨论"));
    query_ = field("boardQuery",QStringLiteral("在消息板中搜索帖子"));
    query_->setAccessibleName(QStringLiteral("搜索全部频道的帖子"));
    query_->setClearButtonEnabled(true);
    search_ = button("boardSearch",QStringLiteral("搜索"));
    top->addWidget(home_);
    top->addWidget(back_);
    top->addWidget(query_,1);
    top->addWidget(search_);
    layout->addLayout(top);
    context_ = label("boardContext");
    context_->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
    layout->addWidget(context_);
    rows_ = new QListWidget;
    rows_->setObjectName("boardRows");
    rows_->setAccessibleName(QStringLiteral("频道、讨论与帖子"));
    rows_->setTextElideMode(Qt::ElideRight);
    rows_->setUniformItemSizes(true);
    layout->addWidget(rows_,2);
    auto* row = new QHBoxLayout;
    more_ = button("boardMore",QStringLiteral("加载更多"));
    open_ = button("boardOpen",QStringLiteral("查看讨论"),true);
    nextPart_ = button("boardNextPart",QStringLiteral("继续读取正文"));
    row->addWidget(more_);
    row->addStretch();
    row->addWidget(nextPart_);
    row->addWidget(open_);
    layout->addLayout(row);
    body_ = new QPlainTextEdit;
    body_->setObjectName("boardBody");
    body_->setAccessibleName(QStringLiteral("选中项内容"));
    body_->setReadOnly(true);
    layout->addWidget(body_,3);
    status_ = label("boardStatus");
    status_->setWordWrap(true);
    layout->addWidget(status_);
    connect(home_,&QPushButton::clicked,this,[this] {
        query_->clear();
        load("get_channels",{});
    });
    connect(back_,&QPushButton::clicked,this,[this] { load("list_threads",{{"channel_name",channel_}}); });
    connect(search_,&QPushButton::clicked,this,[this] {
        const auto query = query_->text().trimmed();
        if (!query.isEmpty()) load("search_posts",{{"query",query}});
    });
    connect(query_,&QLineEdit::returnPressed,search_,&QPushButton::click);
    connect(query_,&QLineEdit::textChanged,this,[this] { actions(); });
    connect(more_,&QPushButton::clicked,this,[this] { load(operation_,arguments_,true); });
    connect(rows_,&QListWidget::currentRowChanged,this,[this] { selectRow(); });
    connect(rows_,&QListWidget::itemActivated,this,[this] { openSelected(); });
    connect(open_,&QPushButton::clicked,this,&BoardPage::openSelected);
    connect(nextPart_,&QPushButton::clicked,this,[this] { readBody(true); });
    setAvailable(false);
}

void BoardPage::setAvailable(bool available) {
    if (available_ == available && (available || !status_->text().isEmpty())) return;
    available_ = available;
    if (!available) {
        ++revision_;
        busy_ = opened_ = false;
        operation_.clear();
        context_->clear();
        context_->setToolTip({});
        offset_ = total_ = 0;
        cursor_.clear();
        rows_->clear();
        body_->clear();
        status_->setText(QStringLiteral("请先加载可读取消息板的根会话。"));
    } else status_->clear();
    actions();
}

void BoardPage::activate() {
    if (available_ && !opened_) load("get_channels",{});
}

QJsonObject BoardPage::selected() const {
    const auto* row = rows_->currentItem();
    return row ? row->data(Qt::UserRole).toJsonObject() : QJsonObject{};
}

void BoardPage::actions() {
    const bool ready = available_ && !busy_;
    const auto item = selected();
    const bool channels = operation_ == "get_channels", threads = operation_ == "list_threads";
    home_->setEnabled(ready);
    back_->setVisible(operation_ == "read_thread");
    back_->setEnabled(ready && !channel_.isEmpty());
    query_->setEnabled(ready);
    search_->setEnabled(ready && !query_->text().trimmed().isEmpty());
    rows_->setEnabled(ready);
    more_->setEnabled(ready && !cursor_.isEmpty());
    nextPart_->setVisible(offset_ > 0);
    nextPart_->setEnabled(ready);
    open_->setText(channels ? QStringLiteral("查看讨论") : threads ? QStringLiteral("查看帖子") : QStringLiteral("读取全文"));
    open_->setEnabled(ready && !item.value(channels ? "channel_name" : threads ? "thread_id" : "message_id").toString().isEmpty());
}

void BoardPage::selectRow() {
    offset_ = total_ = 0;
    const auto row = selected();
    const auto post = operation_ == "list_threads" ? row.value("root_post").toObject() : row;
    body_->setPlainText(operation_ == "get_channels" ? row.value("description").toString() :
        post.value("text_preview").toString());
    if (!busy_ && !row.isEmpty())
        status_->setText(post.value("truncated").toBool() ? QStringLiteral("仅显示预览，可打开帖子读取全文。") :
                         QStringLiteral("只读 · 不会向会话或消息板发送消息。"));
    actions();
}

void BoardPage::openSelected() {
    if (!open_->isEnabled()) return;
    const auto item = selected();
    if (operation_ == "get_channels") load("list_threads",{{"channel_name",item.value("channel_name")}});
    else if (operation_ == "list_threads") load("read_thread",{{"thread_id",item.value("thread_id")}});
    else readBody(false);
}

void BoardPage::load(const QString& operation,QJsonObject arguments,bool more) {
    if (!available_ || busy_ || (more && cursor_.isEmpty())) return;
    busy_ = opened_ = true;
    const auto revision = ++revision_;
    if (!more) {
        cursor_.clear();
        offset_ = total_ = 0;
        rows_->clear();
        body_->clear();
        operation_ = operation;
        arguments_ = arguments;
        if (operation == "list_threads") channel_ = arguments.value("channel_name").toString();
        const auto title = operation == "get_channels" ? QStringLiteral("本会话的频道") :
            operation == "search_posts" ? QStringLiteral("搜索结果 · ") + arguments.value("query").toString() :
            channel_ + (operation == "list_threads" ? QStringLiteral(" · 讨论") : QStringLiteral(" · 主题与回复"));
        context_->setText(title);
        context_->setToolTip(title.toHtmlEscaped());
    } else arguments.insert("cursor",cursor_);
    arguments.insert("limit",20);
    actions();
    status_->setText(QStringLiteral("正在读取消息板…"));
    tools_.readBoard(operation,arguments,[this,revision,more](QJsonObject page,QString error) {
        if (revision != revision_) return;
        busy_ = false;
        if (!error.isEmpty() || !page.value("results").isArray()) {
            status_->setText(error.isEmpty() ? QStringLiteral("未能核对消息板列表。") : error);
            actions();
            return;
        }
        auto items = page.value("results").toArray();
        if (!more && operation_ == "read_thread" && page.value("root_post").isObject())
            items.prepend(page.value("root_post"));
        const int first = rows_->count();
        for (const auto& value : std::as_const(items)) {
            const auto row = value.toObject();
            QString name;
            if (operation_ == "get_channels") {
                name = row.value("channel_name").toString() + QStringLiteral("  ·  %1 条").arg(row.value("message_count").toInteger());
            } else {
                const auto post = operation_ == "list_threads" ? row.value("root_post").toObject() : row;
                name = post.value("author").toString() + "  ·  " + post.value("text_preview").toString().simplified();
                if (operation_ == "list_threads") name.prepend(QStringLiteral("%1 条回复   ").arg(row.value("reply_count").toInteger()));
                if (operation_ == "search_posts") name.prepend(post.value("channel_name").toString()+"  ·  ");
            }
            auto* item = new QListWidgetItem(name,rows_);
            item->setData(Qt::UserRole,row);
            item->setToolTip(name.toHtmlEscaped());
        }
        cursor_ = page.value("next_cursor").toString();
        if (rows_->count() > first) rows_->setCurrentRow(first);
        else status_->setText(QStringLiteral("本页没有可显示的内容。"));
        actions();
    });
}

void BoardPage::readBody(bool next) {
    const auto id = selected().value("message_id").toString();
    if (busy_ || !available_ || id.isEmpty() || (next && !offset_)) return;
    const auto from = next ? offset_ : 0;
    const auto revision = ++revision_;
    busy_ = true;
    actions();
    status_->setText(QStringLiteral("正在读取正文…"));
    tools_.readBoard("read_post",{{"message_id",id},{"offset_chars",from},{"limit_chars",4096}},
        [this,id,from,revision](QJsonObject post,QString error) {
        if (revision != revision_) return;
        busy_ = false;
        const auto end = post.value("next_offset_chars").toInteger(-1);
        const auto count = post.value("n_chars").toInteger(-1);
        const auto text = post.value("text").toString();
        // Board offsets count Unicode scalar values, not QString's UTF-16 code units.
        if (!error.isEmpty() || post.value("message_id") != id || selected().value("message_id") != id ||
            !post.value("text").isString() || end > count || end < from || (end == from && end != count) ||
            (from && count != total_) || !text.isValidUtf16() || end - from != text.toUcs4().size()) {
            status_->setText(error.isEmpty() ? QStringLiteral("正文分段未能核对，未追加内容。") : error);
            actions();
            return;
        }
        total_ = count;
        if (!from) body_->setPlainText(text);
        else {
            const auto y = body_->verticalScrollBar()->value();
            QTextCursor cursor(body_->document());
            cursor.movePosition(QTextCursor::End);
            cursor.insertText(text);
            body_->verticalScrollBar()->setValue(y);
        }
        offset_ = end < count ? end : 0;
        status_->setText(offset_ ? QStringLiteral("已读取 %1 / %2 字符").arg(end).arg(count) :
                                   QStringLiteral("已读取全文 · %1 字符").arg(count));
        actions();
    });
}
