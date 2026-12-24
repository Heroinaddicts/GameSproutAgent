#include "ReaAnalysisDialog.h"
#include "IReaPreview.h"
#include "InputComposition.h"
#include "ReaViews.h"
#include "IProjectModule.h"
#include "ReaResult.h"

#include <QDir>
#include <QFileInfo>
#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QEvent>
#include <QFileSystemModel>
#include <QGridLayout>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QPushButton>
#include <QRadioButton>
#include <QScreen>
#include <QShortcut>
#include <QSignalBlocker>
#include <QSortFilterProxyModel>
#include <QSplitter>
#include <QTextBrowser>
#include <QTimer>
#include <QTreeView>
#include <QUrl>
#include <QUuid>
#include <QVBoxLayout>

namespace {
bool allowedName(const QString& path) {
    static const QRegularExpression sensitive(QStringLiteral(
        R"((?:^|/)(?:secrets?|tokens?|passwords?|auth|keystore|wallet)(?:[./]|$)|\.(?:kdbx|keystore|ppk)$)"),
        QRegularExpression::CaseInsensitiveOption);
    return !path.startsWith('.') && !sensitive.match(path).hasMatch();
}

// QFileSystemModel loads one directory at a time. The picker never changes its root.
class ProjectFiles final : public QSortFilterProxyModel {
public:
    explicit ProjectFiles(QObject* parent) : QSortFilterProxyModel(parent) {}
private:
    bool filterAcceptsRow(int row, const QModelIndex& parent) const override {
        const auto* files = static_cast<QFileSystemModel*>(sourceModel());
        const auto relative = QDir(files->rootPath()).relativeFilePath(files->filePath(parent));
        if (!parent.isValid() || relative == ".." || relative.startsWith("../") || QDir::isAbsolutePath(relative)) return true;
        const auto info = files->fileInfo(files->index(row, 0, parent));
        return allowedName(info.fileName()) && !info.isSymLink() && !info.isJunction();
    }
};
}

void ReaAnalysisDialog::populateViews() {
    const QSignalBlocker block(view_);
    view_->clear();
    const auto group = group_->currentData().toString();
    const bool official = !group.isEmpty();
    for (const auto& entry : (official ? ReaViews::official() : ReaViews::all())) {
        if (official && (entry.group!=group || !ReaCatalogLabels::hostSupported(entry.id) ||
                         ReaCatalogLabels::guidance(entry.id))) continue;
        auto title = entry.label;
        if (!official && !title.startsWith(entry.group)) title.prepend(entry.group+QStringLiteral(" · "));
        view_->addItem(title,entry.id);
        const auto tip = official ? entry.id+QStringLiteral(" · ")+ReaCatalogLabels::inputLabel(entry.id)+
                                    QStringLiteral(" · ")+ReaCatalogLabels::describe({},entry.id).description : entry.description;
        view_->setItemData(view_->count()-1,tip,Qt::ToolTipRole);
    }
    if (!official) view_->setCurrentIndex(view_->findData("overview"));
}

void ReaAnalysisDialog::updateFileInputs(const QString& id) {
    const bool pair = ReaViews::needsOther(id);
    const bool directory = ReaViews::needsDirectory(id);
    const auto* material = ReaCatalogLabels::managedInput(id);
    const auto next = material ? id : QString{};
    if (next!=materialView_) {
        // Never reinterpret a comparison file as evidence or carry one JSON
        // format into the other operation. Keep the previous comparison intact.
        const QSignalBlocker block(other_);
        if (materialView_.isEmpty()) comparisonPath_ = other_->text();
        other_->setText(material ? QString{} : comparisonPath_);
        materialView_ = next;
    }
    baseTarget_->setText(material ? QStringLiteral("程序集") : QStringLiteral("基准文件"));
    otherTarget_->setText(material ? QStringLiteral("JSON 资料") : QStringLiteral("对比文件"));
    baseTarget_->setShortcut(material ? QKeySequence(Qt::AltModifier | Qt::Key_1) : QKeySequence{});
    otherTarget_->setShortcut(material ? QKeySequence(Qt::AltModifier | Qt::Key_2) : QKeySequence{});
    baseTarget_->setAccessibleName(material ? QStringLiteral("从文件树选择托管程序集") : baseTarget_->text());
    otherTarget_->setAccessibleName(material ? QStringLiteral("从文件树选择%1 JSON").arg(material->name) : otherTarget_->text());
    path_->setAccessibleName(material ? QStringLiteral("托管程序集的项目相对路径") :
                             directory ? QStringLiteral("相对项目根目录的子目录路径") :
                             pair ? QStringLiteral("基准文件的项目相对路径") : QStringLiteral("相对项目根目录的文件路径"));
    path_->setPlaceholderText(material ? QStringLiteral("选择 .NET 程序集或输入项目相对路径") :
                              directory ? QStringLiteral("选择项目内的子目录，或输入相对目录，如 build/app") :
                              pair ? QStringLiteral("选择基准文件或输入项目相对路径")
                                   : QStringLiteral("从文件树选择，或输入项目相对路径，如 bin/app.exe"));
    other_->setAccessibleName(material ? QStringLiteral("%1 JSON 的项目相对路径").arg(material->name) :
                                        QStringLiteral("对比文件的项目相对路径"));
    other_->setPlaceholderText(material ? QStringLiteral("选择%1（UTF-8 JSON）或输入项目相对路径").arg(material->name) :
                                         QStringLiteral("选择对比文件或输入项目相对路径"));
    other_->setAccessibleDescription(material ? material->format : QString{});
    other_->setToolTip(other_->accessibleDescription());
    path_->setVisible(ReaViews::needsFile(id));
    baseTarget_->setVisible(pair);
    otherTarget_->setVisible(pair);
    other_->setVisible(pair);
    if (pair) (path_->text().isEmpty() ? baseTarget_ : otherTarget_)->setChecked(true);
}

