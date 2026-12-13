#include "ReaAnalysisDialog.h"
#include "IReaPreview.h"
#include "ProjectToolPresentation.h"
#include "ToolReceiptPresentation.h"
#include "../../Modules/Shared/TicketPaths.h"

#include <QComboBox>
#include <QDialogButtonBox>
#include <QFileSystemModel>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QPushButton>
#include <QScreen>
#include <QSortFilterProxyModel>
#include <QSplitter>
#include <QTextBrowser>
#include <QTreeView>
#include <QVBoxLayout>

namespace {
bool allowedName(const QString& path) {
    static const QRegularExpression sensitive(QStringLiteral(
        R"((?:^|/)(?:secrets?|tokens?|passwords?|auth|keystore|wallet)(?:[./]|$)|\.(?:kdbx|keystore|ppk)$)"),
        QRegularExpression::CaseInsensitiveOption);
    return TicketPaths::allowedName(path) && !sensitive.match(path).hasMatch();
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

ReaAnalysisDialog::ReaAnalysisDialog(const QString& projectId, const QString& projectPath,
                                     IReaPreview* preview, QWidget* parent)
    : QDialog(parent), projectId_(projectId), preview_(preview) {
    setObjectName("reaAnalysisDialog");
    setWindowTitle(QStringLiteral("REA 分析"));
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(18, 16, 18, 16);
    layout->setSpacing(10);
    auto* description = new QLabel(QStringLiteral("本地分析无需模型。仅对当前项目中已获授权的文件做只读静态分析，不运行文件。"));
    description->setWordWrap(true);
    layout->addWidget(description);

    auto* options = new QHBoxLayout;
    path_ = new QLineEdit;
    path_->setObjectName("reaFilePath");
    path_->setAccessibleName(QStringLiteral("相对项目根目录的文件路径"));
    path_->setPlaceholderText(QStringLiteral("选择二进制文件或输入项目相对路径，如 bin/app.exe"));
    options->addWidget(path_, 1);
    auto* label = new QLabel(QStringLiteral("视图"));
    view_ = new QComboBox;
    view_->setObjectName("reaView");
    view_->setAccessibleName(QStringLiteral("分析视图"));
    label->setBuddy(view_);
    for (const auto key : {"overview", "strings", "imports", "exports"})
        view_->addItem(ProjectToolPresentation::reaViewName(key), QString::fromLatin1(key));
    options->addWidget(label);
    options->addWidget(view_);
    layout->addLayout(options);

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
    filter->addWidget(filterLabel);
    filter->addWidget(query_, 1);
    auto* localOnly = new QLabel(QStringLiteral("仅用于本地预览"));
    localOnly->setObjectName("muted");
    filter->addWidget(localOnly);
    layout->addLayout(filter);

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
    split_->addWidget(tree);
    result_ = new QTextBrowser;
    result_->setObjectName("reaPreviewResult");
    result_->setAccessibleName(QStringLiteral("本地分析结果"));
    result_->setReadOnly(true);
    result_->setOpenExternalLinks(false);
    result_->setOpenLinks(false);
    result_->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    result_->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    result_->setMinimumSize(160, 115);
    result_->document()->setDocumentMargin(12);
    result_->setPlaceholderText(preview_ ? QStringLiteral("选择文件和视图，点击“本地分析”在此查看结果。")
                                         : QStringLiteral("当前未加载本地分析模块。仍可将分析请求插入草稿。"));
    split_->addWidget(result_);
    split_->setSizes({280, 540});
    layout->addWidget(split_, 1);
    error_ = new QLabel;
    error_->setObjectName("reaError");
    error_->setTextFormat(Qt::PlainText);
    error_->setWordWrap(true);
    error_->hide();
    layout->addWidget(error_);
    auto* hint = new QLabel(QStringLiteral("想向 Agent 提问？插入草稿只会追加文件路径和分析要求，编辑后再手动发送。"));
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
    connect(path_, &QLineEdit::textChanged, this, &ReaAnalysisDialog::resetPreview);
    connect(query_, &QLineEdit::textChanged, this, &ReaAnalysisDialog::resetPreview);
    connect(view_, &QComboBox::currentIndexChanged, this, &ReaAnalysisDialog::resetPreview);
    resize(QSize(860, 560).boundedTo(screen()->availableGeometry().size() - QSize(40, 80)));

    const auto local = QDir::fromNativeSeparators(projectPath);
    if (QDir::isAbsolutePath(local) && !local.startsWith("//") && !local.startsWith(':') &&
        !ProjectFileAccess::isLink(QFileInfo(local))) root_ = QFileInfo(local).canonicalFilePath();
    if (root_.isEmpty() || root_.startsWith("//") || !QFileInfo(root_).isDir()) {
        root_.clear();
        inspect_->setEnabled(false);
        insert->setEnabled(false);
        path_->setEnabled(false);
        query_->setEnabled(false);
        view_->setEnabled(false);
        error_->setText(QStringLiteral("当前项目的本地目录不可用，请重新选择项目。"));
        error_->show();
        return;
    }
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
        connect(tree->selectionModel(), &QItemSelectionModel::currentChanged, this,
                [this, files, visible](const QModelIndex& current) {
            if (!current.isValid()) return;
            const auto source = visible->mapToSource(current);
            if (files->isDir(source)) path_->clear();
            else path_->setText(QDir(root_).relativeFilePath(files->filePath(source)));
        });
    } else tree->hide();
    path_->setFocus();
}

void ReaAnalysisDialog::resizeEvent(QResizeEvent* event) {
    QDialog::resizeEvent(event);
    const auto orientation = width() < 620 ? Qt::Vertical : Qt::Horizontal;
    if (split_ && split_->orientation()!=orientation) {
        split_->setOrientation(orientation);
        split_->setSizes({280, 540});
    }
}

QJsonObject ReaAnalysisDialog::arguments() {
    if (root_.isEmpty()) return {};
    auto relative = QDir::fromNativeSeparators(path_->text());
    if (QDir::isAbsolutePath(relative) && !relative.startsWith("//"))
        relative = QDir(root_).relativeFilePath(relative);
    // Only look up project file metadata here. The tool verifies the opened file independently.
    const bool allowed = TicketPaths::safeRelative(relative) && allowedName(relative);
    const auto file = allowed ? ProjectFileAccess::resolve(root_, relative) : QString{};
    const QFileInfo info(file);
    if (file.isEmpty() || !info.isFile() || !info.isReadable() ||
        !ProjectFileAccess::within(root_, info.canonicalFilePath())) {
        error_->setText(QStringLiteral("请选择当前项目内可读取的本地文件。不能使用链接、受限路径或项目外文件。"));
        error_->show();
        path_->setFocus();
        return {};
    }
    error_->hide();
    return {{"path", relative}, {"view", view_->currentData().toString()}};
}

void ReaAnalysisDialog::setBusy(bool busy) {
    inspect_->setEnabled(!busy && preview_ && !root_.isEmpty());
    cancel_->setVisible(busy);
}

void ReaAnalysisDialog::resetPreview() {
    if (running_) running_->store(true);
    running_.reset();
    setBusy(false);
    result_->clear();
    error_->hide();
}

void ReaAnalysisDialog::preview() {
    if (!isVisible() || !preview_ || running_) return;
    resetPreview();
    auto args = arguments();
    if (args.isEmpty()) return;
    args["limit"] = 64;
    if (!query_->text().isEmpty()) args["query"] = query_->text();
    running_ = std::make_shared<std::atomic_bool>(false);
    setBusy(true);
    result_->setPlainText(QStringLiteral("正在本地分析…"));
    const QPointer<ReaAnalysisDialog> dialog(this);
    // Token identity also handles A -> B -> A while a worker is still completing.
    preview_->InspectLocal(projectId_, args, running_, [dialog, args, token=running_](bool ok, const QString& body) {
        if (!dialog || dialog->running_!=token) return;
        dialog->running_.reset();
        dialog->setBusy(false);
        if (token->load()) {
            dialog->result_->setPlainText(QStringLiteral("本次分析已取消，请重新核对项目和文件。"));
            return;
        }
        dialog->result_->setHtml(ToolReceiptPresentation::reaResult(args, body, !ok));
    });
}

void ReaAnalysisDialog::accept() {
    if (!isVisible()) return;
    const auto args = arguments();
    if (args.isEmpty()) return;
    request_ = QStringLiteral("请用 REA 查看当前项目中二进制文件“%1”的%2。仅做只读静态分析，概括结果，不运行文件。")
                   .arg(args["path"].toString(), view_->currentText());
    QDialog::accept();
}

void ReaAnalysisDialog::done(int result) {
    resetPreview();
    QDialog::done(result);
}

ReaAnalysisDialog::~ReaAnalysisDialog() {
    if (running_) running_->store(true);
}
