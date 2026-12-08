#include "DispatchRecordCard.h"
#include "CollaborationPresentation.h"

#include <QComboBox>
#include <QDateTime>
#include <QDialogButtonBox>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QScreen>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QTabWidget>
#include <QTextBrowser>
#include <QTextBoundaryFinder>
#include <QVBoxLayout>

namespace P = CollaborationPresentation;
namespace {
QString prose(const QString& text) {
    return text.toHtmlEscaped().replace('\n',QStringLiteral("<br>"));
}
QStringList noteParagraphs(const QString& text) {
    // Some authors put all numbered items on a single line.
    static const QRegularExpression itemBreak(QStringLiteral(R"((?<=[。：；:;\s])(?=[1-9]\d?[)）]\s))"));
    return QString(text).replace(itemBreak,"\n").split('\n',Qt::SkipEmptyParts);
}
QString section(const QString& title,const QString& text) {
    if (text.isEmpty()) return {};
    return QStringLiteral("<h3>%1</h3><p>%2</p>").arg(title,prose(text));
}
QTextBrowser* reader(const char* name) {
    auto* page=new QTextBrowser;
    page->setObjectName(name);
    page->setOpenLinks(false);
    page->setOpenExternalLinks(false);
    page->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    page->document()->setDocumentMargin(14);
    page->document()->setDefaultStyleSheet(QStringLiteral(
        "h2 {font-size:21px;color:#1d362a;margin:0 0 16px} "
        "h3 {font-size:15px;color:#23573e;margin:16px 0 5px} "
        "p {line-height:140%;margin:4px 0 10px} small {color:#586c5f} "
        "a {color:#226347;text-decoration:underline}"));
    return page;
}
void replaceText(QTextBrowser& page, const QString& html) {
    const int scroll=page.verticalScrollBar()->value();
    page.setHtml(html);
    page.verticalScrollBar()->setValue(scroll);
}
}

void ShowArchivedFile(QPlainTextEdit& preview,const ChangeSetFile& file) {
    const auto meta=QStringLiteral("%1 字节 · SHA-256 %2").arg(file.content.size()).arg(file.sha256);
    preview.setToolTip(meta);
    if (file.content.contains('\0') || !file.content.isValidUtf8()) {
        preview.setPlainText(QStringLiteral("二进制或非 UTF-8 文件\n")+meta);
        return;
    }
    constexpr qsizetype limit=64*1024;
    auto text=QString::fromUtf8(file.content.first(qMin(file.content.size(),limit)));
    if (file.content.size()>limit) text+=QStringLiteral("\n… 预览已截取");
    preview.setPlainText(text);
}

DispatchRecordCard::DispatchRecordCard(QWidget* parent,IChangeSetModule& changes)
    : QDialog(parent),changes_(changes) {
    setObjectName("dispatchRecordCard");
    setWindowTitle(QStringLiteral("派单记录"));
    setWindowFlag(Qt::WindowContextHelpButtonHint,false);
    auto* layout=new QVBoxLayout(this);
    layout->setContentsMargins(24,20,24,14);
    layout->setSpacing(10);
    auto* heading=new QHBoxLayout;
    number_=new QLabel;
    number_->setObjectName("recordNumber");
    status_=new QLabel;
    status_->setObjectName("badge");
    heading->addWidget(number_);
    heading->addStretch();
    heading->addWidget(status_);
    layout->addLayout(heading);
    route_=new QLabel;
    route_->setTextFormat(Qt::PlainText);
    route_->setWordWrap(true);
    route_->setObjectName("recordRoute");
    layout->addWidget(route_);

    tabs_=new QTabWidget;
    tabs_->setObjectName("recordTabs");
    overview_=reader("recordOverview");
    history_=reader("recordHistory");
    for (auto* page : {overview_,history_}) {
        connect(page,&QTextBrowser::anchorClicked,this,[this,page](const QUrl& url){
            if (url.scheme()!="note") return;
            const auto key=url.path();
            if (!expanded_.remove(key)) expanded_.insert(key);
            if (page==overview_) RenderOverview(); else RenderHistory();
        });
    }
    tabs_->addTab(overview_,QStringLiteral("工单详情"));
    tabs_->addTab(history_,QStringLiteral("流转记录"));
    auto* delivery=new QWidget;
    auto* form=new QVBoxLayout(delivery);
    versions_=new QComboBox;
    versions_->setAccessibleName(QStringLiteral("交付版本"));
    deliveryNote_=reader("recordDelivery");
    paths_=new QComboBox;
    paths_->setObjectName("recordFiles");
    paths_->setAccessibleName(QStringLiteral("交付文件"));
    paths_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    preview_=new QPlainTextEdit;
    preview_->setObjectName("recordFilePreview");
    preview_->setReadOnly(true);
    form->addWidget(versions_,0,Qt::AlignLeft);
    form->addWidget(deliveryNote_,1);
    form->addWidget(paths_);
    form->addWidget(preview_,2);
    tabs_->addTab(delivery,QStringLiteral("交付内容"));
    layout->addWidget(tabs_,1);
    auto* footer=new QDialogButtonBox;
    auto* close=footer->addButton(QStringLiteral("关闭"),QDialogButtonBox::RejectRole);
    close->setObjectName("closeRecord");
    connect(footer,&QDialogButtonBox::rejected,this,&QDialog::reject);
    layout->addWidget(footer);
    connect(tabs_,&QTabWidget::currentChanged,this,[this](int i){ if (i==2) ShowVersion(); });
    connect(versions_,&QComboBox::currentIndexChanged,this,[this]{ ShowVersion(); });
    connect(paths_,&QComboBox::currentIndexChanged,this,[this]{ ShowFile(); });
}