void ReaAnalysisDialog::setDraftEnabled(bool enabled) {
    if (insert_->isEnabled() == enabled && !insert_->toolTip().isEmpty()) return;
    insert_->setEnabled(enabled);
    insert_->setToolTip(enabled ? QStringLiteral("追加到当前会话的草稿，不会自动发送。")
                                : QStringLiteral("请先选择可输入的会话。本地分析无需会话。"));
}

void ReaAnalysisDialog::setMcpStatus(const QString& status, const QString& detail) {
    mcpStatus_->setText(status);
    mcpStatus_->setToolTip(detail.toHtmlEscaped());
    mcpStatus_->setAccessibleDescription(detail);
}

ReaAnalysisDialog::ReaAnalysisDialog(const AgentProject& project, IReaPreview* preview, QWidget* parent)
    : QDialog(parent), projectId_(project.id), root_(project.path),
      previewSession_(QStringLiteral("ui:")+QUuid::createUuid().toString(QUuid::WithoutBraces)), preview_(preview) {
    setObjectName("reaAnalysisDialog");
    setWindowTitle(QStringLiteral("REA 分析"));
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(18, 16, 18, 16);
    layout->setSpacing(10);
    auto* header = new QHBoxLayout;
    auto* title = new QLabel(QStringLiteral("REA 分析"));
    title->setObjectName("agentTitle");
    auto* status = new QLabel(QStringLiteral("本地只读"));
    status->setObjectName("badge");
    auto* description = new QLabel(QStringLiteral("本地预览无需模型或会话，不运行所选文件。"));
    description->setObjectName("muted");
    description->setWordWrap(true);
    auto* catalog = new QPushButton(QStringLiteral("可用视图"));
    catalog->setObjectName("reaCatalogButton");
    catalog->setToolTip(QStringLiteral("查看已接入的分析视图和本地运行时信息，无需选择文件。"));
    catalog->setAutoDefault(false);
    auto* inventory = new QPushButton(QStringLiteral("官方目录"));
    inventory->setObjectName("reaInventoryButton");
    inventory->setAutoDefault(false);
    inventory->setToolTip(QStringLiteral("默认列出当前平台的官方条目。勾选“完整目录”可查看其他平台的工具及限制原因。"));
    header->addWidget(title);
    header->addWidget(status, 0, Qt::AlignVCenter);
    header->addWidget(description, 1);
    mcpStatus_ = new QLabel;
    mcpStatus_->setObjectName("reaGuideStatus");
    mcpStatus_->setAccessibleName(QStringLiteral("当前会话的 REA MCP 状态"));
    mcpStatus_->setTextFormat(Qt::PlainText);
    header->addWidget(mcpStatus_);
    header->addWidget(catalog);
    header->addWidget(inventory);
    layout->addLayout(header);

    auto* options = new QGridLayout;
    options->setColumnStretch(1,1);
    auto* label = new QLabel(QStringLiteral("分析方式"));
    group_ = new QComboBox;
    group_->setObjectName("reaViewGroup");
    group_->setAccessibleName(QStringLiteral("内置视图或官方工具分组"));
    group_->setMaxVisibleItems(10);
    group_->addItem(QStringLiteral("内置视图"),QString{});
    for (const auto& tool : ReaViews::official()) {
        if (ReaCatalogLabels::hostSupported(tool.id) && !ReaCatalogLabels::guidance(tool.id) &&
            group_->findData(tool.group)<0)
            group_->addItem(QStringLiteral("官方 · ")+tool.group,tool.group);
    }
    view_ = new QComboBox;
    view_->setObjectName("reaView");
    view_->setAccessibleName(QStringLiteral("分析视图或已接入的官方工具"));
    view_->setMaxVisibleItems(10);
    view_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    view_->setMinimumContentsLength(14);
    label->setBuddy(group_);
    populateViews();
    auto* detail = new QLabel;
    detail->setObjectName("reaViewDescription");
    detail->setTextFormat(Qt::PlainText);
    detail->setStyleSheet(QStringLiteral("color:#586c5f"));
    detail->setWordWrap(true);
    auto* views = new QHBoxLayout;
    views->addWidget(group_);
    views->addWidget(view_,1);
    selector_ = new QBoxLayout(QBoxLayout::LeftToRight);
    selector_->addLayout(views,1);
    selector_->addWidget(detail,1);
    options->addWidget(label,0,0);
    options->addLayout(selector_,0,1);

    path_ = new QLineEdit;
    path_->setObjectName("reaFilePath");
    auto* fileLabel = new QLabel(QStringLiteral("项目文件"));
    fileLabel->setBuddy(path_);
    other_ = new QLineEdit;
    other_->setObjectName("reaOtherPath");
    baseTarget_ = new QRadioButton;
    otherTarget_ = new QRadioButton;
    baseTarget_->setObjectName("reaBaseTarget");
    otherTarget_->setObjectName("reaOtherTarget");
    for (auto* field : {path_,other_}) {
        field->setClearButtonEnabled(true);
        field->installEventFilter(this);
    }
    options->addWidget(fileLabel,1,0);
    options->addWidget(baseTarget_,1,0);
    options->addWidget(path_,1,1);
    options->addWidget(otherTarget_,2,0);
    options->addWidget(other_,2,1);

    auto* filter = new QHBoxLayout;
    auto* filterLabel = new QLabel(QStringLiteral("筛选条目"));
    query_ = new QLineEdit;
    query_->setObjectName("reaQuery");
    query_->setAccessibleName(QStringLiteral("筛选条目，仅用于本地预览"));
    query_->setMaxLength(128);
    query_->setClearButtonEnabled(true);
    query_->setPlaceholderText(QStringLiteral("可选，输入普通文本，不区分大小写"));
    query_->setToolTip(QStringLiteral("最多 128 个字符，仅筛选本地分析结果，不会写入草稿。"));
    query_->setEnabled(preview_ != nullptr);
    filterLabel->setBuddy(query_);
    collection_ = new QComboBox;
    collection_->setObjectName("reaAnalysisSelector");
    collection_->setAccessibleName(QStringLiteral("按文件类型选择分析内容"));
    collection_->setMaxVisibleItems(12);
    collection_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    collection_->setMinimumContentsLength(18);
    for (const auto& c : ReaViews::collections()) {
        const auto name = c.label+QStringLiteral(" · ")+c.fileType;
        collection_->addItem(name,c.selector);
        collection_->setItemData(collection_->count()-1,name+QStringLiteral(" · ")+c.selector,Qt::ToolTipRole);
    }
    filter->addWidget(collection_,2);
    filter->addWidget(query_,1);
    availableOnly_ = new QCheckBox(QStringLiteral("仅本地预览"));
    availableOnly_->setObjectName("reaAvailableOnly");
    availableOnly_->setToolTip(QStringLiteral("只列出可在本窗口直接运行的工具。"));
    availableOnly_->setEnabled(preview_ != nullptr);
    filter->addWidget(availableOnly_);
    allPlatforms_ = new QCheckBox(QStringLiteral("完整目录"));
    allPlatforms_->setObjectName("reaAllPlatforms");
    allPlatforms_->setToolTip(QStringLiteral("包括其他平台限定的条目。查看说明不会启用工具。"));
    allPlatforms_->setEnabled(preview_ != nullptr);
    filter->addWidget(allPlatforms_);
    limit_ = new QComboBox;
    limit_->setObjectName("reaPageSize");
    limit_->setAccessibleName(QStringLiteral("每页显示条目数"));
    for (const auto size : {1,8,16,32,64}) limit_->addItem(QStringLiteral("每页 %1 条").arg(size),size);
    limit_->setCurrentIndex(limit_->findData(64));
    limit_->setEnabled(preview_ != nullptr);
    filter->addWidget(limit_);
    options->addWidget(filterLabel,3,0);
    options->addLayout(filter,3,1);
    auto* typeLabel = new QLabel(QStringLiteral("限定类型"));
    auto* declaringLabel = new QLabel(QStringLiteral("声明类型"));
    auto* typeRow = new QHBoxLayout;
    typeNames_ = new QLineEdit;
    declaringTypes_ = new QLineEdit;
    typeNames_->setObjectName("reaTypeNames");
    declaringTypes_->setObjectName("reaDeclaringTypes");
    typeLabel->setBuddy(typeNames_);
    declaringLabel->setBuddy(declaringTypes_);
    typeNames_->setAccessibleName(QStringLiteral("限定分析的类型全名"));
    declaringTypes_->setAccessibleName(QStringLiteral("成员所属的声明类型全名"));
    for (auto* field : {typeNames_,declaringTypes_}) {
        field->setPlaceholderText(QStringLiteral("类型全名，多个用分号分隔"));
        field->setClearButtonEnabled(true);
        field->setEnabled(preview_ != nullptr);
        const auto purpose = field == typeNames_ ? QStringLiteral("限定 REA 分析的类型范围。")
                                                : QStringLiteral("按声明成员的类型筛选当前集合。");
        const auto tip = purpose+QStringLiteral("按完整名称精确匹配，如 Demo.Calculator。最多 %1 个名称，每个最多 %2 个字符，"
                                                "用分号分隔。留空不限制，只用于本地预览。")
            .arg(ReaViews::MaxFilterNames).arg(ReaViews::MaxFilterNameUnits);
        field->setToolTip(tip);
        field->setAccessibleDescription(tip);
    }
    typeRow->addWidget(typeNames_,1);
    typeRow->addWidget(declaringLabel);
    typeRow->addWidget(declaringTypes_,1);
    options->addWidget(typeLabel,4,0);
    options->addLayout(typeRow,4,1);
    layout->addLayout(options);

    split_ = new QSplitter(Qt::Horizontal);
    split_->setChildrenCollapsible(false);
    auto* tree = new QTreeView;
    auto* chooseCurrent = new QShortcut(tree);
    chooseCurrent->setKeys({QKeySequence(Qt::Key_Return),QKeySequence(Qt::Key_Enter)});
    chooseCurrent->setContext(Qt::WidgetShortcut);
    tree->setObjectName("reaFileTree");
    tree->setAccessibleName(QStringLiteral("当前项目的文件"));
    tree->setHeaderHidden(true);
    tree->setUniformRowHeights(true);
    tree->setEditTriggers(QAbstractItemView::NoEditTriggers);
    tree->setMinimumSize(120, 90);
    tree->setTextElideMode(Qt::ElideMiddle);
    tree->setStyleSheet(QStringLiteral("QTreeView {background:#f0f4ed;border:1px solid #d9e1d7;border-radius:6px;padding:4px;}"
                                        "QTreeView::item {padding:3px 0;}"
                                        "QTreeView::item:selected {background:#d7e9d8;color:#145939;}"));
    split_->addWidget(tree);
    result_ = new QTextBrowser;
    result_->setObjectName("reaPreviewResult");
    result_->setAccessibleName(QStringLiteral("本地分析结果"));
    result_->setReadOnly(true);
    result_->setOpenExternalLinks(false);
    result_->setOpenLinks(false);
    result_->setTextInteractionFlags(Qt::TextBrowserInteraction);
    result_->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    result_->setMinimumSize(160, 115);
    result_->setStyleSheet(QStringLiteral("QTextBrowser {border:1px solid #d9e1d7;border-radius:6px;}"));
    result_->document()->setDocumentMargin(12);
    result_->setPlaceholderText(preview_ ? QStringLiteral("选择文件和视图，点击“本地分析”在此查看结果。")
                                         : QStringLiteral("当前未加载本地分析模块。仍可将分析请求插入草稿。"));
    split_->addWidget(result_);
    split_->setSizes({280, 540});
    layout->addWidget(split_, 1);
    pages_ = new QWidget;
    auto* navigation = new QHBoxLayout(pages_);
    navigation->setContentsMargins(0,0,0,0);
    back_ = new QPushButton(QStringLiteral("返回方法列表"));
    back_->setObjectName("reaBackToMethods");
    previous_ = new QPushButton(QStringLiteral("上一页"));
    previous_->setObjectName("reaPreviousPage");
    next_ = new QPushButton(QStringLiteral("下一页"));
    next_->setObjectName("reaNextPage");
    for (auto* button : {back_,previous_,next_}) button->setAutoDefault(false);
    page_ = new QLabel;
    page_->setObjectName("reaPage");
    navigation->addWidget(back_);
    navigation->addStretch();
    navigation->addWidget(previous_);
    navigation->addWidget(page_);
    navigation->addWidget(next_);
    pages_->hide();
    layout->addWidget(pages_);
    connect(back_, &QPushButton::clicked,this,[this] {
        method_.clear();
        loadPage();
    });
    connect(previous_, &QPushButton::clicked,this,[this] {
        if (offsets().size()<=1) return;
        offsets().removeLast();
        loadPage();
    });
    connect(next_, &QPushButton::clicked,this,[this] {
        if (nextOffset_<=offsets().last()) return;
        offsets().append(nextOffset_);
        loadPage();
    });
    connect(result_, &QTextBrowser::anchorClicked,this,[this](const QUrl& url) {
        if (view_->currentData()=="inventory" && url.scheme()=="rea-official") {
            const auto* tool = ReaViews::officialEntry(url.path());
            if (!tool || !ReaCatalogLabels::hostSupported(tool->id) || !inventoryLinks_.contains(tool->id) ||
                url.toString()!="rea-official:"+tool->id) return;
            group_->setCurrentIndex(group_->findData(tool->group));
            view_->setCurrentIndex(view_->findData(tool->id));
            if (!ReaViews::needsFile(tool->id)) query_->setFocus();
            else if (ReaViews::needsOther(tool->id) && !path_->text().isEmpty()) other_->setFocus();
            else path_->setFocus();
            return;
        }
        if (view_->currentData()=="catalog" && url.scheme()=="rea-view") {
            const int index = view_->findData(url.path());
            if (index<0 || index==view_->currentIndex()) return;
            view_->setCurrentIndex(index);
            if (ReaViews::needsFile(url.path())) path_->setFocus();
            else query_->setFocus();
            return;
        }
        static const QRegularExpression link(QStringLiteral(R"(\Area-method:(0x06[0-9a-fA-F]{6})\z)"));
        const auto match = link.match(url.toString());
        if (!running_ && view_->currentData()=="il" && method_.isEmpty() &&
            !fileSha256_.isEmpty() && match.hasMatch()) {
            method_ = match.captured(1);
            instructionOffsets_ = {0};
            loadPage();
        }
    });
    error_ = new QLabel;
    error_->setObjectName("reaError");
    error_->setStyleSheet(QStringLiteral("color:#a53428"));
    error_->setTextFormat(Qt::PlainText);
    error_->setWordWrap(true);
    error_->hide();
    layout->addWidget(error_);
    auto* hint = new QLabel(QStringLiteral("插入草稿仅追加分析请求，不含筛选词和预览结果。编辑后可手动发送。"));
    hint->setObjectName("muted");
    hint->setWordWrap(true);
    layout->addWidget(hint);

    auto* buttons = new QDialogButtonBox;
    auto* close = buttons->addButton(QStringLiteral("关闭"), QDialogButtonBox::RejectRole);
    close->setObjectName("reaCancelButton");
    insert_ = buttons->addButton(QStringLiteral("插入草稿"), QDialogButtonBox::ActionRole);
    insert_->setObjectName("reaInsertButton");
    insert_->setAutoDefault(false);
    setDraftEnabled(false);
    cancel_ = buttons->addButton(QStringLiteral("取消分析"), QDialogButtonBox::ActionRole);
    cancel_->setObjectName("reaCancelPreviewButton");
    cancel_->setAutoDefault(false);
    cancel_->hide();
    inspect_ = buttons->addButton(QStringLiteral("本地分析"), QDialogButtonBox::AcceptRole);
    inspect_->setObjectName("reaPreviewButton");
    inspect_->setDefault(true);
    inspect_->setEnabled(preview_ != nullptr);
    inspect_->setStyleSheet(QStringLiteral("QPushButton:enabled {background:#196449;color:white;border-color:#196449;font-weight:600;}"
                                           "QPushButton:hover:enabled {background:#12513a;}"));
    layout->addWidget(buttons);
    connect(close, &QPushButton::clicked, this, &QDialog::reject);
    connect(insert_, &QPushButton::clicked, this, &ReaAnalysisDialog::accept);
    connect(inspect_, &QPushButton::clicked, this, &ReaAnalysisDialog::preview);
    connect(cancel_, &QPushButton::clicked, this, [this] {
        resetPreview();
        result_->setPlainText(QStringLiteral("已取消本地分析。"));
    });
    for (auto* field : {path_,other_,query_,typeNames_,declaringTypes_}) new InputComposition(field);
    for (auto* field : {path_,other_,typeNames_,declaringTypes_})
        connect(field, &QLineEdit::textChanged, this, &ReaAnalysisDialog::resetPreview);
    // Only the official directory is searched as the user types. Switching to
    // an actual operation cancels pending searches and requires an explicit run.
    inventorySearch_ = new QTimer(this);
    inventorySearch_->setSingleShot(true);
    inventorySearch_->setInterval(180);
    connect(inventorySearch_, &QTimer::timeout, this, [this] {
        if (view_->currentData()=="inventory") this->preview();
    });
    connect(query_, &QLineEdit::textChanged, this, [this] {
        resetPreview();
        if (view_->currentData()=="inventory") inventorySearch_->start();
    });
    const auto updateFilter = [this] {
        if (view_->currentData()=="inventory") this->preview();
        else resetPreview();
    };
    const auto scopeToggle = [this,updateFilter](QCheckBox* box,QCheckBox* other) {
        connect(box,&QCheckBox::toggled,this,[other,updateFilter](bool checked) {
            if (checked) {
                const QSignalBlocker blocker(other);
                other->setChecked(false);
            }
            updateFilter();
        });
    };
    scopeToggle(availableOnly_,allPlatforms_);
    scopeToggle(allPlatforms_,availableOnly_);
    connect(limit_, &QComboBox::currentIndexChanged, this,updateFilter);
    const auto updateCollection = [this,detail,typeLabel,declaringLabel,filterHint=query_->placeholderText(),filterTip=query_->toolTip(),
                                   filterName=query_->accessibleName()] {
        const QSignalBlocker block(query_), typesBlock(typeNames_), declarationsBlock(declaringTypes_);
        query_->clear();
        typeNames_->clear();
        declaringTypes_->clear();
        const auto view = view_->currentData().toString();
        const bool collection = view=="inspect_analysis_view";
        const auto key = collection ? collection_->currentData().toString() : QString{};
        const auto* selected = collection ? ReaViews::selection(key) : nullptr;
        const bool types = ReaViews::allowsTypeNames(view,key);
        const bool declaring = ReaViews::allowsDeclaringTypes(view,key);
        typeNames_->setVisible(types);
        typeLabel->setVisible(types);
        declaringTypes_->setVisible(declaring);
        declaringLabel->setVisible(declaring);
        const bool exact = selected && selected->named;
        if (selected) {
            const auto source = QStringLiteral("适用文件 · ")+selected->fileType;
            detail->setText(source+(exact ? QStringLiteral("　可按精确名称查找") : QStringLiteral("　可分页查看")));
            collection_->setToolTip(collection_->currentData(Qt::ToolTipRole).toString().toHtmlEscaped());
        }
        collection_->setVisible(collection);
        query_->setVisible(!collection || exact);
        query_->setAccessibleName(exact ? QStringLiteral("精确名称，仅用于本地预览") : filterName);
        query_->setPlaceholderText(exact ? QStringLiteral("可选，填写精确名称") : filterHint);
        query_->setToolTip(exact ? QStringLiteral("只返回名称完全匹配的结果。留空时列出所有条目，不会将名称写入草稿。") : filterTip);
    };
    connect(collection_, &QComboBox::currentIndexChanged, this, [this,updateCollection] {
        resetPreview();
        updateCollection();
    });
    const auto updateView = [this,detail,tree,chooseCurrent,fileLabel,filterLabel,updateCollection,
                             resultHint=result_->placeholderText(),hint,draftHint=hint->text()] {
        resetPreview();
        const auto id = view_->currentData().toString();
        const bool needsPath = ReaViews::needsFile(id), directory = ReaViews::needsDirectory(id);
        const bool il = id=="il", pair = ReaViews::needsOther(id);
        const auto* material = ReaCatalogLabels::managedInput(id);
        const bool official = group_->currentIndex()>0;
        const bool collection = id=="inspect_analysis_view";
        if (collection) {
            const QSignalBlocker block(collection_);
            collection_->setCurrentIndex(0);
            filterLabel->setBuddy(collection_);
        } else filterLabel->setBuddy(query_);
        hint->setText(material ? QStringLiteral("Alt+1 选择程序集，Alt+2 选择 JSON 资料。草稿仅附两条项目相对路径，不含资料内容或预览结果。") :
                      collection ? QStringLiteral("草稿保留所选分析内容，不含筛选词和预览结果。编辑后可手动发送。") : draftHint);
        if (id=="inventory") {
            const QSignalBlocker filterSignals(availableOnly_), allSignals(allPlatforms_);
            availableOnly_->setChecked(false);
            allPlatforms_->setChecked(false);
        }
        availableOnly_->setVisible(id=="inventory");
        allPlatforms_->setVisible(id=="inventory");
        const auto* entry = ReaViews::officialEntry(id);
        detail->setText(entry ? ReaCatalogLabels::inputLabel(id)+QStringLiteral(" · ")+ReaCatalogLabels::describe({},id).description
                              : view_->currentData(Qt::ToolTipRole).toString());
        view_->setToolTip(view_->currentData(Qt::ToolTipRole).toString().toHtmlEscaped());
        updateCollection();
        if (il) detail->setText(QStringLiteral("按类型或方法名筛选，点击方法查看 IL 指令"));
        if (id=="compare") detail->setText(QStringLiteral("比较新旧版公开类型和方法。选中下方目标后，从文件树选择程序集。"));
        if (id=="inventory") detail->setText(QStringLiteral("默认显示当前平台。点击绿色名称可本地预览，技能、会话指南和仅资料条目只提供说明。"));
        if (needsPath && directory!=directoryMode_) {
            // Remember the last file and subdirectory independently.
            auto previous = path_->text();
            path_->setText(alternatePath_);
            alternatePath_ = previous;
            directoryMode_ = directory;
        }
        fileLabel->setVisible(needsPath && !pair);
        fileLabel->setText(directory ? QStringLiteral("项目子目录") : QStringLiteral("项目文件"));
        updateFileInputs(id);
        chooseCurrent->setEnabled(material!=nullptr);
        if (material) query_->setToolTip(QStringLiteral("仅筛选本地摘要条目，各页保留 REA 的结论。筛选词不会写入草稿。"));
        tree->setAccessibleName(directory ? QStringLiteral("选择当前项目内的子目录") : QStringLiteral("当前项目的文件"));
        tree->setAccessibleDescription(material ? QStringLiteral("Alt+1 选择程序集，Alt+2 选择%1 JSON，用方向键和回车选择文件。").arg(material->name) : QString{});
        tree->setVisible(needsPath && tree->model());
        filterLabel->setText(collection ? QStringLiteral("分析内容") : il ? QStringLiteral("筛选方法") :
                             id=="inventory" ? QStringLiteral("查找工具") : QStringLiteral("筛选条目"));
        if (il) query_->setPlaceholderText(QStringLiteral("可选，按类型或方法名查找，如 Calculator 或 Add"));
        if (id=="inventory") query_->setPlaceholderText(QStringLiteral("搜索名称、分组、用途、支持范围或工具 ID"));
        inspect_->setText(official ? QStringLiteral("运行官方工具") : needsPath ? QStringLiteral("本地分析") : QStringLiteral("查询目录"));
        result_->setAccessibleName(material ? ReaViews::label(id)+QStringLiteral(" · 只读摘要") : QStringLiteral("本地分析结果"));
        result_->setPlaceholderText(resultHint);
        if (!preview_) return;
        if (id=="inventory") inventorySearch_->start();
        if (il) result_->setPlaceholderText(QStringLiteral("选择 .NET 托管 DLL 或 EXE，点击“本地分析”列出方法，再点击方法名查看 IL 指令。"));
        if (official) {
            if (collection) result_->setPlaceholderText(QStringLiteral("选择分析内容和匹配的项目文件，点击“运行官方工具”分页查看结果。"));
            else if (!needsPath) result_->setPlaceholderText(QStringLiteral("无需选择文件。点击“运行官方工具”查看本地运行参数。"));
            else if (directory) result_->setPlaceholderText(QStringLiteral("选中项目子目录，再点击“运行官方工具”。不能选择项目根目录。"));
            else if (material) result_->setPlaceholderText(QStringLiteral("分别选择程序集与%1，再点击“运行官方工具”。\n\n%2")
                .arg(material->name,material->format));
            else if (pair) result_->setPlaceholderText(QStringLiteral("从文件树分别选择基准文件和对比文件，再点击“运行官方工具”。"));
            else result_->setPlaceholderText(QStringLiteral("选择项目文件，再点击“运行官方工具”。"));
        }
        else if (pair) result_->setPlaceholderText(QStringLiteral("选择基准文件和对比文件，点击“本地分析”查看公开 API 的变化。"));
        else if (!needsPath) result_->setPlaceholderText(QStringLiteral("点击“查询目录”查看列表。可按名称或分组筛选。"));
    };
    connect(view_, &QComboBox::currentIndexChanged, this,updateView);
    connect(group_, &QComboBox::currentIndexChanged, this,[this,updateView] {
        populateViews();
        updateView();
    });
    const auto openDirectory = [this](const QString& id) {
        group_->setCurrentIndex(0);
        view_->setCurrentIndex(view_->findData(id));
        query_->clear();
        query_->setFocus();
        this->preview();
    };
    connect(catalog, &QPushButton::clicked, this, [openDirectory] { openDirectory("catalog"); });
    connect(inventory, &QPushButton::clicked, this, [openDirectory] { openDirectory("inventory"); });
    resize(QSize(980, 680).boundedTo(screen()->availableGeometry().size() - QSize(40, 80)));

    auto* files = new QFileSystemModel(tree);
    files->setReadOnly(true);
    files->setOptions(QFileSystemModel::DontWatchForChanges | QFileSystemModel::DontResolveSymlinks |
                      QFileSystemModel::DontUseCustomDirectoryIcons);
    files->setFilter(QDir::AllDirs | QDir::Files | QDir::NoDotAndDotDot | QDir::NoSymLinks);
    const auto rootIndex = files->setRootPath(root_);
    auto* visible = new ProjectFiles(tree);
    visible->setSourceModel(files);
    const auto index = visible->mapFromSource(rootIndex);
    if (index.isValid()) {
        tree->setModel(visible);
        tree->setRootIndex(index);
        for (int i = 1; i < visible->columnCount(); ++i) tree->hideColumn(i);
        const auto choose = [this, files, visible](const QModelIndex& current) {
            const auto id = view_->currentData().toString();
            if (!current.isValid() || !ReaViews::needsFile(id)) return;
            const auto source = visible->mapToSource(current);
            if (files->isDir(source)!=ReaViews::needsDirectory(id)) return;
            auto* input = ReaViews::needsOther(id) && otherTarget_->isChecked() ? other_ : path_;
            input->setText(QDir(root_).relativeFilePath(files->filePath(source)));
        };
        connect(tree->selectionModel(), &QItemSelectionModel::currentChanged, this,choose);
        connect(tree, &QTreeView::clicked, this,choose);
        connect(chooseCurrent, &QShortcut::activated, this, [tree,choose] { choose(tree->currentIndex()); });
    }
    updateView();
    path_->setFocus();
}

