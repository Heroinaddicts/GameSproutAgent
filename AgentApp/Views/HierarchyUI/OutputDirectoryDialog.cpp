#include "OutputDirectoryDialog.h"
#include "AdditionalDirectoriesField.h"
#include "IProjectSetup.h"
#include "OutputDirectoryField.h"
#include "../../Modules/Shared/BackgroundQueue.h"
#include "../../Modules/Shared/ProjectFileAccess.h"

#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QEvent>
#include <QPointer>
#include <QScreen>
#include <QUrl>
#include <memory>

namespace {
struct DirectoryResult {
    QString error;
    std::shared_ptr<ProjectFileAccess::Directory> folder;
};

DirectoryResult checkDirectory(const QString& path, const AgentProject& project) {
    const auto root = path.left(path.indexOf('/') + 1);
    if (root.isEmpty()) return {QStringLiteral("请输入有效的目录路径。")};
    const auto drive = ProjectFileAccess::DriveBinding::forPath(path);
    if (!drive.available()) return {QStringLiteral("无法访问此磁盘。请检查盘符或网络驱动器连接。")};
    const auto expected = project.driveIdentityFor(path);
    if (!expected.isNull() && !drive.matches(expected))
        return {QStringLiteral("目录所在驱动器的映射已变化，请恢复原映射后再打开目录。")};
    const auto resolved = path == root ? root : ProjectFileAccess::resolve(root, path.mid(root.size()));
    if (resolved.isEmpty())
        return {QStringLiteral("目录尚不存在、不可访问或路径含链接。首次输出时会创建缺失的目录。")};
    // Hold the directory while handing it to the desktop. Never launch a file or a typed URL.
    auto folder = std::make_shared<ProjectFileAccess::Directory>(resolved, &drive);
    if (folder->resolved.compare(path, Qt::CaseInsensitive) != 0 || !QFileInfo(folder->resolved).isDir() || !drive.current())
        return {QStringLiteral("请确认路径指向可访问的目录。")};
    return {{}, folder};
}
}

