#include "ReaAnalysisDialog.h"
#include "IReaPreview.h"
#include "InputComposition.h"
#include "ReaViews.h"
#include "ToolReceiptPresentation.h"
#include "../../Modules/Shared/ProjectOutputPath.h"
#include "../../Modules/Shared/SessionDirectories.h"
#include "../../Modules/Shared/TicketPaths.h"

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
#include <QSignalBlocker>
#include <QSortFilterProxyModel>
#include <QSplitter>
#include <QTextBrowser>
#include <QTimer>
#include <QTreeView>
#include <QUrl>
#include <QVBoxLayout>

namespace {
bool allowedName(const QString& path) {
    static const QRegularExpression sensitive(QStringLiteral(
        R"((?:^|/)(?:secrets?|tokens?|passwords?|auth|keystore|wallet)(?:[./]|$)|\.(?:kdbx|keystore|ppk)$)"),
        QRegularExpression::CaseInsensitiveOption);
    return TicketPaths::allowedName(path) && !ProjectOutputPath::isReserved(path) && !sensitive.match(path).hasMatch();
}

// QFileSystemModel loads one directory at a time. The picker never changes its root.
class ProjectFiles final : public QSortFilterProxyModel {
public:
    explicit ProjectFiles(QObject* parent) : QSortFilterProxyModel(parent) {}
private:
    bool filterAcceptsRow(int row, const QModelIndex& parent) const override {
        const auto* files = static_cast<QFileSystemModel*>(sourceModel());
        if (!ProjectFileAccess::within(files->rootPath(), files->filePath(parent))) return true;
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
        if (official && entry.group!=group) continue;
        auto title = entry.label;
        if (!official && !title.startsWith(entry.group)) title.prepend(entry.group+QStringLiteral(" · "));
        view_->addItem(title,entry.id);
        const auto tip = official ? entry.id+QStringLiteral(" · ")+entry.description : entry.description;
        view_->setItemData(view_->count()-1,tip,Qt::ToolTipRole);
    }
    if (!official) view_->setCurrentIndex(view_->findData("overview"));
}

ReaAnalysisDialog::ReaAnalysisDialog(const AgentProject& project, IReaPreview* preview, QWidget* parent)
    : QDialog(parent), projectId_(project.id), rootDriveIdentity_(project.rootDriveIdentity), preview_(preview) {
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
    auto* description = new QLabel(QStringLiteral("仅查看已获授权的项目内容和本地运行参数，不执行目标，不调用模型。"));
    description->setObjectName("muted");
    description->setWordWrap(true);
    auto* catalog = new QPushButton(QStringLiteral("可用视图"));
    catalog->setObjectName("reaCatalogButton");
    catalog->setToolTip(QStringLiteral("查看已接入的分析视图和本地运行时信息，无需选择文件。"));
    catalog->setAutoDefault(false);
    auto* inventory = new QPushButton(QStringLiteral("官方目录"));
    inventory->setObjectName("reaInventoryButton");
    inventory->setAutoDefault(false);
    inventory->setToolTip(QStringLiteral("搜索已接入的官方工具和用途。取消“只看可调用”可查看完整索引。"));
    header->addWidget(title);
    header->addWidget(status, 0, Qt::AlignVCenter);
    header->addWidget(description, 1);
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
        if (group_->findData(tool.group)<0)
            group_->addItem(QStringLiteral("官方 · ")+tool.group,tool.group);
    }
    view_ = new QComboBox;
    view_->setObjectName("reaView");
    view_->setAccessibleName(QStringLiteral("分析视图或已接入的官方工具"));
    view_->setMaxVisibleItems(10);
    view_->setSizeAdjustPolicy(QComboBox::AdjustToContents);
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
    selector_->addLayout(views);
    selector_->addWidget(detail,1);
    options->addWidget(label,0,0);
    options->addLayout(selector_,0,1);