void ReaAnalysisDialog::resizeEvent(QResizeEvent* event) {
    QDialog::resizeEvent(event);
    if (selector_) selector_->setDirection(width()<800 ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
    const auto orientation = width() < 620 ? Qt::Vertical : Qt::Horizontal;
    if (split_ && split_->orientation()!=orientation) {
        split_->setOrientation(orientation);
        split_->setSizes({280, 540});
    }
}

bool ReaAnalysisDialog::eventFilter(QObject* watched, QEvent* event) {
    if (event->type()==QEvent::FocusIn && ReaViews::needsOther(view_->currentData().toString())) {
        if (watched==path_) baseTarget_->setChecked(true);
        if (watched==other_) otherTarget_->setChecked(true);
    }
    return QDialog::eventFilter(watched,event);
}

QString ReaAnalysisDialog::projectTarget(QLineEdit* input, bool directory) {
    auto relative = QDir::fromNativeSeparators(input->text());
    if (QDir::isAbsolutePath(relative) && !relative.startsWith("//"))
        relative = QDir(root_).relativeFilePath(relative);
    // This is picker feedback only. InspectLocal enforces the project binding
    // and verifies the opened file, including mapped drives, for every request.
    bool verified = !relative.isEmpty() && !QDir::isAbsolutePath(relative) && !relative.contains(':')
                    && !relative.contains('\\') && !relative.contains(QChar::Null);
    QDir parent(root_);
    const auto parts = relative.split('/');
    for (qsizetype i = 0; verified && i < parts.size(); ++i) {
        const auto& name = parts.at(i);
        if (name.isEmpty() || !allowedName(name)) { verified = false; break; }
        const QFileInfo info(parent.filePath(name));
        verified = !info.isSymLink() && !info.isJunction() && info.isReadable() &&
                   (directory || i + 1 < parts.size() ? info.isDir() : info.isFile());
        parent.setPath(info.filePath());
    }
    if (!verified) {
        const auto target = directory ? QStringLiteral("子目录") : input==other_ ? otherTarget_->text() :
            ReaViews::needsOther(view_->currentData().toString()) ? baseTarget_->text() : QStringLiteral("文件");
        error_->setText(QStringLiteral("请选择当前项目内可读取的%1。不能使用项目根目录、链接、受限路径或项目外路径。").arg(target));
        error_->show();
        input->setFocus();
        return {};
    }
    return relative;
}

QJsonObject ReaAnalysisDialog::arguments() {
    if (root_.isEmpty()) return {};
    error_->hide();
    const auto id = view_->currentData().toString();
    QJsonObject args{{"view",id}};
    if (id=="inspect_analysis_view") {
        const auto key = collection_->currentData().toString();
        const auto* selected = ReaViews::selection(key);
        if (!selected || selected->selector!=key) {
            error_->setText(QStringLiteral("请选择一种支持的分析内容。"));
            error_->show();
            collection_->setFocus();
            return {};
        }
        args["query"] = key;
    }
    if (!ReaViews::needsFile(id)) return args;
    const auto path = projectTarget(path_, ReaViews::needsDirectory(id));
    if (path.isEmpty()) return {};
    args["path"] = path;
    if (ReaViews::needsOther(id)) {
        const auto other = projectTarget(other_);
        if (other.isEmpty()) return {};
        args["other"] = other;
    }
    return args;
}

void ReaAnalysisDialog::setBusy(bool busy) {
    inspect_->setEnabled(!busy && preview_ && !root_.isEmpty());
    cancel_->setVisible(busy);
    pages_->setEnabled(!busy);
}

void ReaAnalysisDialog::resetPreview() {
    inventorySearch_->stop();
    if (running_) running_->store(true);
    running_.reset();
    setBusy(false);
    pages_->hide();
    inventoryLinks_.clear();
    method_.clear();
    fileSha256_.clear();
    listOffsets_ = {0};
    instructionOffsets_ = {0};
    nextOffset_ = -1;
    result_->clear();
    error_->hide();
}

void ReaAnalysisDialog::preview() {
    resetPreview();
    loadPage();
}

void ReaAnalysisDialog::loadPage() {
    if (!isVisible() || !preview_ || running_) return;
    auto args = arguments();
    if (args.isEmpty()) {
        pages_->hide();
        result_->clear();
        return;
    }
    args["limit"] = limit_->currentData().toInt();
    if (!method_.isEmpty()) {
        args["method"] = method_;
        args["expected_sha256"] = fileSha256_;
    } else if (args["view"]=="inspect_analysis_view") {
        const auto selector = args["query"].toString();
        const auto* selected = ReaViews::selection(selector);
        if (selected->named && !query_->text().isEmpty()) {
            const auto available = query_->maxLength()-selector.size()-1;
            const auto query = selector+":"+query_->text();
            if (query.size()>query_->maxLength() || ReaViews::selection(query)!=selected) {
                error_->setText(QStringLiteral("请填写有效的精确名称（最多 %1 个字符），或留空查看全部。").arg(available));
                error_->show();
                query_->setFocus();
                return;
            }
            args["query"] = query;
        } else if (selected==ReaViews::selection({})) args.remove("query");
    } else {
        auto query = query_->text();
        if (args["view"]=="inventory") {
            const auto prefix = availableOnly_->isChecked() ? QStringLiteral("available:") :
                                allPlatforms_->isChecked() ? QStringLiteral("all:") : QString{};
            if (prefix.isEmpty() && (query.trimmed().startsWith("all:",Qt::CaseInsensitive) ||
                                     query.trimmed().startsWith("available:",Qt::CaseInsensitive))) {
                error_->setText(QStringLiteral("请使用上方的目录选项选择范围，搜索框只需输入关键词。"));
                error_->show();
                return;
            }
            if (query.size()+prefix.size()>query_->maxLength()) {
                error_->setText(QStringLiteral("当前目录范围内，筛选词最多 %1 个字符。").arg(query_->maxLength()-prefix.size()));
                error_->show();
                query_->setFocus();
                return;
            }
            query.prepend(prefix);
        }
        if (!query.isEmpty()) args["query"] = query;
    }
    // Type filters belong to this preview and its pages only. Never include
    // pasted names in the draft or send them for unrelated collections.
    const auto addNames = [this,&args](QLineEdit* field,const QString& key) {
        if (field->text().isEmpty()) return true;
        static const QRegularExpression control(QStringLiteral(R"(\p{Cc})"));
        QJsonArray names;
        const auto entries = field->text().replace(u'；',u';').split(u';');
        for (const auto& raw : entries) {
            const auto name = raw.trimmed();
            if (name.isEmpty() || name.size()>ReaViews::MaxFilterNameUnits || control.match(raw).hasMatch()) {
                error_->setText(QStringLiteral("请用分号分隔完整类型名称。名称不能为空、含控制字符或超过 %1 个字符。")
                    .arg(ReaViews::MaxFilterNameUnits));
                error_->show();
                field->setFocus();
                return false;
            }
            if (!names.contains(name)) names.append(name);
            if (names.size()>ReaViews::MaxFilterNames) {
                error_->setText(QStringLiteral("每项筛选最多填写 %1 个不同的类型名称。").arg(ReaViews::MaxFilterNames));
                error_->show();
                field->setFocus();
                return false;
            }
        }
        args[key] = names;
        return true;
    };
    const auto view = args.value("view").toString(), query = args.value("query").toString();
    if (ReaViews::allowsTypeNames(view,query) && !addNames(typeNames_,"type_names")) return;
    if (ReaViews::allowsDeclaringTypes(view,query) && !addNames(declaringTypes_,"declaring_types")) return;
    if (offsets().last()) args["offset"] = offsets().last();
    running_ = std::make_shared<std::atomic_bool>(false);
    inventoryLinks_.clear();
    setBusy(true);
    result_->setPlainText(args["view"]=="inventory" ? QStringLiteral("正在查询官方目录…") : QStringLiteral("等待本地 REA 服务返回分析结果…"));
    const QPointer<ReaAnalysisDialog> dialog(this);
    // Token identity also handles A -> B -> A while a worker is still completing.
    preview_->InspectLocal(projectId_, args, running_, [dialog, args, token=running_](bool ok, const QString& body) {
        if (!dialog || !dialog->isVisible() || dialog->running_!=token) return;
        dialog->running_.reset();
        dialog->setBusy(false);
        if (token->load()) {
            dialog->resetPreview();
            dialog->result_->setPlainText(QStringLiteral("本次分析已取消，请重新核对项目和文件。"));
            return;
        }
        const bool instructions = !dialog->method_.isEmpty();
        const auto data = QJsonDocument::fromJson(body.toUtf8()).object();
        const auto* collection = args["view"]=="inspect_analysis_view" ? ReaViews::selection(args["query"].toString()) : nullptr;
        if (ok && collection && (data["selector"]!=collection->selector || data["producer"]!=collection->producer)) {
            dialog->resetPreview();
            dialog->result_->setPlainText(QStringLiteral("分析结果与所选内容或来源不符，请重新分析。"));
            return;
        }
        if (args["view"]=="il" || args["view"]=="inspect_analysis_view") {
            const auto digest = data["sha256"].toString();
            static const QRegularExpression sha256(QStringLiteral(R"(\A[0-9a-f]{64}\z)"));
            // Never combine pages or resolve a MethodDef across file versions.
            if (data["code"]=="VERSION_CHANGED" ||
                (ok && (!sha256.match(digest).hasMatch() ||
                        (!dialog->fileSha256_.isEmpty() && dialog->fileSha256_ != digest)))) {
                dialog->resetPreview();
                dialog->result_->setPlainText(QStringLiteral("文件已变化或无法核对版本，请重新分析并刷新列表。"));
                return;
            }
            if (ok) dialog->fileSha256_ = digest;
        }
        const auto& offsets = dialog->offsets();
        dialog->nextOffset_ = ok ? data.value("next_offset").toInt(-1) : -1;
        dialog->previous_->setEnabled(offsets.size()>1);
        dialog->next_->setEnabled(dialog->nextOffset_>offsets.last());
        dialog->back_->setVisible(instructions);
        const auto prefix = instructions ? QStringLiteral("指令 · ") : args["view"]=="il" ? QStringLiteral("方法 · ") :
            collection ? collection->label+QStringLiteral(" · ") : QString{};
        auto page = prefix+QStringLiteral("第 %1 页").arg(offsets.size());
        if (ok && (args["view"]=="inventory" || collection) && data["total"].toInt()>0)
            page += QStringLiteral(" · 共 %1 项").arg(data["total"].toInt());
        dialog->page_->setText(page);
        dialog->pages_->setVisible(instructions || offsets.size()>1 || dialog->next_->isEnabled());
        dialog->result_->setHtml(ReaResult::reaResult(args,data,!ok,dialog->inventoryLinks_));
    },previewSession_);
}

void ReaAnalysisDialog::accept() {
    if (!isVisible() || !insert_->isEnabled()) return;
    const auto args = arguments();
    if (args.isEmpty()) return;
    const auto id = args["view"].toString();
    if (const auto* tool = ReaViews::officialEntry(id)) {
        const auto request = QStringLiteral("请通过 REA MCP 的 rea_inspect 使用官方视图“%2”（view=%1）").arg(tool->id,tool->label);
        if (id=="inspect_analysis_view") {
            const auto* selected = ReaViews::selection(args["query"].toString());
            request_ = request + QStringLiteral("查看当前项目文件“%1”的%2（query=%3）。仅做只读静态分析，不运行文件。")
                .arg(args["path"].toString(),selected->label,selected->selector);
        } else if (const auto* material=ReaCatalogLabels::managedInput(id)) {
            request_ = request + QStringLiteral("处理当前项目的托管程序集“%1”和%2 JSON“%3”。按 REA 回执概括%4，说明未核实之处。"
                "仅做只读静态分析，不运行文件，不复述资料正文、源码、地址、路径或备注。")
                .arg(args["path"].toString(),material->name,args["other"].toString(),material->result);
        } else if (!ReaViews::needsFile(id)) {
            request_ = request + QStringLiteral("查看本地运行参数，无需选择文件。");
        } else {
            const auto target = ReaViews::needsOther(id)
                ? QStringLiteral("基准文件“%1”和对比文件“%2”").arg(args["path"].toString(),args["other"].toString())
                : (ReaViews::needsDirectory(id) ? QStringLiteral("子目录“%1”") : QStringLiteral("文件“%1”")).arg(args["path"].toString());
            request_ = request + QStringLiteral("分析当前项目中的%1。仅做只读静态分析，概括结果，不运行文件。").arg(target);
        }
    } else if (!ReaViews::needsFile(id)) {
        if (id=="catalog")
            request_=QStringLiteral("请用 REA 查询可用视图和本地运行时信息（view=catalog）。");
        else if (availableOnly_->isChecked())
            request_=QStringLiteral("请用 REA 查询官方工具目录，只列出本地可调用的工具（view=inventory，query=available:）。");
        else
            request_=QStringLiteral("请用 REA 查询官方工具目录，按分组概括工具名称和可调用状态（view=inventory）。");
    } else if (id=="compare") {
        request_ = QStringLiteral("请用 REA 对比项目中的两个 .NET 程序集，从旧版“%1”到新版“%2”，概括公开 API 的变化。"
                                  "仅做只读静态分析，不运行文件。").arg(args["path"].toString(),args["other"].toString());
    } else {
        auto target = ReaViews::label(id);
        if (id=="il")
            target += method_.isEmpty() ? QStringLiteral(" 方法列表")
                : QStringLiteral(" 指令（方法 %1，expected_sha256=%2）").arg(method_, fileSha256_);
        request_ = QStringLiteral("请用 REA 查看当前项目中二进制文件“%1”的%2。仅做只读静态分析，概括结果，不运行文件。")
                       .arg(args["path"].toString(), target);
    }
    QDialog::accept();
}

void ReaAnalysisDialog::done(int result) {
    resetPreview();
    QDialog::done(result);
}

ReaAnalysisDialog::~ReaAnalysisDialog() {
    if (running_) running_->store(true);
}