void DispatchRecordCard::Present(const CollaborationRequest& request,const QString& requester,const QString& responder,
                                 const QString& turn,const QString& taskTitle,bool showHistory) {
    requester_=requester;
    responder_=responder;
    turn_=turn;
    taskTitle_=taskTitle;
    detail_.clear();
    expanded_.clear();
    tabs_->setCurrentWidget(showHistory ? history_ : overview_);
    loadedSnapshot_.clear();
    files_.clear();
    paths_->clear();
    preview_->clear();
    deliveryNote_->clear();
    { QSignalBlocker guard(versions_); versions_->clear(); }
    UpdateRecord(request);
    for (auto* page : {overview_,history_,deliveryNote_}) page->verticalScrollBar()->setValue(0);
    resize(QSize(760,600).boundedTo(parentWidget()->size()-QSize(28,40))
                         .boundedTo(parentWidget()->screen()->availableGeometry().size()-QSize(32,64)));
}

void DispatchRecordCard::SetProgress(const QString& progress,const QString& detail) {
    status_->setTextFormat(Qt::PlainText);
    status_->setText(progress);
    if (detail_!=detail) { detail_=detail; RenderOverview(); }
}
QString DispatchRecordCard::ActorName(const QString& id) const {
    return id==record_.requesterId ? requester_ : id==record_.responderId ? responder_ : id;
}
void DispatchRecordCard::UpdateRecord(const CollaborationRequest& request) {
    record_=request;
    number_->setText(QStringLiteral("工单 #%1").arg(record_.number));
    route_->setText(requester_+QStringLiteral("   →   ")+responder_);
    RenderOverview();
    RenderHistory();
    const auto version=versions_->currentData().toInt();
    {
        QSignalBlocker guard(versions_);
        versions_->clear();
        for (auto it=record_.history.crbegin();it!=record_.history.crend();++it)
            if (it->action=="deliver") versions_->addItem(QStringLiteral("交付 R%1").arg(it->deliveryVersion),it->deliveryVersion);
        const int i=versions_->findData(version);
        if (i>=0) versions_->setCurrentIndex(i);
    }
    tabs_->setTabVisible(2,versions_->count()>0);
    if (tabs_->currentIndex()==2) ShowVersion();
}
void DispatchRecordCard::RenderOverview() {
    QString html=QStringLiteral("<h2>%1</h2>").arg(prose(record_.title));
    html+=section(QStringLiteral("执行情况"),detail_);
    for (const auto& e : record_.history)
        if (e.action=="reopen" && !turn_.isEmpty() && e.sourceTurn==turn_ && e.sourceThread==record_.origin.threadId) {
            html+=QStringLiteral("<h3>本轮返修要求</h3>")+Note("repair",e.note);
            break;
        }
    if (!record_.acceptance.isEmpty()) html+=QStringLiteral("<h3>验收条件</h3>")+Note("acceptance",record_.acceptance);
    html+=section(QStringLiteral("关联任务"),taskTitle_);
    if (record_.parentNumber) html+=section(QStringLiteral("上游工单"),QStringLiteral("#%1").arg(record_.parentNumber));
    if (!record_.history.isEmpty()) {
        const auto& e=record_.history.last();
        html+=QStringLiteral("<h3>最近动态</h3><p>%1 · %2  <small>%3</small></p>")
            .arg(prose(ActorName(e.actorId)),prose(P::action(e.action)),
                 QDateTime::fromMSecsSinceEpoch(e.createdMs).toString("yyyy-MM-dd HH:mm"));
    }
    replaceText(*overview_,html);
}
void DispatchRecordCard::RenderHistory() {
    tabs_->setTabText(1,QStringLiteral("流转记录 (%1)").arg(record_.history.size()));
    QString html;
    for (auto it=record_.history.crbegin();it!=record_.history.crend();++it) {
        const auto& e=*it;
        auto action=P::action(e.action);
        if (e.deliveryVersion) action+=QStringLiteral(" R%1").arg(e.deliveryVersion);
        html+=QStringLiteral("<h3>%1 · %2</h3><small>%3　%4</small>")
            .arg(prose(action),prose(ActorName(e.actorId)),QDateTime::fromMSecsSinceEpoch(e.createdMs).toString("yyyy-MM-dd HH:mm:ss"),
                 e.received ? QStringLiteral("对方已收件") : QStringLiteral("对方未收件"));
        if (e.note.isEmpty()) continue;
        if (e.note.size()<=160 && e.note.count('\n')<3) {
            html+=QStringLiteral("<p>%1</p>").arg(prose(e.note));
            continue;
        }
        const auto key=QStringLiteral("event-%1").arg(e.revision);
        const bool expanded=expanded_.contains(key);
        const auto label=(e.action=="return" || e.action=="reopen")
            ? QStringLiteral("查看返修意见") : QStringLiteral("查看完整说明");
        html+=QStringLiteral("<p><a href='note:%1'>%2</a></p>").arg(key,expanded ? QStringLiteral("收起说明") : label);
        if (expanded)
            for (const auto& paragraph : noteParagraphs(e.note))
                html+=QStringLiteral("<p>%1</p>").arg(prose(paragraph));
    }
    replaceText(*history_,html);
}