OutputDirectoryDialog::OutputDirectoryDialog(const AgentProject& project, Mode mode, IProjectSetup& setup,
                                             AgentApp::BackgroundQueue& directoryChecks, QWidget* parent)
    : QDialog(parent) {
    const bool editingProject = mode == Mode::Project;
    setObjectName(editingProject ? "editProjectDialog" : "outputDirectoryDialog");
    setWindowTitle(editingProject ? QStringLiteral("编辑项目") : QStringLiteral("输出目录 · %1").arg(project.name));
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(20, 18, 20, 16);
    layout->setSpacing(12);
    QLineEdit* name = nullptr;
    AdditionalDirectoriesField* additional = nullptr;
    if (editingProject) {
        auto* details = new QVBoxLayout;
        details->setSpacing(7);
        const auto addField = [details](const QString& title, const char* id, const QString& value) {
            auto* input = new QLineEdit(value);
            input->setObjectName(id);
            auto* label = new QLabel(title);
            label->setObjectName("setupLabel");
            label->setBuddy(input);
            details->addWidget(label);
            details->addWidget(input);
            return input;
        };
        name = addField(QStringLiteral("项目名称"), "editProjectName", project.name);
        name->setMaxLength(qMax(80, int(project.name.size())));
        auto* root = addField(QStringLiteral("项目根目录（只读）"), "editProjectRoot", QDir::toNativeSeparators(project.path));
        root->setReadOnly(true);
        root->setCursorPosition(0);
        root->setToolTip(root->text().toHtmlEscaped());
        root->setStyleSheet("background: #f0f4ed; color: #47614e;");
        auto* hint = new QLabel(QStringLiteral("现有会话的工作目录依赖此路径。要使用其他根目录，请新建项目。"));
        hint->setObjectName("setupHint");
        hint->setWordWrap(true);
        details->addWidget(hint);
        layout->addLayout(details);
        additional = new AdditionalDirectoriesField(root, project.additionalDirectories);
        layout->addLayout(additional);
    }
    auto* field = new OutputDirectoryField("editOutputDirectory", "browseOutputDirectory");
    field->SetRoot(project.path);
    field->edit->setText(QDir::toNativeSeparators(project.outputDirectory));
    layout->addLayout(field);
    auto* controls = new QHBoxLayout;
    auto* open = new QPushButton(QStringLiteral("打开目录"));
    open->setObjectName("openOutputDirectory");
    open->setAutoDefault(false);
    auto* reset = new QPushButton(QStringLiteral("恢复默认"));
    reset->setObjectName("resetOutputDirectory");
    reset->setAutoDefault(false);
    controls->addWidget(open);
    controls->addWidget(reset);
    controls->addStretch();
    layout->addLayout(controls);
    auto* error = new QLabel;
    error->setObjectName("outputDirectoryError");
    error->setTextFormat(Qt::PlainText);
    error->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    error->setWordWrap(true);
    error->setStyleSheet("color: #a53428;");
    error->hide();
    layout->addWidget(error);
    auto* buttons = new QDialogButtonBox;
    auto* cancel = buttons->addButton(QStringLiteral("取消"), QDialogButtonBox::RejectRole);
    cancel->setObjectName(editingProject ? "cancelProjectEdit" : "cancelOutputDirectory");
    auto* save = buttons->addButton(QStringLiteral("保存"), QDialogButtonBox::AcceptRole);
    save->setObjectName(editingProject ? "saveProject" : "saveOutputDirectory");
    save->setDefault(true);
    layout->addWidget(buttons);

    const auto clearCheck = [this, error, open] {
        ++revision_;
        open->setEnabled(true);
        open->setText(QStringLiteral("打开目录"));
        error->hide();
    };
    if (name) connect(name, &QLineEdit::textChanged, this, clearCheck);
    if (additional) additional->ClearErrorOnChange(error);
    connect(field->edit, &QLineEdit::textChanged, this, clearCheck);
    connect(reset, &QPushButton::clicked, this, [field, error] {
        field->edit->clear();
        field->edit->setFocus();
        error->hide();
    });
    connect(open, &QPushButton::clicked, this, [this, &directoryChecks, field, error, open, clearCheck, project] {
        const auto path = field->LocalPath();
        error->hide();
        open->setEnabled(false);
        open->setText(QStringLiteral("检查中…"));
        directoryChecks.Post([path, project] { return checkDirectory(path, project); },
            [dialog = QPointer<OutputDirectoryDialog>(this), revision = revision_, error, clearCheck](const DirectoryResult& result) {
                if (!dialog || !dialog->isVisible() || revision != dialog->revision_) return;
                clearCheck();
                auto message = result.error;
                if (result.folder && !QDesktopServices::openUrl(QUrl::fromLocalFile(result.folder->resolved)))
                    message = QStringLiteral("无法打开目录，请检查位置和访问权限。");
                error->setText(message);
                error->setVisible(!message.isEmpty());
            });
    });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(buttons, &QDialogButtonBox::accepted, this,
            [this, &setup, id = project.id, current = project.name, existing = project.additionalDirectories,
             name, additional, field, error, save, cancel, clearCheck] {
        clearCheck();
        ProjectSetup request;
        request.name = name ? name->text().trimmed() : current;
        request.outputDirectory = field->edit->text().trimmed();
        request.additionalDirectories = additional ? additional->Directories() : existing;
        field->Submit(this, setup, id, request, error, save, cancel);
    });
    const int width = qMin(568, screen()->availableGeometry().width() - 32);
    resize(width, layout->totalHeightForWidth(width));
}

bool OutputDirectoryDialog::event(QEvent* event) {
    const bool handled = QDialog::event(event);
    // Wrapped hints and errors must leave enough room for the buttons on narrow screens.
    if (event->type() == QEvent::LayoutRequest || event->type() == QEvent::Resize)
        setMinimumHeight(layout()->totalHeightForWidth(width()));
    return handled;
}