    path_ = new QLineEdit;
    path_->setObjectName("reaFilePath");
    path_->setAccessibleName(QStringLiteral("相对项目根目录的文件路径"));
    auto* fileLabel = new QLabel(QStringLiteral("项目文件"));
    fileLabel->setBuddy(path_);
    other_ = new QLineEdit;
    other_->setObjectName("reaOtherPath");
    other_->setAccessibleName(QStringLiteral("对比文件的项目相对路径"));
    other_->setPlaceholderText(QStringLiteral("选择对比文件或输入项目相对路径"));
    baseTarget_ = new QRadioButton(QStringLiteral("基准文件"));
    otherTarget_ = new QRadioButton(QStringLiteral("对比文件"));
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
    filter->addWidget(query_, 1);
    availableOnly_ = new QCheckBox(QStringLiteral("只看可调用"));
    availableOnly_->setObjectName("reaAvailableOnly");
    availableOnly_->setChecked(true);
    availableOnly_->setToolTip(QStringLiteral("取消勾选可同时查阅未接入的官方工具。仅索引条目不可运行。"));
    availableOnly_->setEnabled(preview_ != nullptr);
    filter->addWidget(availableOnly_);
    limit_ = new QComboBox;
    limit_->setObjectName("reaPageSize");
    limit_->setAccessibleName(QStringLiteral("每页显示条目数"));
    for (const auto size : {8,16,32,64}) limit_->addItem(QStringLiteral("每页 %1 条").arg(size),size);
    limit_->setCurrentIndex(limit_->findData(64));
    limit_->setEnabled(preview_ != nullptr);
    filter->addWidget(limit_);
    options->addWidget(filterLabel,3,0);
    options->addLayout(filter,3,1);
    layout->addLayout(options);