QString DispatchRecordCard::Note(const QString& key,const QString& text) const {
    const auto lines=noteParagraphs(text);
    const bool longNote=text.size()>320;
    const bool brief=longNote && !expanded_.contains(key);
    QString html;
    for (auto line : lines) {
        if (brief) {
            const int colon=line.indexOf(QChar(0xff1a));
            if (!line.isEmpty() && line[0].isDigit() && colon>0 && colon<85) line.truncate(colon);
            if (line.size()>110) {
                QTextBoundaryFinder cut(QTextBoundaryFinder::Grapheme,line);
                cut.setPosition(110);
                if (!cut.isAtBoundary()) cut.toPreviousBoundary();
                line.truncate(cut.position());
                line+=QStringLiteral("…");
            }
        }
        html+=QStringLiteral("<p>%1</p>").arg(prose(line));
    }
    if (longNote) html+=QStringLiteral("<p><a href='note:%1'>%2</a></p>").arg(key,brief ? QStringLiteral("展开全文") : QStringLiteral("收起全文"));
    return html;
}
void DispatchRecordCard::ShowVersion() {
    const int version=versions_->currentData().toInt();
    for (const auto& e : record_.history) {
        if (e.action!="deliver" || e.deliveryVersion!=version) continue;
        QString html=section(QStringLiteral("交付说明"),e.note);
        if (!e.paths.isEmpty()) html+=section(QStringLiteral("涉及文件"),e.paths.join('\n'));
        if (html.isEmpty()) html=QStringLiteral("<p>此版本未附交付说明。</p>");
        if (!e.snapshotId.isEmpty() && loadedSnapshot_!=e.snapshotId) {
            QString error;
            files_=changes_.Files(record_.projectId,e.snapshotId,error);
            if (error.isEmpty()) loadedSnapshot_=e.snapshotId;
            else { loadedSnapshot_.clear(); html+=section(QStringLiteral("读取快照失败"),error); }
            QSignalBlocker guard(paths_);
            paths_->clear();
            paths_->addItem(QStringLiteral("选择文件预览"));
            for (const auto& file : files_) paths_->addItem(file.path);
        }
        if (e.snapshotId.isEmpty()) { loadedSnapshot_.clear(); files_.clear(); }
        replaceText(*deliveryNote_,html);
        paths_->setVisible(!files_.isEmpty());
        ShowFile();
        return;
    }
}
void DispatchRecordCard::ShowFile() {
    const int i=paths_->currentIndex()-1;
    const bool selected=i>=0 && i<files_.size();
    preview_->setVisible(selected);
    if (selected) ShowArchivedFile(*preview_,files_[i]);
    else preview_->clear();
}