    split_ = new QSplitter(Qt::Horizontal);
    split_->setChildrenCollapsible(false);
    auto* tree = new QTreeView;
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
            if (!tool || url.toString()!="rea-official:"+tool->id) return;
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
            !assemblySha256_.isEmpty() && match.hasMatch()) {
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
    auto* insert = buttons->addButton(QStringLiteral("插入草稿"), QDialogButtonBox::ActionRole);
    insert->setObjectName("reaInsertButton");
    insert->setAutoDefault(false);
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
    connect(insert, &QPushButton::clicked, this, &ReaAnalysisDialog::accept);
    connect(inspect_, &QPushButton::clicked, this, &ReaAnalysisDialog::preview);
    connect(cancel_, &QPushButton::clicked, this, [this] {
        resetPreview();
        result_->setPlainText(QStringLiteral("已取消本地分析。"));
    });
    for (auto* field : {path_,other_,query_}) new InputComposition(field);
    for (auto* field : {path_,other_})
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
    connect(availableOnly_, &QCheckBox::toggled, this,updateFilter);
    connect(limit_, &QComboBox::currentIndexChanged, this,updateFilter);
    const auto updateView = [this,detail,tree,fileLabel,filterLabel,filterHint=query_->placeholderText(),
                             resultHint=result_->placeholderText()] {
        resetPreview();
        const QSignalBlocker querySignals(query_);
        query_->clear();
        const auto id = view_->currentData().toString();
        const bool needsPath = ReaViews::needsFile(id), directory = ReaViews::needsDirectory(id);
        const bool il = id=="il", compare = ReaViews::needsOther(id);
        const bool official = group_->currentIndex()>0;
        if (id=="inventory") {
            const QSignalBlocker filterSignals(availableOnly_);
            availableOnly_->setChecked(true);
        }
        availableOnly_->setVisible(id=="inventory");
        detail->setText(view_->currentData(Qt::ToolTipRole).toString());
        if (il) detail->setText(QStringLiteral("按类型或方法名筛选，点击方法查看 IL 指令"));
        if (id=="compare") detail->setText(QStringLiteral("比较新旧版公开类型和方法。选中下方目标后，从文件树选择程序集。"));
        if (id=="inventory") detail->setText(QStringLiteral("点击工具名仅切换选择。确认后点击“运行官方工具”。仅索引条目不可运行。"));
        if (needsPath && directory!=directoryMode_) {
            // Remember the last file and subdirectory independently.
            auto previous = path_->text();
            path_->setText(alternatePath_);
            alternatePath_ = previous;
            directoryMode_ = directory;
        }
        fileLabel->setVisible(needsPath && !compare);
        fileLabel->setText(directory ? QStringLiteral("项目子目录") : QStringLiteral("项目文件"));
        path_->setVisible(needsPath);
        path_->setAccessibleName(directory ? QStringLiteral("相对项目根目录的子目录路径") : QStringLiteral("相对项目根目录的文件路径"));
        path_->setPlaceholderText(directory ? QStringLiteral("选择项目内的子目录，或输入相对目录，如 build/app") :
                                  compare ? QStringLiteral("选择基准文件或输入项目相对路径")
                                          : QStringLiteral("从文件树选择，或输入项目相对路径，如 bin/app.exe"));
        baseTarget_->setVisible(compare);
        otherTarget_->setVisible(compare);
        other_->setVisible(compare);
        if (compare) (path_->text().isEmpty() ? baseTarget_ : otherTarget_)->setChecked(true);
        tree->setAccessibleName(directory ? QStringLiteral("选择当前项目内的子目录") : QStringLiteral("当前项目的文件"));
        tree->setVisible(needsPath && tree->model());
        filterLabel->setText(il ? QStringLiteral("筛选方法") : id=="inventory" ? QStringLiteral("查找工具") : QStringLiteral("筛选条目"));
        query_->setPlaceholderText(il ? QStringLiteral("可选，按类型或方法名查找，如 Calculator 或 Add") : filterHint);
        if (id=="inventory") query_->setPlaceholderText(QStringLiteral("搜索中文名、用途、分组或工具 ID"));
        inspect_->setText(official ? QStringLiteral("运行官方工具") : needsPath ? QStringLiteral("本地分析") : QStringLiteral("查询目录"));
        result_->setPlaceholderText(resultHint);
        if (!preview_) return;
        if (il) result_->setPlaceholderText(QStringLiteral("选择 .NET 托管 DLL 或 EXE，点击“本地分析”列出方法，再点击方法名查看 IL 指令。"));
        if (official) {
            if (!needsPath) result_->setPlaceholderText(QStringLiteral("无需选择文件。点击“运行官方工具”查看本地运行参数。"));
            else if (directory) result_->setPlaceholderText(QStringLiteral("选中项目子目录，再点击“运行官方工具”。不能选择项目根目录。"));
            else if (compare) result_->setPlaceholderText(QStringLiteral("从文件树分别选择基准文件和对比文件，再点击“运行官方工具”。"));
            else result_->setPlaceholderText(QStringLiteral("选择项目文件，再点击“运行官方工具”。"));
        }
        else if (compare) result_->setPlaceholderText(QStringLiteral("选择基准文件和对比文件，点击“本地分析”查看公开 API 的变化。"));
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
        if (id=="inventory") {
            const QSignalBlocker filterSignals(availableOnly_);
            availableOnly_->setChecked(true);
        }
        query_->clear();
        query_->setFocus();
        this->preview();
    };
    connect(catalog, &QPushButton::clicked, this, [openDirectory] { openDirectory("catalog"); });
    connect(inventory, &QPushButton::clicked, this, [openDirectory] { openDirectory("inventory"); });
    resize(QSize(920, 610).boundedTo(screen()->availableGeometry().size() - QSize(40, 80)));

    QString rootError;
    if (!SessionDirectories::checkRoot(project, rootError)) {
        updateView();
        catalog->setEnabled(false);
        inventory->setEnabled(false);
        group_->setEnabled(false);
        limit_->setEnabled(false);
        inspect_->setEnabled(false);
        insert->setEnabled(false);
        path_->setEnabled(false);
        query_->setEnabled(false);
        view_->setEnabled(false);
        error_->setText(rootError);
        error_->show();
        return;
    }
    root_ = project.path;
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

QString ReaAnalysisDialog::projectTarget(QLineEdit* input, const ProjectFileAccess::DriveBinding& drive, bool directory) {
    auto relative = QDir::fromNativeSeparators(input->text());
    if (QDir::isAbsolutePath(relative) && !relative.startsWith("//"))
        relative = QDir(root_).relativeFilePath(relative);
    // Validate the selected entry only. Do not enumerate directory contents.
    const bool allowed = relative!="." && TicketPaths::safeRelative(relative) && allowedName(relative);
    const auto path = allowed ? ProjectFileAccess::resolve(root_, relative) : QString{};
    const QFileInfo info(path);
    bool verified = false;
    if (!path.isEmpty() && path != root_ && ProjectFileAccess::within(root_, path) && info.isReadable()) {
        if (directory && info.isDir()) {
            const ProjectFileAccess::Directory opened(path, &drive);
            verified = SessionDirectories::samePath(opened.resolved, path);
        } else if (!directory && info.isFile()) {
            QFile file(path);
            verified = file.open(QIODevice::ReadOnly) && ProjectFileAccess::openedWithin(root_, file, &drive);
        }
    }
    if (!verified) {
        const auto target = directory ? QStringLiteral("子目录") : input==other_ ? QStringLiteral("对比文件") :
            ReaViews::needsOther(view_->currentData().toString()) ? QStringLiteral("基准文件") : QStringLiteral("文件");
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
    if (!ReaViews::needsFile(id)) return args;
    const auto drive = ProjectFileAccess::DriveBinding::forPath(root_);
    QString error;
    if (!SessionDirectories::checkRoot(root_, drive, rootDriveIdentity_, error)) {
        error_->setText(error);
        error_->show();
        return {};
    }
    const auto path = projectTarget(path_, drive, ReaViews::needsDirectory(id));
    if (path.isEmpty()) return {};
    args["path"] = path;
    if (ReaViews::needsOther(id)) {
        const auto other = projectTarget(other_, drive);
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
    method_.clear();
    assemblySha256_.clear();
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
        args["expected_sha256"] = assemblySha256_;
    } else {
        auto query = query_->text();
        if (args["view"]=="inventory" && availableOnly_->isChecked()) {
            const auto prefix = QStringLiteral("available:");
            if (query.size()+prefix.size()>query_->maxLength()) {
                error_->setText(QStringLiteral("只看可调用工具时，筛选词最多 %1 个字符。").arg(query_->maxLength()-prefix.size()));
                error_->show();
                query_->setFocus();
                return;
            }
            query.prepend(prefix);
        }
        if (!query.isEmpty()) args["query"] = query;
    }
    if (offsets().last()) args["offset"] = offsets().last();
    running_ = std::make_shared<std::atomic_bool>(false);
    setBusy(true);
    result_->setPlainText(args["view"]=="inventory" ? QStringLiteral("正在查询官方目录…") : QStringLiteral("正在本地分析…"));
    const QPointer<ReaAnalysisDialog> dialog(this);
    // Token identity also handles A -> B -> A while a worker is still completing.
    preview_->InspectLocal(projectId_, args, running_, [dialog, args, token=running_](bool ok, const QString& body) {
        if (!dialog || dialog->running_!=token) return;
        dialog->running_.reset();
        dialog->setBusy(false);
        if (token->load()) {
            dialog->resetPreview();
            dialog->result_->setPlainText(QStringLiteral("本次分析已取消，请重新核对项目和文件。"));
            return;
        }
        const bool instructions = !dialog->method_.isEmpty();
        const auto data = QJsonDocument::fromJson(body.toUtf8()).object();
        if (args["view"]=="il") {
            const auto digest = data["sha256"].toString();
            static const QRegularExpression sha256(QStringLiteral(R"(\A[0-9a-f]{64}\z)"));
            // A MethodDef is meaningful only for the assembly that produced the list.
            if (data["code"]=="VERSION_CHANGED" ||
                (ok && (!sha256.match(digest).hasMatch() ||
                        (!dialog->assemblySha256_.isEmpty() && dialog->assemblySha256_ != digest)))) {
                dialog->resetPreview();
                dialog->result_->setPlainText(QStringLiteral("程序集已变化或无法核对版本，请重新点击“本地分析”刷新方法列表。"));
                return;
            }
            if (ok) dialog->assemblySha256_ = digest;
        }
        const auto& offsets = dialog->offsets();
        dialog->nextOffset_ = ok ? data.value("next_offset").toInt(-1) : -1;
        dialog->previous_->setEnabled(offsets.size()>1);
        dialog->next_->setEnabled(dialog->nextOffset_>offsets.last());
        dialog->back_->setVisible(instructions);
        const auto prefix = instructions ? QStringLiteral("指令 · ") :
            args["view"]=="il" ? QStringLiteral("方法 · ") : QString{};
        dialog->page_->setText(prefix+QStringLiteral("第 %1 页").arg(offsets.size()));
        dialog->pages_->setVisible(instructions || offsets.size()>1 || dialog->next_->isEnabled());
        dialog->result_->setHtml(ToolReceiptPresentation::reaResult(args,body,!ok,false,false,true));
    });
}

void ReaAnalysisDialog::accept() {
    if (!isVisible()) return;
    const auto args = arguments();
    if (args.isEmpty()) return;
    const auto id = args["view"].toString();
    if (const auto* tool = ReaViews::officialEntry(id)) {
        const auto request = QStringLiteral("请用 REA 官方工具“%2”（rea_inspect，view=%1）").arg(tool->id,tool->label);
        if (!ReaViews::needsFile(id)) {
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
            request_=QStringLiteral("请用 REA 查询官方工具目录，只列出可调用的工具（view=inventory，query=available:）。");
        else
            request_=QStringLiteral("请用 REA 查询官方工具目录，按分组概括工具名称和可调用状态（view=inventory）。");
    } else if (id=="compare") {
        request_ = QStringLiteral("请用 REA 对比项目中的两个 .NET 程序集，从旧版“%1”到新版“%2”，概括公开 API 的变化。"
                                  "仅做只读静态分析，不运行文件。").arg(args["path"].toString(),args["other"].toString());
    } else {
        auto target = ReaViews::label(id);
        if (id=="il")
            target += method_.isEmpty() ? QStringLiteral(" 方法列表")
                : QStringLiteral(" 指令（方法 %1，expected_sha256=%2）").arg(method_, assemblySha256_);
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
